#pragma once

#include "player_store/config.hpp"
#include "player_store/database_service.hpp"
#include "player_store/m1_server.hpp"
#include "player_store/migration_wire.hpp"
#include "apollo/data/orm/persist_journal.hpp"
#include "apollo/game/base/avatar_manager.hpp"
#include "apollo/game/session/player_directory.hpp"
#include "apollo/game/base/recovery.hpp"
#include "apollo/game/session/session_locator.hpp"
#include "apollo/protocol/messages.hpp"
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <atomic>

namespace player_store {

namespace protocol = apollo::protocol;

// Long-term player object and base business host (base).
class PlayerStore {
public:
    explicit PlayerStore(const PlayerStoreConfig& config,
                         std::unique_ptr<PlayerStorage> storage = nullptr);
    ~PlayerStore();

    // Start the server
    void start();

    // Stop the server
    void stop();

    // Whether running
    bool isRunning() const { return running_; }

    // Shutdown maintenance bit (G-3, attribute-sync §10.2-①): true = shutting down, the
    // acceptance face always answers with maintenance-in-progress (no new intents accepted)
    bool is_shutting_down() const { return shuttingDown_.load(); }

    // Actual listening port of the M1 acceptance face (valid after start(); 0 = not assembled) —
    // feeds the migration puller's dial-in address (937.source_host/port)
    std::uint16_t m1_listen_port() const {
        return m1Server_ ? m1Server_->listenPort() : 0;
    }

    // Acceptance face (the handler registered by start() is exactly this): dispatches by message
    // type. Exposed as the direct-test entry for the shutdown maintenance gate — the stub
    // transport tree has no real REP face, so socket round-trips cannot exercise acceptance
    // semantics
    std::vector<uint8_t> dispatchRequest(const std::vector<uint8_t>& data);

    std::shared_ptr<apollo::game::base::Avatar> activatePlayer(PlayerID playerId);
    bool bindSession(PlayerID playerId, const apollo::game::base::SessionBinding& binding);
    bool unbindSession(protocol::SessionID sessionId);
    std::shared_ptr<apollo::game::base::Avatar> findAvatar(PlayerID playerId) const;
    std::optional<PlayerID> findPlayerBySession(protocol::SessionID sessionId) const;

    // Directory event reporting source (P1-2, session-and-online-directory §2 event source ①):
    // bind/unbind produce SessionUp/SessionDown-shaped events that reach the manager-domain
    // directory through the sink (the authoritative table lives in the manager); in the
    // single-process stage the sink is injected by the host (silent by default when absent);
    // cross-process bus reporting follows in P3.
    void set_directory_event_sink(
        apollo::game::session::PlayerDirectory::EventSink sink);

    // Anchor-domain snapshot exit (P3-1 increment ③: the feed for full re-reporting during the
    // recovery phase — the process shell collects live sessions from the AvatarManager snapshot
    // and emits a FullReport)
    std::shared_ptr<apollo::game::base::AvatarManager> avatar_manager() const {
        return avatarManager_;
    }

    // ---- Player migration acceptance face (P0-2 route 2, step 1; backup-revive §9.2 five-step
    // ①②③ on the zone side; wire = contracts 933-938, codecs in base/migration_wire.hpp) ----

    // ① Stop writes (933 freeze): the anchor's journal segment is synchronously drained
    // (already-appended write-ahead segments → synchronous direct writes catch the profile up —
    // the low-frequency migration face is ms-scale; the save-queue path keeps serving auto-save
    // as before), then Transferring is set (a read-only state — later flushes skip anchors being
    // migrated). Unknown player → false.
    bool freezePlayer(PlayerID playerId);

    // Migration snapshot (936 snapshot payload; on success=false only error_message is
    // meaningful. Defined in migration_wire.hpp — shared by four faces: ② read-out, ②' staging,
    // ③ handover, and the puller)
    using PlayerSnapshotData = migration::SnapshotData;

    // ② Snapshot (935): precondition = already frozen (Transferring) — an unfrozen request is
    // rejected (prevents snapshotting a half-written state). Reads the profile JSON verbatim +
    // anchor metadata.
    PlayerSnapshotData snapshotPlayer(PlayerID playerId);

    // ②' Snapshot staging (the new-zone client side stages what it receives in 936 — consumed
    // when the ③ handoff is accepted; overwrite semantics = last writer wins; home_zone travels
    // with the snapshot since the 937 contract does not carry it)
    void storeMigrationSnapshot(PlayerID playerId, PlayerSnapshotData snapshot);

    // ③ Authority handover (937 handoff → 938 reply): persist the profile (atomic write) + build
    // the anchor (bind session + home zone) + set Online. accepted = the new epoch is in effect —
    // irrevocable thereafter (epochs are monotonic and the old epoch has already been judged
    // stale).
    bool adoptPlayer(PlayerID playerId, const std::string& profileJson,
                     std::uint64_t sessionId, std::uint32_t gatewayId,
                     std::uint32_t homeZoneId);

    // Dirty-anchor flush (P0-4): anchors with needs_save() are set to Saving and enqueued on the
    // save queue; shared by the shutdown protocol and auto-save; an explicit persistence face for
    // maintenance/tests (L132 settlement idempotency: the settled ring is persisted in the same
    // write as the profile, so acceptance needs to be able to force a flush). Returns the number
    // enqueued.
    // Self-synchronizing (takes the baseline inside storeMutex_) — callable from outside the
    // acceptance-face thread.
    std::size_t flushDirtyAvatars(const char* reason);

private:
    // Handle a database load request
    std::vector<uint8_t> handleDbLoadRequest(const std::vector<uint8_t>& request);

    // Handle a database save request
    std::vector<uint8_t> handleDbSaveRequest(const std::vector<uint8_t>& request);

    // Handle a query request
    std::vector<uint8_t> handleDbQueryRequest(const std::vector<uint8_t>& request);

    std::vector<uint8_t> handlePlayerActivateRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePlayerBindSessionRequest(const std::vector<uint8_t>& request);

    // Player migration family acceptance (P0-2 route 2; demultiplexing in the dispatchRequest
    // 933/935/937 cases)
    std::vector<uint8_t> handlePlayerFreezeRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePlayerSnapshotRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePlayerHandoffRequest(const std::vector<uint8_t>& request);

    // Settlement score credit acceptance (P1 core business and settlement migration; 958 — World
    // settlements come back as a business request, anchor write authority is in this store;
    // idempotency belongs to the caller's ledger)
    std::vector<uint8_t> handlePlayerScoreCreditRequest(const std::vector<uint8_t>& request);

    // Take the next persistence generation (L64 Base half; called while holding storeMutex_):
    // increments within the ledger; a missing ledger entry is seeded as max(the true-source
    // seed_hint held by the caller, the current profile generation) — at most one loadPlayer
    // backfill per player per process. The return value is the writeGen of this persistence
    // payload.
    std::uint64_t nextWriteGen(PlayerID playerId, const std::uint64_t* seed_hint);

    // Refund a generation after a failed persistence (L120 cross-process adjudication,
    // field-tested fix): a rejected savePlayer (database-half floor rejection / transient
    // unreachability) must not burn a generation — the ledger rolls back to this payload's value
    // and the retry reuses the same generation (the database half accepts idempotently at the
    // same generation, so a replay of a write that truly landed is not double-counted). Otherwise
    // auto-save retries every tick with an incrementing ledger and within a few ticks catches up
    // to or passes the floor: a late write from the old process flips from "always rejected" to
    // "always eventually accepted", breaking the invariant that after handover the old process's
    // marked value must be ≤ the floor (L64).
    void refundWriteGen(PlayerID playerId, std::uint64_t used);

    // Landing adjudication and route resolution (PLAYER_ASSIGN_WORLD / PLAYER_RESOLVE_ROUTE)
    // have been split out into the baseappmgr domain (directory + dispatch face, direct
    // descendants of BW OnlineDirectory; currently carried by the login process).

    // Handle a heartbeat
    std::vector<uint8_t> handlePing(const std::vector<uint8_t>& request);

    // Auto-save loop
    void autoSaveLoop();

    // journal write-ahead and its consumer side (P1-5): appendJournal returns the segment's
    // global sequence (0 = write failed) — the SaveTask records the watermark at persistence and
    // drain skips segments already superseded by a newer landed one (old snapshots never flow
    // backwards)
    std::uint64_t appendJournal(const PlayerData& data);
    std::size_t drainJournal();

    int64_t getCurrentTimeMs() const;
    std::shared_ptr<apollo::game::base::Avatar> activateAvatar(PlayerID playerId);
    void finalizeSave(PlayerID playerId, bool success, std::uint64_t journalSeq);

    PlayerStoreConfig config_;
    std::unique_ptr<PlayerStorage> database_;
    std::unique_ptr<SaveQueue> saveQueue_;
    std::unique_ptr<apollo::data::journal::PersistJournal> journal_;
    std::unique_ptr<apollo::game::base::RecoveryCoordinator> recovery_;
    std::shared_ptr<apollo::game::base::AvatarManager> avatarManager_;
    std::shared_ptr<apollo::game::session::SessionLocator> sessionLocator_;
    apollo::game::session::PlayerDirectory::EventSink directoryEventSink_;

    // Save serialization (P2 save-race close-out): the single serialization point for anchor
    // state/dirty-flag changes, journal appends, and save enqueueing — auto-save, RPC acceptance,
    // save callbacks, and migration freezes interleave atomically here; persistence I/O happens
    // entirely outside the lock (the SaveQueue worker face serializes per-player by slot, see
    // database_service.hpp enqueue). Lock order: storeMutex_ → SaveQueue/PersistJournal internal
    // locks; never the reverse.
    mutable std::mutex storeMutex_;

    std::atomic<bool> running_{false};
    std::atomic<bool> shuttingDown_{false};  // Shutdown five-phase idempotency gate + maintenance bit (G-3)

    // M1 base acceptance face (P4-4 batch ③; m1Port = 0 = not assembled)
    std::unique_ptr<PlayerStoreLinkServer> m1Server_;

    // Migration snapshot staging (P0-2 route 2, step ②': landed on receiving 936, consumed and
    // taken away when the ③ handoff is accepted)
    std::unordered_map<PlayerID, PlayerSnapshotData> migrationSnapshots_;

    // Adopted-authority epoch high watermark (P3-6 duplicate-handover rejection): player → the
    // largest new_epoch already adopted. A handoff new_epoch ≤ the watermark = duplicate/stale-
    // epoch handover, rejected — a late old 937 would otherwise adopt a second time from the
    // staged snapshot (or by re-pulling the old profile on the spot) and overwrite post-migration
    // new writes on the target side. In-process ledger (same lifetime as migrationSnapshots_);
    // a target-process restart inside the migration window is the §9.2 human-intervention case,
    // not auto-adjudicated.
    std::unordered_map<PlayerID, std::uint64_t> adoptedEpochs_;
    // Writer-held write-generation ledger (L64 Base half): player → the generation this process
    // has persisted. Seed = the profile generation loaded on first activate/adopt (continues
    // across restarts), incremented before every persistence — the database half only checks
    // monotonicity (higher accepted / same generation idempotent / lower rejected), so after
    // handover the old process holds no valid ledger, its marked value must be ≤ the database
    // floor, and late writes are rejected.
    std::unordered_map<PlayerID, std::uint64_t> writeGens_;

    // Adopt persistence watermark (save-serialization batch): player → the journal global
    // sequence at adopt time. drain entries replaying with a sequence < the watermark are
    // pre-adopt snapshots from the old domain — consumed but not persisted (the adopt direct
    // write is already the final value and replaying the old entry would overwrite it); entries
    // after the watermark are new-domain writes and persist as usual. Same lifetime as
    // adoptedEpochs_ (in-process ledger).
    std::unordered_map<PlayerID, std::uint64_t> adoptWatermarks_;

    // Landed watermark (save-serialization batch): player → the journal segment global sequence
    // of the last persisted SaveTask. drain entries replaying with a sequence ≤ the watermark
    // have been superseded by an updated or same-version persistence — consumed but not
    // persisted (prevents an old snapshot flowing backwards through journal replay over newer
    // data); entries > the watermark are the only carrier for payloads skipped by merging (e.g.
    // a coalesce-rejected RPC save) and persist through the queue as usual. As above: in-process
    // ledger, reset on restart (restart replay applies everything = recovery semantics).
    std::unordered_map<PlayerID, std::uint64_t> landedSeqs_;

    std::thread autoSaveThread_;
};

// Report entry collection (P3-1 increment ③; called by the base host after the data-ownership
// switch): store anchor snapshots → directory mirror entries. A report entry's zone is the
// hosting domain (the caller's host domain, on the same terms as FleetReporter's zone), not the
// anchor's home_zone_id (original zone): a directory entry's zone is the routing key for
// death lookups and migration redirects — after migration the player is carried by the target
// domain, and periodic re-reporting under the old original zone would roll back an already
// redirected ④ entry in intake (P3-5 migration-chain field fix). Frozen anchors (Transferring)
// leave the registered set (§9.2 ①): with writes stopped and authority in transit they are no
// longer live sessions of this domain — periodic re-reporting must no longer file them under
// this domain's zone (otherwise intake rolls the ④ redirected entry back to the source domain
// and the directory flips back and forth between the two reporting parties). When ⑤ is not
// wired up, anchors remain Transferring, i.e. continuously absent from re-reports — the target
// domain holds reporting authority exclusively.
std::vector<apollo::game::session::MirrorEntry> collect_mirror_entries(
    const PlayerStore& store, std::uint32_t hosting_zone);

} // namespace player_store
