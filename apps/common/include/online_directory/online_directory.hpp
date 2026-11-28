#pragma once

#include "apollo/game/session/directory_mirror.hpp"
#include "apollo/game/session/player_directory.hpp"
#include "apollo/game/session/session_locator.hpp"
#include "apollo/game/base/world_assignment.hpp"
#include "apollo/protocol/messages.hpp"
#include "online_directory/m1_server.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace online_directory {

namespace protocol = apollo::protocol;
using PlayerID = protocol::PlayerID;

// OnlineDirectory server — directory + placement arbitration (direct descendant of BigWorld OnlineDirectory).
//
// Responsibilities (scheduling face):
//   - Directory: global mappings player->apollo::game::base::SessionBinding / player->apollo::game::base::WorldAssignment
//   - Placement arbitration: assignWorld / clearWorldAssignment
//   - Route resolution: ResolveRoute (lets gateway ask "which world the player is in, via which gateway")
//
// Boundary: carries no player data (Avatar resident data belongs to baseapp) and never mutates another
// process's memory — this process only maintains its own directory tables.
class OnlineDirectory {
public:
    explicit OnlineDirectory(uint16_t port, std::string host = "0.0.0.0");
    ~OnlineDirectory();

    void start();
    void stop();

    bool isRunning() const { return running_; }

    // ---- Directory arbitration (in-memory state is authoritative) ----
    bool assignWorld(PlayerID playerId, const apollo::game::base::WorldAssignment& assignment);
    bool clearWorldAssignment(PlayerID playerId);
    bool bindSession(PlayerID playerId, const apollo::game::base::SessionBinding& binding);
    bool unbindSession(protocol::SessionID sessionId);

    // Internal: migration orchestration refreshes the route projection (§9.2 step 4 — refresh
    // the owning Base endpoint; drain/admission gate expiry does not apply here; migration is an
    // authoritative internal operation).
    void updateWorldAssignment(PlayerID playerId, const apollo::game::base::WorldAssignment& assignment);

    // ---- Directory queries ----
    std::optional<PlayerID> findPlayerBySession(protocol::SessionID sessionId) const;
    std::optional<apollo::game::base::WorldAssignment> resolveWorldAssignment(
        PlayerID playerId,
        protocol::SessionID sessionId = 0
    ) const;
    std::optional<apollo::game::base::SessionBinding> resolveSessionBinding(
        PlayerID playerId,
        protocol::SessionID sessionId = 0
    ) const;

    // ---- Online directory (P1-2: directory semantics upgrade — behavioral contract in PlayerDirectory) ----
    // Entry-level truth lives in directory_; SessionLocator/assignments_ remain route projections
    // (ResolveRoute consumers unchanged). Top-account pre-arbitration, the event family, reconciliation
    // and anchor_epoch are all carried by the directory; cross-process mirroring via
    // set_directory_event_listener.
    const apollo::game::session::PlayerDirectory& directory() const { return directory_; }

    // Pass-through for epoch high-water-mark persistence (prerequisite of the backup-revive §9.5
    // main plan: attach during process-shell assembly so a restart resumes without regress;
    // semantics in the PlayerDirectory comments).
    void attach_epoch_store(const std::string& path) {
        directory_.attach_epoch_store(path);
    }

    // Append-mode directory event listener (P3-1 increment 2: the cross-process mirror publisher
    // is wired in by the process shell; invoked after the default logging face). Repeated
    // setting: the last registered listener wins.
    void set_directory_event_listener(
        apollo::game::session::PlayerDirectory::EventSink listener);

    // Admission gate (P3-1 increment 3: recovery-phase exclusivity — injection point for
    // rejecting new work). When gate returns false, bindSession/assignWorld reject (wire reply
    // success=false). Unset means always allow.
    void set_admission_gate(std::function<bool()> gate);

    // Update drain gate (wires the backup-revive §8 route-1 gap / the §9.1 manager row for the
    // "stop assigning new players" state): while set, bindSession/assignWorld reject new work —
    // placements no longer point at formations entering the update window (skeleton formations have
    // a single zone, so the global gate = the per-zone gate). Shares gate semantics with recovery-phase
    // rejection (§9.6 admission gate row); draining does not block queries/reconciliation/mirroring.
    void set_drain(bool on);
    [[nodiscard]] bool drain_active() const noexcept {
        return drain_.load(std::memory_order_acquire);
    }

    // Full-report intake pass-through (P3-1 increment 3: each Zone/gateway fully re-reports during
    // recovery -> PlayerDirectory::intake_full_report, restore-not-kick semantics)
    std::size_t intake_directory_full_report(
        const std::vector<apollo::game::session::MirrorEntry>& sessions);

    // Pass-through for the §6 death-row window disposition (leftover item of the G-1 close-out
    // batch: host process death -> the directory batch reverse-resolves entries into the
    // keep-alive window). Semantics in PlayerDirectory::mark_suspended_by_zone /
    // mark_suspended_by_gateway (touches Online only, emits no events, rejects reverse-lookup key 0).
    std::size_t suspend_zone_sessions(std::uint32_t zone_id,
                                      std::uint64_t now_tick,
                                      std::uint64_t window_ticks);
    std::size_t suspend_gateway_sessions(std::uint32_t gateway_id,
                                         std::uint64_t now_tick,
                                         std::uint64_t window_ticks);

    // Acceptance face (the handler registered by start() is this one): dispatch by message type.
    // Exposed as the M1 control-plane handler pass-through (P4-4 batch 4) — nng REP was retired in
    // batch 5; this face is the sole acceptance face.
    std::vector<uint8_t> dispatchRequest(const std::vector<uint8_t>& data);

    // M1 control-plane assembly (P4-4 batch 4; call before start. port 0 = face off by default)
    void set_m1_face(std::uint16_t port, std::string route_json) {
        m1_enabled_ = true;
        m1_port_ = port;
        m1_route_json_ = std::move(route_json);
    }
    std::uint16_t listenPort() const { return m1Server_ ? m1Server_->listenPort() : 0; }

    // ---- Player migration orchestration (P0-2 route 2 five steps, backup-revive §9.2) ----
    struct MigrationResult {
        bool ok = false;
        std::string error_message;      // failing step (1 freeze writes / 3 hand off write ownership / 4 re-point)
        std::uint64_t new_epoch = 0;    // epoch delivered at step 3 (valid when ok)
        std::uint32_t new_zone_id = 0;  // re-point destination from step 4 (valid when ok)
        int64_t freeze_ms = 0;
        int64_t handoff_ms = 0;
        int64_t total_ms = 0;
    };

    // Step 1 freeze writes (933) -> step 3 hand off write ownership (937 carries the source
    // address; the new zone pulls 935/936 on site) -> step 4 re-point the directory and push a
    // snapshot immediately (§9.2 step 4: no waiting for the 10s snapshot cycle). Synchronous
    // serial calls (concurrency defaults to 1, §9.3; parameter naming belongs to the wiring batch).
    // Step 5 release belongs to the gateway upstream buffer face (§9.9-2). Irreversible after
    // step 3 — step 3 failure is returned as-is (old side stays Transferring, §9.2 "skip this
    // round + escalate to manual intervention").
    MigrationResult migratePlayer(std::uint64_t player_id,
                                  const std::string& source_host,
                                  std::uint16_t source_port,
                                  const std::string& target_host,
                                  std::uint16_t target_port,
                                  std::uint32_t target_zone_id);

    // Directory snapshot publisher (§9.2 step 4): once injected, migratePlayer pushes a full
    // snapshot immediately after re-pointing; if unset, the host main loop pushes on a timer
    // (snapshot cycle backstop).
    void set_snapshot_publisher(
        std::shared_ptr<apollo::game::session::DirectoryPublisher> publisher);

    // Window-full sweep pass-through (§4 tick-driven): expired Suspended -> delete the entry +
    // SessionDown(kReasonWindowExpired) (the event chain automatically enters the mirror face).
    // Returns the number finalized.
    std::size_t sweep_suspended(std::uint64_t now_tick);

    // Reconciliation (30s period, owner-driven): compares the reported online set against the
    // directory; mismatches take the snapshot-reset path. Returns whether they agree (driven by
    // a periodic timer from P3; in the single-process phase triggered by tests/ops).
    bool reconcileDirectory(const std::vector<PlayerID>& reported_online) const;

private:
    std::vector<uint8_t> handlePlayerAssignWorldRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePlayerResolveRouteRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePlayerMigrateRequest(const std::vector<uint8_t>& request);
    std::vector<uint8_t> handlePing(const std::vector<uint8_t>& request);

    // Directory entry -> mirror entry collection (feeds the immediate push after re-pointing in
    // §9.2 step 4; same shape in the main shell)
    std::vector<apollo::game::session::MirrorEntry> collectMirrorEntries() const;

    int64_t getCurrentTimeMs() const;

    std::string host_;
    uint16_t port_;
    std::atomic<bool> running_{false};

    // M1 control plane (P4-4 batch 4; m1_port_ = 0 means not assembled)
    std::uint16_t m1_port_ = 0;
    bool m1_enabled_ = false;
    std::string m1_route_json_;
    std::unique_ptr<M1ControlServer> m1Server_;

    // Migration request-id idempotence ledger (P3-6 duplicate orchestration rejection):
    // player -> (request_id, success reply frame). Replays with request_id != 0 return the cached
    // reply directly (no re-run of steps 1/3/4 — duplicate orchestration would re-pull the snapshot
    // at an old generation and take over the target a second time); failures are not cached (ops
    // retrying the same id = genuine re-run, so a network-state failure can self-heal);
    // request_id = 0 = caller supplied no id, so nothing is stored or looked up (always really runs).
    // The M1 control plane's single pump thread serializes acceptance, so no lock is needed.
    std::unordered_map<PlayerID, std::pair<std::uint64_t, std::vector<uint8_t>>>
        migrateReplies_;

    // Directory: session<->binding bidirectional mapping reuses SessionLocator (locks included);
    // the player->assignment directory is private to this process, guarded by its own mutex.
    // P1-2: entry-level truth upgraded to PlayerDirectory (top-account/event family/epoch/reconciliation).
    apollo::game::session::SessionLocator sessionLocator_;
    mutable std::mutex assignmentsMutex_;
    std::unordered_map<PlayerID, apollo::game::base::WorldAssignment> assignments_;
    apollo::game::session::PlayerDirectory directory_;
    apollo::game::session::PlayerDirectory::EventSink directory_listener_;
    std::function<bool()> admission_gate_;
    std::atomic<bool> drain_{false};  // update drain gate (§8 route 1; set by the main loop)

    // Player migration orchestration (§9.2): snapshot publisher (immediate push on step-4 re-point)
    // + monotonic orchestration request_id sequence (correlation key for steps 1/3, monotonic within
    // the process)
    std::shared_ptr<apollo::game::session::DirectoryPublisher> snapshot_publisher_;
    std::atomic<std::uint64_t> migrateSeq_{1};
};

} // namespace online_directory
