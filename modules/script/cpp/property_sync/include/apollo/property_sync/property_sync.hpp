// property_sync.hpp — BigWorld-style entity property sync, C++17 mirror of
// modules/script/lua/property_sync/property_sync.lua (dispatch: C++ layer
// cross-checked implementation, same 24-case semantic lock).
//
// Implemented semantics (identical to the Lua reference):
//   1. Visibility classes per property: CELL_PUBLIC / BASE_PUBLIC /
//      OWN_CLIENT / OTHER_CLIENT (+ PRIVATE as the negative case).
//   2. Owned-client direct path: the owning client receives visible changes
//      on the next tick (period 1); all other observers go through the
//      throttled broadcast path (per-property bucket period).
//   3. Reliable vs unreliable per property: reliable frames queue FIFO with
//      a per-observer gap-checked sequence; unreliable frames coalesce to
//      the latest value per path before delivery.
//   4. Per-property frequency buckets: each bucket flushes every N ticks.
//   5. Snapshot + incremental: a freshly attached observer receives a full
//      projected snapshot on the next tick, then deltas only.
//   6. Persistent properties: writes journal into a separate persistence
//      sink immediately (independent of observers, buckets, visibility).
//
// Port notes (honest deltas from the Lua face):
//   - Lua's `ent.props.hp = 100` metatable intercept maps to the typed
//     proxy face: ent.props()["hp"] = v; ent.props()["skills"][2]["level"]
//     = v. Same pipeline (mark/persist) as the explicit set()/set_leaf().
//   - Lua table nil has no C++ analog: the typed Value API makes a nil
//     property write unrepresentable at compile time (the "type safety
//     moved forward" gain), so that one Lua sub-assertion has no runtime
//     equivalent here.
//   - The whole library throws apollo::property_sync::PropertyError with
//     messages prefixed "property_sync: " wherever the Lua module calls
//     error() — the ported tests assert the same prefixes.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace apollo::property_sync {

// ---------------------------------------------------------------- values

using Value = std::variant<std::int64_t, double, bool, std::string>;
using Row = std::map<std::string, Value>;
using Rows = std::vector<Row>;
// A property value as it travels: scalar-or-string Value, or structured Rows.
using PropValue = std::variant<Value, Rows>;
// Projected per-entity view (what one observer class sees of one entity).
using ReplicaView = std::map<std::string, PropValue>;

// All module failures: Lua's error("property_sync: ...") equivalent.
class PropertyError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// ---------------------------------------------------------------- schema

enum class Visibility {
    CellPublic,
    BasePublic,
    OwnClient,
    OtherClient,
    Private,
};

enum class ObserverClass { Own, Other, Base };

// Spec faces use strings (Lua parity): invalid names throw in define_schema.
struct BucketSpec {
    std::uint64_t period;
};

struct PropSpec {
    std::string visibility;  // "cell_public" | "base_public" | "own_client" |
                             // "other_client" | "private"
    std::string bucket;      // empty = default bucket "normal"
    bool reliable = false;
    bool persistent = false;
    std::vector<std::string> layout;  // non-empty = structured prop
};

struct SchemaSpec {
    std::map<std::string, BucketSpec> buckets;
    std::map<std::string, PropSpec> props;
};

struct PropMeta {
    Visibility visibility;
    std::string bucket;
    std::uint64_t period = 1;
    bool reliable = false;
    bool persistent = false;
    std::vector<std::string> layout;  // empty = scalar
};

struct Schema {
    std::map<std::string, PropMeta> props;
    std::vector<std::string> order;  // sorted prop names (frame/snapshot order)
    std::map<std::string, std::uint64_t> buckets;
};

Schema define_schema(const SchemaSpec& spec);

// ---------------------------------------------------------------- frames

struct Frame {
    std::string entity;
    enum class Kind { Scalar, Whole, Leaf };
    Kind kind = Kind::Scalar;
    std::string prop;
    std::uint64_t slot = 0;  // Leaf only, 1-based
    std::string field;       // Leaf only
    PropValue value;
    std::uint64_t seq = 0;   // reliable frames only, per-observer monotonic
};

struct DeliveryCounts {
    std::uint64_t reliable = 0;
    std::uint64_t unreliable = 0;
    bool operator==(const DeliveryCounts&) const = default;
};

struct JournalEntry {
    std::string entity;
    std::vector<std::string> path;  // {prop} or {prop, slot, field}
    PropValue value;
    std::uint64_t seq = 0;
};

// ---------------------------------------------------------------- entity

class Sync;

class Entity {
  public:
    Entity(Sync& sync, std::string id, std::optional<std::string> owner);

    const std::string& id() const { return id_; }
    const std::optional<std::string>& owner() const { return owner_; }

    // Explicit write API (authoritative state updates immediately).
    void set(const std::string& name, Value value);
    void set_leaf(const std::string& name, std::uint64_t slot,
                  const std::string& field, Value value);
    void resize(const std::string& name, std::uint64_t n);

    // Authoritative read; throws on undeclared props.
    PropValue get(const std::string& name) const;

    // Reference-read of a structured prop's row count (Lua reads #rows on
    // the live table; get() would deep-copy just to answer a size query).
    std::uint64_t rows_size(const std::string& name) const;

    // Intercepting write face (Lua metatable face):
    //   ent.props()["hp"] = 55;
    //   ent.props()["skills"][2]["level"] = 99;
    // Every intercepted write routes through the same mark/persist pipeline
    // as set()/set_leaf(). Array length changes stay explicit (resize()).
    class PropsProxy;
    PropsProxy props();

    // Internal state is open to the Sync driver (Lua-table parity).
    Sync& sync_;
    const std::string id_;
    const std::optional<std::string> owner_;
    std::map<std::string, Value> scalars_;
    std::map<std::string, Rows> arrays_;
    std::map<std::string, std::uint64_t> dirty_;    // path_key -> write seq
    struct LeafRef {
        std::string name;
        std::uint64_t slot;
        std::string field;
    };
    std::map<std::string, LeafRef> leaf_;           // path_key -> leaf info
    std::map<ObserverClass, std::map<std::string, std::uint64_t>> sent_;
};

// Intercept-face proxies (lightweight views over the entity; see props()).
// One namespace, dispatch on prop kind — Lua props.skills[2].level parity:
//   PropsProxy::operator[](name)  -> SlotRef
//   SlotRef::operator=(Value)     -> scalar write (set(); structured throws)
//   SlotRef::operator[](slot)     -> RowSlot
//   RowSlot::operator[](field)    -> LeafSlot
//   LeafSlot::operator=(Value)    -> leaf write (set_leaf())
//   RowSlot::operator=(Row)       -> rejected (length changes stay explicit)
class Entity::PropsProxy {
  public:
    explicit PropsProxy(Entity& ent) : ent_(&ent) {}

    class SlotRef;
    class RowSlot;
    class LeafSlot;

    SlotRef operator[](const std::string& name);

  private:
    Entity* ent_;
};

class Entity::PropsProxy::LeafSlot {
  public:
    LeafSlot(Entity& ent, std::string name, std::uint64_t slot,
             std::string field);
    void operator=(Value value);

  private:
    Entity* ent_;
    std::string name_;
    std::uint64_t slot_;
    std::string field_;
};

class Entity::PropsProxy::RowSlot {
  public:
    RowSlot(Entity& ent, std::string name, std::uint64_t slot);
    LeafSlot operator[](const std::string& field);
    void operator=(Row row);  // rejected: length changes stay explicit

  private:
    Entity* ent_;
    std::string name_;
    std::uint64_t slot_;
};

class Entity::PropsProxy::SlotRef {
  public:
    SlotRef(Entity& ent, std::string name);
    void operator=(Value value);  // scalar write; structured prop throws
    operator Value() const;       // scalar read
    RowSlot operator[](std::uint64_t slot);

  private:
    Entity* ent_;
    std::string name_;
};

// ---------------------------------------------------------------- sync

class Sync {
  public:
    explicit Sync(Schema schema);

    // Creates, registers and returns an entity (Lua new_entity + add_entity).
    // Throws on duplicate id. init validates every prop name.
    Entity& add_entity(const std::string& id,
                       std::optional<std::string> owner,
                       const std::map<std::string, PropValue>& init = {});

    // kind: "own_client" (must equal entity owner), "other_client", "base".
    void observe(const std::string& observer, const std::string& kind,
                 const std::string& entity);
    void drop(const std::string& observer, const std::string& entity);

    // One simulation tick: snapshots for fresh observers, then flushes per
    // entity per class (own first — the direct path leads broadcast).
    void tick();

    // Deliver one observer's mailbox into its replicas. Reliable frames
    // apply FIFO with a per-observer gap check; unreliable frames apply
    // latest per path.
    DeliveryCounts deliver(const std::string& observer);

    // Apply one frame into the observer's replica (public for parity).
    void apply_frame(const std::string& observer, const Frame& frame);

    // Drain and clear the persistence journal.
    std::vector<JournalEntry> drain_persistence();

    // Open state (Lua-table parity; the tests read these directly).
    const Schema schema;
    std::uint64_t now = 0;
    std::uint64_t write_seq = 0;
    std::map<std::string, std::unique_ptr<Entity>> entities;
    std::map<std::string, std::map<std::string, ObserverClass>> observations;
    std::map<std::string, std::map<std::string, bool>> attached;
    std::map<std::string, std::map<std::string, ReplicaView>> replicas;
    std::map<std::string, std::uint64_t> replica_seq;
    std::vector<JournalEntry> persistence;

    struct Mailbox {
        std::vector<Frame> reliable;
        std::map<std::string, Frame> unreliable;  // entity\1path_key -> frame
        std::uint64_t seq = 0;
    };
    std::map<std::string, Mailbox> mailboxes;

  private:
    struct Pending {
        std::string observer;
        std::string entity;
    };
    std::vector<Pending> pending_attach_;
};

// Projected authoritative view for one (entity, class) — the consistency
// oracle. Structured props travel as slot skeletons with current values.
ReplicaView authoritative_view(const Schema& schema, const Entity& ent,
                               ObserverClass cls);

}  // namespace apollo::property_sync
