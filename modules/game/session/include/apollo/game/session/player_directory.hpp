#pragma once

#include "apollo/game/base/avatar.hpp"
#include "apollo/game/base/world_assignment.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace apollo::game::session {

// Mirror/re-report entry (common currency of the cross-process projection surface,
// G-1 closeout batch increments 2/3; the locator-side projection of a directory
// entry, no gateway_addr -- the mirror is a locator surface, not a connection
// surface). Forward declaration + post-class definition (member signature
// visibility), preventing player_directory <-> directory_mirror circular includes.
struct MirrorEntry;

// PlayerDirectory (online directory) -- P1-2, the single-process landing of the
// session-and-online-directory design (§9 P2 form: in-process table of the
// baseappmgr domain process).
//
// Behavior contract (this class is the contract; unit tests assert item by item):
//   - Data model (§1): entry = apollo::game::base::SessionBinding + apollo::game::base::WorldAssignment + state +
//     anchor_epoch + deadline_tick + zone_id; all in-memory hash, nothing persisted.
//   - State machine (§1): (none)->Online->Suspended->Removed / Online->Leaving->Removed;
//     any state + new login hit -> old Removed(kicked) + new entry.
//   - Eviction (§3): new beats old -- the old entry is deleted and emits SessionKicked,
//     the new entry is allocated a new anchor_epoch; resume/late events of the old
//     epoch are rejected as invalid (§3-③).
//   - Disconnect window (§4): mark_suspended enters Suspended (deadline = now+window);
//     a successful resume returns to Online (only the state column changes); sweep
//     expiry deletes the entry + SessionDown.
//   - Idempotency/out-of-order (§2): events carry (player_id, anchor_epoch); late
//     events of an old epoch are dropped; set semantics are naturally idempotent.
//   - Reconciliation (§2): reconcile compares the reported online set; mismatch
//     returns false, and snapshot_reset performs a full reset (DirectorySnapshot
//     semantics, 30s period driven by the owner).
//
// Event surface (the single-process form of the §8 message surface): every change
// produces a DirectoryEvent (SessionUp/Down/Moved/Kicked), dispatched synchronously
// via set_event_sink; cross-process mirror/bus deferred to P3.
class PlayerDirectory {
public:
    // ---- Event family (§8: the single-process stage is the in-process form of the message surface) ----
    struct Event {
        enum class Kind : std::uint8_t {
            SessionUp = 0,   // register anchor (admission passed + Zone accepted)
            SessionDown,     // explicit offline / window-full termination
            SessionMoved,    // landing migration (scene change / cross-Zone handoff)
            SessionKicked,   // eviction kick (manager -> old Zone)
        };

        Kind kind = Kind::SessionUp;
        std::uint64_t player_id = 0;
        std::uint64_t anchor_epoch = 0;      // idempotency key + contention arbitration key
        std::uint32_t zone_id = 0;           // host Zone (single-process = 0)
        std::uint32_t reason = 0;            // Down/Kicked reason code (0 = unspecified)
        apollo::game::base::SessionBinding binding;              // carried by Up/Moved/Kicked
        apollo::game::base::WorldAssignment assignment;          // carried by Up/Moved
    };

    using EventSink = std::function<void(const Event&)>;

    // Offline reason codes (framework-reserved range; business range extends with errors.xml)
    static constexpr std::uint32_t kReasonLogout = 1;
    static constexpr std::uint32_t kReasonWindowExpired = 2;
    static constexpr std::uint32_t kReasonKickedByRelogin = 3;

    // Entry state (§1 state-machine column)
    enum class EntryState : std::uint8_t { Online = 0, Suspended, Leaving };
    struct Entry {
        apollo::game::base::SessionBinding binding;
        apollo::game::base::WorldAssignment assignment;
        EntryState state = EntryState::Online;
        std::uint64_t anchor_epoch = 0;      // Nth session of the same account (starting from 1)
        std::uint64_t deadline_tick = 0;     // Suspended window deadline (tick number)
        std::uint32_t zone_id = 0;
    };

    void set_event_sink(EventSink sink);

    // ---- Write path (§2 three event sources -> directory) ----

    // Register anchor: called after admission passes + Zone accepts. No entry -> Online + SessionUp;
    // existing entry (Online/Suspended/Leaving alike) -> eviction (§3): the old entry emits
    // SessionKicked then is deleted, the new entry is written and allocated a new epoch. Returns the new
    // entry's epoch (player_id == 0 returns 0 with no side effects).
    std::uint64_t session_up(std::uint64_t player_id,
                             const apollo::game::base::SessionBinding& binding,
                             const apollo::game::base::WorldAssignment& assignment,
                             std::uint32_t zone_id = 0);

    // Explicit offline (logout/entity destruction): delete entry + SessionDown. Unknown player false.
    bool session_down(std::uint64_t player_id, std::uint32_t reason = kReasonLogout);

    // Disconnect enters keep-alive window: Online -> Suspended (deadline = now_tick + window_ticks).
    // Unknown or non-Online entry false (Leaving does not return to the window).
    bool mark_suspended(std::uint64_t player_id,
                        std::uint64_t now_tick,
                        std::uint64_t window_ticks);

    // Disconnect keep-alive window -- bulk reverse-lookup handling (§6 Zone/gateway death row;
    // landing of the G-1 closeout batch leftover item): when a host process (Zone/gateway) dies,
    // reverse-look-up by the locator column and move all Online entries into Suspended at once
    // (deadline = now_tick + window_ticks). Contract:
    //   - only touch Online entries (already-Suspended ones do not reset the window -- same
    //     semantics as entry-level mark_suspended; Leaving does not return to the window);
    //   - emit no event (§4/§8: Suspended migration has no event-family member -- the window-full
    //     sweep's SessionDown / resume's re-report are the visible surface);
    //   - reverse-lookup key 0 = undeclared (Zone unassigned / not formed into a fleet), rejects bulk
    //     handling and returns 0.
    // Returns the number of migrated entries.
    std::size_t mark_suspended_by_zone(std::uint32_t zone_id,
                                       std::uint64_t now_tick,
                                       std::uint64_t window_ticks);
    std::size_t mark_suspended_by_gateway(std::uint32_t gateway_id,
                                          std::uint64_t now_tick,
                                          std::uint64_t window_ticks);

    // resume: Suspended -> Online (§4 only the state column changes). Validates the (session_id,
    // anchor_epoch) double anchor -- resume of an old session/old epoch is rejected (§3-③ race window).
    bool resume(std::uint64_t player_id,
                std::uint64_t session_id,
                std::uint64_t anchor_epoch);

    // Eviction (§3 new beats old): hit an existing entry -> delete + SessionKicked, return the old epoch;
    // no entry returns 0 (the new entry is written by session_up).
    std::uint64_t evict_for_relogin(std::uint64_t player_id,
                                    std::uint32_t reason = kReasonKickedByRelogin);

    // Landing migration (scene change / cross-Zone handoff): update assignment + SessionMoved.
    // Only Online/Leaving states can migrate; unknown player false.
    // new_anchor_epoch nonzero = path-2 migration transfers write authority (backup-revive §9.2 ③):
    // the entry's epoch key advances to the new value (late receipts of the old epoch are rejected as
    // invalid -- the existing token-and-epoch double-anchor arbitration), the SessionMoved event
    // carries the new epoch; the watermark advances with it (next = max(next, new+1), subsequent
    // session_up allocations never regress). 0 = epoch unchanged (existing same-zone scene-change
    // semantics).
    // new_zone_id nonzero = the entry's zone reverse-lookup key is retargeted in sync (required for
    // cross-zone migration -- mark_suspended_by_zone looks up by it); 0 = zone unchanged.
    bool moved(std::uint64_t player_id, const apollo::game::base::WorldAssignment& assignment,
               std::uint64_t new_anchor_epoch = 0, std::uint32_t new_zone_id = 0);

    // Explicit logout intermediate state (§1 Leaving): Online -> Leaving; unknown/non-Online false.
    bool begin_leave(std::uint64_t player_id);

    // Window sweep (driven by manager tick): expired Suspended -> delete entry + SessionDown
    // (kReasonWindowExpired). Returns the number of terminated entries.
    std::size_t sweep(std::uint64_t now_tick);

    // ---- Reconciliation (§2 period 30s, driven by the owner) ----

    // Compare the reported online set with the directory's Online set: identical returns true; mismatch
    // false (the difference is visible via online_ids()/missing semantics, backstopped by snapshot_reset).
    bool reconcile(const std::vector<std::uint64_t>& reported_online) const;

    // Snapshot reset (DirectorySnapshot Reply semantics): full reset from the authoritative reported
    // set -- entries extra in the directory are silently deleted (no event: reconciliation mismatch
    // belongs to the state layer, §2 and the event layer do not backstop each other), returns the
    // number deleted.
    std::size_t snapshot_reset(const std::vector<std::uint64_t>& authoritative_online);

    // Full-report intake (§6 recovery phase, G-1 closeout batch increment ③; restore-not-kick):
    // the reporter (Zone/gateway process) rebuilds the directory from existing sessions -- an existing
    // entry keeps its epoch and only refreshes the binding/locator columns (the eviction arbitration
    // key does not drift across process restarts), a missing entry is written via session_up
    // (new epoch + SessionUp event surface as usual), and it **never emits Kicked** (no eviction
    // during recovery). An empty report does not clear the directory (intake is incremental rebuild,
    // not reset). Returns the intake count.
    std::size_t intake_full_report(const std::vector<MirrorEntry>& sessions);

    // ---- epoch watermark persistence (backup-revive §9.5 main-plan prerequisite: next_epoch_
    // increments in memory with no recovery -- it resets to zero after a baseappmgr restart, the
    // N+1th session epoch of the same account may regress, and rejecting stale epochs would wrongly
    // kill a legitimate new session) ----

    // attach the watermark file (assembled once at process startup, called before session_up
    // allocation): if the file exists, read it back -- next_epoch_ = max(file value, 1), restarts
    // continue without regression; then persist the current watermark once to establish the baseline.
    // Without attach, behavior is unchanged (existing unit-test surface fully preserved).
    void attach_epoch_store(const std::string& path);

    // Explicitly raise the watermark (for path-2 write-authority transfer / external recovery
    // sources): next_epoch_ = max(next_epoch_, floor_value) and persist; returns the raised watermark
    // (monotonic, never regressing, semantics = the next epoch to be allocated, same contract as the
    // file/attach).
    std::uint64_t advance_epoch_to(std::uint64_t floor_value);

    // Whether the most recent watermark write succeeded (false = filesystem error; allocation
    // proceeds as usual -- availability first, regression risk is backstopped by the recovery-phase
    // max semantics, the observable surface is left to ops walkthrough).
    bool epoch_store_ok() const noexcept { return epoch_store_ok_; }

    // ---- Query surface (§5 single source of truth) ----

    const Entry* find(std::uint64_t player_id) const;
    std::vector<std::uint64_t> online_ids() const;
    std::vector<std::uint64_t> suspended_ids() const;
    // Lock-held size read (a single-word size_t read is tear-free under concurrent mutation, but the
    // strict contract holds the lock; lock failure is a process-level exception, noexcept
    // termination is acceptable)
    [[nodiscard]] std::size_t size() const noexcept {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return entries_.size();
    }

private:
    void emit(const Event& event);
    // Persist the watermark (tmp+rename atomic write, value = next epoch to be allocated); not
    // attached or path unwritable returns false (allocation proceeds as usual).
    bool persist_epoch_floor();

    // Thread safety (audit P0#1 fix 2026-11-12): the M1 pump thread (bindSession/assignWorld)
    // and the login fleetLoop thread (sweep/suspend) previously mutated the same entries_ without a
    // lock -> iterator invalidation/UAF. recursive: there are nested calls between methods
    // (session_up->evict_for_relogin, moved->advance_epoch_to, intake_full_report->session_up,
    // sweep->session_down, reconcile->online_ids), and a plain mutex would self-deadlock. All public
    // entry points are serialized by holding the lock.
    mutable std::recursive_mutex mutex_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::uint64_t next_epoch_ = 1;           // in-process monotonic; eviction/resume contention arbitration key
    std::string epoch_store_path_;           // watermark file (empty = not attached)
    bool epoch_store_ok_ = true;             // result of the most recent watermark write
    EventSink sink_;
};

// Mirror/re-report entry definition (post-class: references the complete EntryState type)
struct MirrorEntry {
    std::uint64_t player_id = 0;
    std::uint64_t anchor_epoch = 0;
    std::uint64_t session_id = 0;
    std::uint32_t gateway_id = 0;
    std::uint32_t zone_id = 0;
    PlayerDirectory::EntryState state = PlayerDirectory::EntryState::Online;
    apollo::game::base::WorldAssignment assignment{};

    [[nodiscard]] bool operator==(const MirrorEntry&) const noexcept = default;
};

} // namespace apollo::game::session