#include "apollo/game/session/player_directory.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace apollo::game::session {

void PlayerDirectory::set_event_sink(EventSink sink) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    sink_ = std::move(sink);
}

void PlayerDirectory::emit(const Event& event) {
    if (sink_) {
        sink_(event);
    }
}

void PlayerDirectory::attach_epoch_store(const std::string& path) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    epoch_store_path_ = path;
    std::ifstream in(path);
    if (in) {
        // Restore: take the max (the file value may lag the in-memory value
        // this process has already advanced -- max semantics keep it
        // monotonic with no regression; an empty file/bad value treated as 0
        // is equally safe)
        std::uint64_t resumed = 0;
        if (in >> resumed) {
            next_epoch_ = std::max(next_epoch_, resumed);
        }
    }
    // Establish the baseline (falls to the current watermark when the file is
    // absent; a write failure does not block startup -- ok_ is queryable)
    persist_epoch_floor();
}

std::uint64_t PlayerDirectory::advance_epoch_to(std::uint64_t floor_value) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (floor_value > next_epoch_) {
        next_epoch_ = floor_value;
        persist_epoch_floor();
    }
    return next_epoch_;
}

bool PlayerDirectory::persist_epoch_floor() {
    if (epoch_store_path_.empty()) {
        return false;
    }
    const std::string tmp = epoch_store_path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out || !(out << next_epoch_)) {
            epoch_store_ok_ = false;
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, epoch_store_path_, ec);
    if (ec) {
        epoch_store_ok_ = false;
        return false;
    }
    epoch_store_ok_ = true;
    return true;
}

std::uint64_t PlayerDirectory::session_up(std::uint64_t player_id,
                                          const apollo::game::base::SessionBinding& binding,
                                          const apollo::game::base::WorldAssignment& assignment,
                                          std::uint32_t zone_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (player_id == 0) {
        return 0;
    }

    // Takeover pre-adjudication (§3 new displaces old): a new login for the
    // same account hits an existing entry -- whether Online/Suspended/Leaving,
    // the old entry is kicked out and the new one written.
    evict_for_relogin(player_id);

    Entry entry;
    entry.binding = binding;
    entry.assignment = assignment;
    entry.state = EntryState::Online;
    entry.anchor_epoch = next_epoch_++;
    persist_epoch_floor();
    entry.zone_id = zone_id;

    entries_[player_id] = entry;

    Event event;
    event.kind = Event::Kind::SessionUp;
    event.player_id = player_id;
    event.anchor_epoch = entry.anchor_epoch;
    event.zone_id = zone_id;
    event.binding = binding;
    event.assignment = assignment;
    emit(event);
    return entry.anchor_epoch;
}

bool PlayerDirectory::session_down(std::uint64_t player_id, std::uint32_t reason) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end()) {
        return false;
    }

    Event event;
    event.kind = Event::Kind::SessionDown;
    event.player_id = player_id;
    event.anchor_epoch = it->second.anchor_epoch;
    event.zone_id = it->second.zone_id;
    event.reason = reason;
    event.binding = it->second.binding;
    entries_.erase(it);
    emit(event);
    return true;
}

bool PlayerDirectory::mark_suspended(std::uint64_t player_id,
                                     std::uint64_t now_tick,
                                     std::uint64_t window_ticks) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end() || it->second.state != EntryState::Online) {
        return false;  // unknown player / Leaving gets no window
    }
    it->second.state = EntryState::Suspended;
    it->second.deadline_tick = now_tick + window_ticks;
    return true;
}

std::size_t PlayerDirectory::mark_suspended_by_zone(std::uint32_t zone_id,
                                                    std::uint64_t now_tick,
                                                    std::uint64_t window_ticks) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (zone_id == 0) {
        return 0;  // undeclared Zone: no batch handling
    }
    std::size_t moved = 0;
    for (auto& [player_id, entry] : entries_) {
        (void)player_id;
        if (entry.zone_id == zone_id && entry.state == EntryState::Online) {
            entry.state = EntryState::Suspended;
            entry.deadline_tick = now_tick + window_ticks;
            ++moved;
        }
    }
    return moved;
}

std::size_t PlayerDirectory::mark_suspended_by_gateway(std::uint32_t gateway_id,
                                                       std::uint64_t now_tick,
                                                       std::uint64_t window_ticks) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (gateway_id == 0) {
        return 0;  // undeclared gateway: no batch handling
    }
    std::size_t moved = 0;
    for (auto& [player_id, entry] : entries_) {
        (void)player_id;
        if (entry.binding.gateway_id == gateway_id && entry.state == EntryState::Online) {
            entry.state = EntryState::Suspended;
            entry.deadline_tick = now_tick + window_ticks;
            ++moved;
        }
    }
    return moved;
}

bool PlayerDirectory::resume(std::uint64_t player_id,
                             std::uint64_t session_id,
                             std::uint64_t anchor_epoch) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end() || it->second.state != EntryState::Suspended) {
        return false;
    }
    // §3-③ race-window guard: anchor on both token and epoch -- stale
    // session / stale epoch is rejected
    if (it->second.binding.session_id != session_id ||
        it->second.anchor_epoch != anchor_epoch) {
        return false;
    }
    it->second.state = EntryState::Online;  // §4 only the state column changes,
                                            // the entry stays
    it->second.deadline_tick = 0;
    return true;
}

std::uint64_t PlayerDirectory::evict_for_relogin(std::uint64_t player_id,
                                                 std::uint32_t reason) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end()) {
        return 0;
    }

    const auto old_epoch = it->second.anchor_epoch;
    Event event;
    event.kind = Event::Kind::SessionKicked;
    event.player_id = player_id;
    event.anchor_epoch = old_epoch;
    event.zone_id = it->second.zone_id;
    event.reason = reason;
    event.binding = it->second.binding;
    entries_.erase(it);
    emit(event);
    return old_epoch;
}

bool PlayerDirectory::moved(std::uint64_t player_id, const apollo::game::base::WorldAssignment& assignment,
                            std::uint64_t new_anchor_epoch,
                            std::uint32_t new_zone_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end() ||
        (it->second.state != EntryState::Online && it->second.state != EntryState::Leaving)) {
        return false;
    }

    it->second.assignment = assignment;
    it->second.assignment.route_version =
        it->second.assignment.route_version != 0 ? it->second.assignment.route_version : 1;
    if (new_anchor_epoch != 0) {
        it->second.anchor_epoch = new_anchor_epoch;
        advance_epoch_to(new_anchor_epoch + 1);
    }
    if (new_zone_id != 0) {
        it->second.zone_id = new_zone_id;
    }

    Event event;
    event.kind = Event::Kind::SessionMoved;
    event.player_id = player_id;
    event.anchor_epoch = it->second.anchor_epoch;
    event.zone_id = it->second.zone_id;
    event.binding = it->second.binding;
    event.assignment = it->second.assignment;
    emit(event);
    return true;
}

bool PlayerDirectory::begin_leave(std::uint64_t player_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto it = entries_.find(player_id);
    if (it == entries_.end() || it->second.state != EntryState::Online) {
        return false;
    }
    it->second.state = EntryState::Leaving;
    return true;
}

std::size_t PlayerDirectory::sweep(std::uint64_t now_tick) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::uint64_t> expired;
    for (const auto& [player_id, entry] : entries_) {
        if (entry.state == EntryState::Suspended && entry.deadline_tick != 0 &&
            now_tick >= entry.deadline_tick) {
            expired.push_back(player_id);
        }
    }

    for (const auto player_id : expired) {
        session_down(player_id, kReasonWindowExpired);
    }
    return expired.size();
}

bool PlayerDirectory::reconcile(const std::vector<std::uint64_t>& reported_online) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto local = online_ids();
    auto reported = reported_online;
    std::sort(local.begin(), local.end());
    std::sort(reported.begin(), reported.end());
    return local == reported;
}

std::size_t PlayerDirectory::snapshot_reset(
    const std::vector<std::uint64_t>& authoritative_online) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    // State-layer snapshot reset (§2): on mismatch, reconcile against the full
    // table -- entries the directory holds in excess are silently deleted with
    // no event (the two layers never backstop each other); entries reported
    // present but absent from the directory are left to the P3 full re-report
    // (the Zone side re-reports SessionUp), since at the single-process stage
    // the directory cannot reconstruct binding/assignment out of thin air
    // and only guarantees no wrongful deletion.
    std::size_t removed = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        const auto found =
            std::find(authoritative_online.begin(), authoritative_online.end(), it->first);
        if (found == authoritative_online.end()) {
            it = entries_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

std::size_t PlayerDirectory::intake_full_report(
    const std::vector<MirrorEntry>& sessions) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    // §6 recovery-phase intake (restore-not-kick): rebuild the directory from
    // the reporter's surviving sessions. Existing entries keep their epoch and
    // only refresh the binding/location columns (silent on the event face --
    // the epoch is unchanged, so refreshing the binding columns is
    // reconciliation repair, not a change); absent entries take the full
    // session_up event face (new epoch).
    std::size_t taken = 0;
    for (const auto& reported : sessions) {
        if (reported.player_id == 0) {
            continue;  // player-zero entry is illegal (belt-and-braces beyond the wire guard)
        }
        const auto it = entries_.find(reported.player_id);
        if (it != entries_.end()) {
            Entry& entry = it->second;
            entry.binding.session_id = reported.session_id;
            entry.binding.gateway_id = reported.gateway_id;
            entry.assignment = reported.assignment;
            entry.zone_id = reported.zone_id;
            entry.state = EntryState::Online;
            entry.deadline_tick = 0;
            ++taken;
            continue;
        }
        apollo::game::base::SessionBinding binding;
        binding.session_id = reported.session_id;
        binding.gateway_id = reported.gateway_id;
        session_up(reported.player_id, binding, reported.assignment, reported.zone_id);
        ++taken;
    }
    return taken;
}

const PlayerDirectory::Entry* PlayerDirectory::find(std::uint64_t player_id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    // Returning a raw pointer into the map would dangle after unlock once
    // another thread erases (audit P0#1). Return a copy in a thread_local
    // slot: the pointer stays valid until the next find() on this thread --
    // every caller either copies fields immediately or uses it for a
    // single-thread assertion; none holds it across find calls.
    static thread_local Entry slot;
    const auto it = entries_.find(player_id);
    if (it == entries_.end()) {
        return nullptr;
    }
    slot = it->second;
    return &slot;
}

std::vector<std::uint64_t> PlayerDirectory::online_ids() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::uint64_t> ids;
    ids.reserve(entries_.size());
    for (const auto& [player_id, entry] : entries_) {
        if (entry.state == EntryState::Online) {
            ids.push_back(player_id);
        }
    }
    return ids;
}

std::vector<std::uint64_t> PlayerDirectory::suspended_ids() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::uint64_t> ids;
    for (const auto& [player_id, entry] : entries_) {
        if (entry.state == EntryState::Suspended) {
            ids.push_back(player_id);
        }
    }
    return ids;
}

} // namespace apollo::game::session