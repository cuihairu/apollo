// property_sync.cpp — C++17 implementation of the BigWorld-style property
// sync semantics locked by modules/script/lua/property_sync/property_sync.lua.
// Error messages mirror the Lua module's fail() strings (same prefixes) so
// the ported test suite asserts identical behavior on both sides.
#include "apollo/property_sync/property_sync.hpp"

#include <algorithm>
#include <utility>

namespace apollo::property_sync {
namespace {

Visibility parse_visibility(const std::string& name, const std::string& prop) {
    if (name == "cell_public") return Visibility::CellPublic;
    if (name == "base_public") return Visibility::BasePublic;
    if (name == "own_client") return Visibility::OwnClient;
    if (name == "other_client") return Visibility::OtherClient;
    if (name == "private") return Visibility::Private;
    throw PropertyError("property_sync: property '" + prop +
                        "' has unknown visibility '" + name + "'");
}

const PropMeta& schema_prop(const Schema& schema, const std::string& name) {
    auto it = schema.props.find(name);
    if (it == schema.props.end()) {
        throw PropertyError("property_sync: undeclared property '" + name +
                            "'");
    }
    return it->second;
}

// path key for per-path bookkeeping (dirty marks, sent marks, mailbox slots)
std::string path_key(const std::string& prop) { return prop; }

std::string path_key(const std::string& prop, std::uint64_t slot,
                     const std::string& field) {
    return prop + '\1' + std::to_string(slot) + '\1' + field;
}

// Flush period for a (class, prop) pair: the owning client bypasses buckets
// (BigWorld owned-client direct path, 1-tick latency); broadcast classes
// follow the prop's bucket period.
std::uint64_t effective_period(ObserverClass cls, const PropMeta& meta) {
    return cls == ObserverClass::Own ? 1 : meta.period;
}

// Is bucket period `period` due on tick `now` (ticks count from 1)?
bool due(std::uint64_t now, std::uint64_t period) {
    return now % period == 0;
}

// Does observer class `cls` see a property with visibility `vis`?
bool visible(ObserverClass cls, Visibility vis) {
    switch (vis) {
        case Visibility::CellPublic:
            return cls == ObserverClass::Own || cls == ObserverClass::Other;
        case Visibility::OwnClient:
            return cls == ObserverClass::Own;
        case Visibility::OtherClient:
            return cls == ObserverClass::Other;
        case Visibility::BasePublic:
            return cls == ObserverClass::Base;
        case Visibility::Private:
            return false;  // authoritative only
    }
    return false;
}

Rows copy_rows(const std::vector<std::string>& layout, const Rows& rows) {
    Rows out;
    out.reserve(rows.size());
    for (const Row& slot : rows) {
        Row copy;
        for (const std::string& field : layout) {
            auto it = slot.find(field);
            if (it != slot.end()) copy.emplace(field, it->second);
        }
        out.push_back(std::move(copy));
    }
    return out;
}

// Deep copy for a written prop value: structured props reduce to their
// layout fields (the value shapes this module produces; scalars pass through).
PropValue copy_value(const Schema& schema, const std::string& name,
                     const PropValue& value) {
    const PropMeta& meta = schema_prop(schema, name);
    if (!meta.layout.empty()) {
        return PropValue{copy_rows(meta.layout, std::get<Rows>(value))};
    }
    return value;
}

PropValue value_as_prop(Value v) { return PropValue{std::move(v)}; }

}  // namespace

// ---------------------------------------------------------------- schema

Schema define_schema(const SchemaSpec& spec) {
    Schema out;
    for (const auto& [name, b] : spec.buckets) {
        if (b.period < 1) {
            throw PropertyError("property_sync: bucket '" + name +
                                "' needs integer period >= 1");
        }
        out.buckets.emplace(name, b.period);
    }
    if (!out.buckets.count("normal")) {
        out.buckets.emplace("normal", 1);
    }

    for (const auto& [name, ps] : spec.props) {
        PropMeta meta;
        meta.visibility = parse_visibility(ps.visibility, name);
        meta.bucket = ps.bucket.empty() ? "normal" : ps.bucket;
        auto bucket = out.buckets.find(meta.bucket);
        if (bucket == out.buckets.end()) {
            throw PropertyError("property_sync: property '" + name +
                                "' references undeclared bucket '" +
                                meta.bucket + "'");
        }
        meta.period = bucket->second;
        meta.reliable = ps.reliable;
        meta.persistent = ps.persistent;
        if (!ps.layout.empty()) {
            std::map<std::string, bool> seen;
            for (const std::string& field : ps.layout) {
                if (field.empty()) {
                    throw PropertyError("property_sync: property '" + name +
                                        "' layout fields must be strings");
                }
                if (!seen.emplace(field, true).second) {
                    throw PropertyError("property_sync: property '" + name +
                                        "' has duplicate field '" + field +
                                        "'");
                }
            }
            meta.layout = ps.layout;
        }
        out.props.emplace(name, std::move(meta));
        out.order.push_back(name);
    }
    std::sort(out.order.begin(), out.order.end());
    return out;
}

// ---------------------------------------------------------------- entity

Entity::Entity(Sync& sync, std::string id, std::optional<std::string> owner)
    : sync_(sync), id_(std::move(id)), owner_(std::move(owner)) {
    for (ObserverClass cls :
         {ObserverClass::Own, ObserverClass::Other, ObserverClass::Base}) {
        sent_.emplace(cls, std::map<std::string, std::uint64_t>{});
    }
}

void Entity::set(const std::string& name, Value value) {
    const PropMeta& meta = schema_prop(sync_.schema, name);
    if (!meta.layout.empty()) {
        throw PropertyError("property_sync: property '" + name +
                            "' is structured; use set_leaf/resize");
    }
    sync_.write_seq += 1;
    scalars_[name] = value;
    dirty_[path_key(name)] = sync_.write_seq;
    leaf_.erase(path_key(name));
    if (meta.persistent) {
        sync_.persistence.push_back(
            {id_, {name}, value_as_prop(value), sync_.persistence.size() + 1});
    }
}

void Entity::set_leaf(const std::string& name, std::uint64_t slot,
                      const std::string& field, Value value) {
    const PropMeta& meta = schema_prop(sync_.schema, name);
    if (meta.layout.empty()) {
        throw PropertyError("property_sync: property '" + name +
                            "' is scalar; use set_leaf");
    }
    Rows& rows = arrays_[name];
    if (slot < 1 || slot > rows.size()) {
        throw PropertyError("property_sync: slot out of range for '" + name +
                            "': " + std::to_string(slot));
    }
    bool known = false;
    for (const std::string& f : meta.layout) {
        if (f == field) {
            known = true;
            break;
        }
    }
    if (!known) {
        throw PropertyError("property_sync: undeclared field '" + field +
                            "' on '" + name + "'");
    }
    sync_.write_seq += 1;
    rows[slot - 1][field] = value;
    dirty_[path_key(name, slot, field)] = sync_.write_seq;
    leaf_[path_key(name, slot, field)] = {name, slot, field};
    if (meta.persistent) {
        sync_.persistence.push_back({id_, {name, std::to_string(slot), field},
                                     value_as_prop(value),
                                     sync_.persistence.size() + 1});
    }
}

void Entity::resize(const std::string& name, std::uint64_t n) {
    const PropMeta& meta = schema_prop(sync_.schema, name);
    if (meta.layout.empty()) {
        throw PropertyError("property_sync: property '" + name +
                            "' is scalar; resize is structured-only");
    }
    Rows& rows = arrays_[name];
    sync_.write_seq += 1;
    rows.resize(n);
    dirty_[path_key(name)] = sync_.write_seq;
    leaf_.erase(path_key(name));
    if (meta.persistent) {
        sync_.persistence.push_back(
            {id_, {name}, PropValue{copy_rows(meta.layout, rows)},
             sync_.persistence.size() + 1});
    }
}

std::uint64_t Entity::rows_size(const std::string& name) const {
    const PropMeta& meta = schema_prop(sync_.schema, name);
    if (meta.layout.empty()) {
        throw PropertyError("property_sync: property '" + name +
                            "' is scalar; rows_size is structured-only");
    }
    return arrays_.at(name).size();
}

PropValue Entity::get(const std::string& name) const {
    const PropMeta& meta = schema_prop(sync_.schema, name);
    if (meta.layout.empty()) {
        return PropValue{scalars_.at(name)};
    }
    return PropValue{copy_rows(meta.layout, arrays_.at(name))};
}

// ---- intercept face (Lua metatable parity) ----

Entity::PropsProxy::LeafSlot::LeafSlot(Entity& ent, std::string name,
                                       std::uint64_t slot, std::string field)
    : ent_(&ent), name_(std::move(name)), slot_(slot),
      field_(std::move(field)) {}

void Entity::PropsProxy::LeafSlot::operator=(Value value) {
    ent_->set_leaf(name_, slot_, field_, std::move(value));
}

Entity::PropsProxy::RowSlot::RowSlot(Entity& ent, std::string name,
                                     std::uint64_t slot)
    : ent_(&ent), name_(std::move(name)), slot_(slot) {}

Entity::PropsProxy::LeafSlot Entity::PropsProxy::RowSlot::operator[](
    const std::string& field) {
    return LeafSlot(*ent_, name_, slot_, field);
}

// Whole-row assignment through the proxy is a length change attempt in Lua
// (array __newindex): reject it, pinned by the ported intercept case.
void Entity::PropsProxy::RowSlot::operator=(Row row) {
    (void)row;
    throw PropertyError(
        "property_sync: length changes must go through ent:resize('" + name_ +
        "', n); indexed assignment on the array proxy is not a length write");
}

Entity::PropsProxy::SlotRef::SlotRef(Entity& ent, std::string name)
    : ent_(&ent), name_(std::move(name)) {}

void Entity::PropsProxy::SlotRef::operator=(Value value) {
    ent_->set(name_, std::move(value));  // structured props throw in set()
}

Entity::PropsProxy::SlotRef::operator Value() const {
    return ent_->scalars_.at(name_);
}

Entity::PropsProxy::RowSlot Entity::PropsProxy::SlotRef::operator[](
    std::uint64_t slot) {
    return RowSlot(*ent_, name_, slot);
}

Entity::PropsProxy Entity::props() { return PropsProxy(*this); }

Entity::PropsProxy::SlotRef Entity::PropsProxy::operator[](
    const std::string& name) {
    schema_prop(ent_->sync_.schema, name);  // undeclared props throw here
    return SlotRef(*ent_, name);
}

// ---------------------------------------------------------------- sync

Sync::Sync(Schema schema) : schema(std::move(schema)) {}

Entity& Sync::add_entity(const std::string& id,
                         std::optional<std::string> owner,
                         const std::map<std::string, PropValue>& init) {
    if (entities.count(id)) {
        throw PropertyError("property_sync: duplicate entity id " + id);
    }
    auto ent = std::make_unique<Entity>(*this, id, std::move(owner));
    Entity& ref = *ent;
    for (const auto& [name, value] : init) {
        schema_prop(schema, name);  // validate declared
        const PropMeta& meta = schema.props.at(name);
        if (!meta.layout.empty()) {
            ref.arrays_[name] =
                copy_rows(meta.layout, std::get<Rows>(value));
        } else {
            ref.scalars_[name] = std::get<Value>(value);
        }
    }
    entities.emplace(id, std::move(ent));
    return ref;
}

void Sync::observe(const std::string& observer, const std::string& kind,
                   const std::string& entity) {
    auto it = entities.find(entity);
    if (it == entities.end()) {
        throw PropertyError("property_sync: observe of unknown entity " +
                            entity);
    }
    Entity& ent = *it->second;
    ObserverClass cls;
    if (kind == "own_client") {
        if (!ent.owner_ || *ent.owner_ != observer) {
            throw PropertyError(
                "property_sync: own_client observation requires the owning "
                "client");
        }
        cls = ObserverClass::Own;
    } else if (kind == "other_client") {
        cls = ObserverClass::Other;
    } else if (kind == "base") {
        cls = ObserverClass::Base;
    } else {
        throw PropertyError("property_sync: unknown observer kind '" + kind +
                            "'");
    }
    if (!observations.count(observer)) {
        observations[observer];
        mailboxes[observer];  // value-init empty Mailbox
        replicas[observer];
        attached[observer];
    }
    auto& obs = observations.at(observer);
    if (!obs.count(entity)) {
        obs.emplace(entity, cls);
        pending_attach_.push_back({observer, entity});
    }
}

void Sync::drop(const std::string& observer, const std::string& entity) {
    auto obs = observations.find(observer);
    if (obs != observations.end() && obs->second.count(entity)) {
        obs->second.erase(entity);
        attached.at(observer).erase(entity);
        replicas.at(observer).erase(entity);
    }
}

namespace {

void mailbox_push(Sync& sync, const std::string& observer, const Frame& frame,
                  bool reliable) {
    Sync::Mailbox& box = sync.mailboxes.at(observer);
    if (reliable) {
        box.seq += 1;
        Frame copy = frame;
        copy.seq = box.seq;
        box.reliable.push_back(std::move(copy));
    } else {
        std::string key = frame.entity + '\1';
        if (frame.kind == Frame::Kind::Leaf) {
            key += path_key(frame.prop, frame.slot, frame.field);
        } else {
            key += path_key(frame.prop);
        }
        box.unreliable[key] = frame;
    }
}

// Flush one (entity, class) window: emit frames for dirty paths the class
// can see whose bucket is due, in ascending write order, to every attached
// observer of that class. Advances the class watermark for emitted paths
// (and for all dirty paths when nobody of this class listens — a late
// attach reconstructs from snapshot, never from stale deltas).
void flush_class(Sync& sync, Entity& ent, ObserverClass cls) {
    std::map<std::string, std::uint64_t>& sent = ent.sent_.at(cls);
    std::vector<std::string> pending;
    for (const auto& [key, dirty_seq] : ent.dirty_) {
        auto s = sent.find(key);
        if (dirty_seq > (s == sent.end() ? 0 : s->second)) {
            pending.push_back(key);
        }
    }
    if (pending.empty()) return;

    std::vector<std::string> observers;
    for (const auto& [observer, obs] : sync.observations) {
        auto o = obs.find(ent.id_);
        if (o != obs.end() && o->second == cls &&
            sync.attached.at(observer).count(ent.id_)) {
            observers.push_back(observer);
        }
    }

    std::sort(pending.begin(), pending.end(),
              [&](const std::string& a, const std::string& b) {
                  return ent.dirty_.at(a) < ent.dirty_.at(b);
              });

    if (observers.empty()) {
        for (const std::string& key : pending) {
            sent[key] = ent.dirty_.at(key);
        }
        return;
    }

    for (const std::string& key : pending) {
        auto leaf = ent.leaf_.find(key);
        bool is_leaf = leaf != ent.leaf_.end();
        const std::string& name = is_leaf ? leaf->second.name : key;
        const PropMeta& meta = schema_prop(sync.schema, name);
        // A shrink supersedes pending leaf deltas for removed slots: the
        // resize's whole-prop frame (dirty at its own seq) carries the
        // truth, so drop the stale leaf and advance its watermark.
        if (is_leaf && ent.arrays_.at(name).size() < leaf->second.slot) {
            sent[key] = ent.dirty_.at(key);
            continue;
        }
        if (!visible(cls, meta.visibility) ||
            !due(sync.now, effective_period(cls, meta))) {
            continue;
        }
        Frame frame;
        frame.entity = ent.id_;
        frame.prop = name;
        if (is_leaf) {
            frame.kind = Frame::Kind::Leaf;
            frame.slot = leaf->second.slot;
            frame.field = leaf->second.field;
            frame.value = value_as_prop(
                ent.arrays_.at(name).at(frame.slot - 1).at(frame.field));
        } else if (!meta.layout.empty()) {
            frame.kind = Frame::Kind::Whole;
            frame.value = PropValue{copy_rows(meta.layout, ent.arrays_.at(name))};
        } else {
            frame.kind = Frame::Kind::Scalar;
            frame.value = value_as_prop(ent.scalars_.at(name));
        }
        for (const std::string& observer : observers) {
            mailbox_push(sync, observer, frame, meta.reliable);
        }
        sent[key] = ent.dirty_.at(key);
    }
}

}  // namespace

void Sync::tick() {
    now += 1;

    // 1. snapshot pending observers: full projected state now; watermark
    //    advanced to current marks so pre-attach writes never re-arrive.
    while (!pending_attach_.empty()) {
        Pending job = pending_attach_.front();
        pending_attach_.erase(pending_attach_.begin());
        Entity& ent = *entities.at(job.entity);
        ObserverClass cls = observations.at(job.observer).at(job.entity);
        replicas.at(job.observer)[job.entity] =
            authoritative_view(schema, ent, cls);
        attached.at(job.observer)[job.entity] = true;
        std::map<std::string, std::uint64_t>& sent = ent.sent_.at(cls);
        for (const auto& [key, seq] : ent.dirty_) {
            auto s = sent.find(key);
            if (seq > (s == sent.end() ? 0 : s->second)) {
                sent[key] = seq;
            }
        }
    }

    // 2. flush every entity per class (deterministic id order via the map;
    //    frames carry entity ids and replica apply is keyed).
    for (auto& [id, ent] : entities) {
        flush_class(*this, *ent, ObserverClass::Own);
        flush_class(*this, *ent, ObserverClass::Other);
        flush_class(*this, *ent, ObserverClass::Base);
    }
}

DeliveryCounts Sync::deliver(const std::string& observer) {
    auto box_it = mailboxes.find(observer);
    if (box_it == mailboxes.end()) {
        throw PropertyError("property_sync: unknown observer '" + observer +
                            "'");
    }
    Mailbox& box = box_it->second;
    DeliveryCounts applied;

    std::uint64_t last_seq =
        replica_seq.count(observer) ? replica_seq.at(observer) : 0;
    for (const Frame& frame : box.reliable) {
        if (frame.seq != last_seq + 1) {
            throw PropertyError(
                "property_sync: reliable sequence gap for observer '" +
                observer + "': expected " + std::to_string(last_seq + 1) +
                ", got " + std::to_string(frame.seq));
        }
        last_seq = frame.seq;
        apply_frame(observer, frame);
        applied.reliable += 1;
    }
    box.reliable.clear();
    replica_seq[observer] = last_seq;

    // std::map iterates keys in ascending order (Lua parity: sorted keys).
    for (const auto& [key, frame] : box.unreliable) {
        apply_frame(observer, frame);
        applied.unreliable += 1;
    }
    box.unreliable.clear();
    return applied;
}

void Sync::apply_frame(const std::string& observer, const Frame& frame) {
    auto rep = replicas.find(observer);
    if (rep == replicas.end()) return;
    auto ent = rep->second.find(frame.entity);
    if (ent == rep->second.end()) {
        return;  // frame raced with a drop; the drop wins
    }
    ReplicaView& view = ent->second;
    if (frame.kind == Frame::Kind::Leaf) {
        auto slot = view.find(frame.prop);
        if (slot == view.end()) {
            throw PropertyError("property_sync: leaf frame for invisible prop '" +
                                frame.prop + "'");
        }
        Rows& rows = std::get<Rows>(slot->second);
        if (frame.slot > rows.size()) {
            rows.resize(frame.slot);
        }
        rows[frame.slot - 1][frame.field] = std::get<Value>(frame.value);
    } else {
        // Scalar and Whole both assign at the root of the prop.
        view[frame.prop] = frame.value;
    }
}

std::vector<JournalEntry> Sync::drain_persistence() {
    std::vector<JournalEntry> out;
    out.swap(persistence);
    return out;
}

// ------------------------------------------------------------ oracle view

ReplicaView authoritative_view(const Schema& schema, const Entity& ent,
                               ObserverClass cls) {
    ReplicaView view;
    for (const std::string& name : schema.order) {
        const PropMeta& meta = schema.props.at(name);
        if (!visible(cls, meta.visibility)) continue;
        if (meta.layout.empty()) {
            view.emplace(name, PropValue{ent.scalars_.at(name)});
        } else {
            view.emplace(name, PropValue{copy_rows(meta.layout,
                                                   ent.arrays_.at(name))});
        }
    }
    return view;
}

}  // namespace apollo::property_sync
