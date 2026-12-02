#include "world_app/world_app.hpp"
#include "world_app_detail.hpp"
#include <chrono>
#include <limits>

namespace world_app {

namespace {

// Library-surface log outlet (single definition in detail; this TU forwards --
// definition lives in world_app.cpp)
apollo::core::log::Logger& worldLog() {
    return detail::world_log();
}

// Constant-time string equality (L109 auth-credential face): credential checks
// must not leak the first differing byte via a timing side channel -- compare
// the length first (whether that leaks length is out of scope), then accumulate
// XOR over all bytes without early exit. Follows the OpenSSL CRYPTO_memcmp
// contract in apps/interfaces/src/callback_verifier.cpp:73.
bool constant_time_string_equal(const std::string& a, const std::string& b) {
    bool equal = a.size() == b.size();
    unsigned char mismatch = 0;
    const std::size_t span = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < span; ++i) {
        mismatch |= static_cast<unsigned char>(a[i]) ^
                    static_cast<unsigned char>(b[i]);
    }
    return equal && mismatch == 0;
}
} // namespace

//==============================================================================
// cell registration and retirement (961 admission ruling / link-down suspect /
// heartbeat removal / 963 retire orchestration)
//==============================================================================

void WorldApp::onCellRegister(const std::string& peer,
                              const CellRegisterRequest& request) {
    // 960 admission (L101 first registration slice; this callback runs in the
    // kernel-thread pump context -- the registry is single-thread-owned and
    // lock-free, and the admission point replies 961 synchronously). request_id
    // = 0 is reserved (no reply, no registration).
    // The auth-credential face has landed (L109): when registerToken is
    // non-empty, admission requires a byte-identical credential match (rejecting
    // forged registrations, see below); empty = auth off (same bare-frame
    // convention as 944/952/956).
    if (request.request_id == 0) {
        return;
    }
    const auto reply = [&](bool accepted, std::int32_t code, const std::string& detail) {
        if (m1Link_) {
            m1Link_->sendCellRegisterReply(peer, request.request_id, accepted, code,
                                           config_.m1AuthorityEpoch, request.cell_id,
                                           detail);
        }
    };
    if (request.cell_id == 0 || request.start_epoch == 0) {
        // Gap 1: an invalid identity/epoch is explicitly rejected -- the logical
        // ID and startup epoch are prerequisites of registration (PID/IP is not
        // an identity; 0 means absent)
        reply(false, kCellRegisterRejectedInvalid, "invalid cell_id or start_epoch");
        return;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    // Startup credential self-proof (L109 auth-credential face): when World's
    // config.registerToken is non-empty, the cell-reported credential must match
    // byte-identically for admission -- the credential source injected via the
    // environment by the deployer rejects credential-less or wrong-credential
    // forged registrations. Empty config = auth off (any value is accepted,
    // including undeclared; same bare-frame convention as 944/952/956).
    // Credentials never reach publicly readable logs (the detail is boolean
    // only). Constant-time comparison matters because non-fixed-length
    // std::string operator!= short-circuits at the first differing byte,
    // allowing byte-by-byte enumeration via a timing side channel (see
    // constant_time_string_equal). The credential ruling precedes the epoch and
    // compat rulings: a probe with no/wrong credential always gets code 6,
    // leaking no registration state through whether the cell_id is registered
    // or what its startup epoch is (no per-cell_id enumeration oracle). Code 6
    // triggers self-freezing on the cell side (the freeze condition in
    // cell_register_client), so a stale-epoch executor with an expired/rotated
    // credential still receives an isolation signal and cannot lose it to a
    // code 3/5 reply jumping the gun.
    if (!config_.registerToken.empty()
        && !constant_time_string_equal(request.credential, config_.registerToken)) {
        reply(false, kCellRegisterRejectedCredential, "register credential mismatch");
        return;
    }
    auto it = cellRegistrations_.find(request.cell_id);
    // The epoch ruling precedes the compat ruling (code 3 before code 5): a
    // stale-epoch revival self-freezes and isolates on code 3 (client
    // semantics) -- if code 5 replies first, the stale executor loses its
    // self-isolation signal.
    if (it == cellRegistrations_.end()) {
        // Stale-executor isolation (L101 isolation slice): an epoch watermark --
        // removal forgets the registration, but a higher epoch previously
        // accepted by this process still rejects stale-epoch revival (a stale
        // end cannot exploit removal to pose as a first registration; the same
        // epoch = the same incarnation reconnecting after link-down, allowed
        // through the first-registration path. In-memory watermark; persistent
        // tombstones follow the management journal batch)
        const auto wm = cellEpochWatermarks_.find(request.cell_id);
        if (wm != cellEpochWatermarks_.end() && request.start_epoch < wm->second) {
            reply(false, kCellRegisterRejectedStaleEpoch,
                  "stale epoch: watermark=" + std::to_string(wm->second));
            return;
        }
    } else if (request.start_epoch < it->second.start_epoch) {
        // §4.4: a stale epoch cannot overwrite a newer registration (a restart
        // obtains a new epoch -- the old connection's callback is rejected and
        // the registration keeps the new epoch; stale-executor isolation follows
        // in a later L101 slice)
        reply(false, kCellRegisterRejectedStaleEpoch,
              "stale epoch: registered=" + std::to_string(it->second.start_epoch));
        return;
    }
    // Contract compat ruling (960 version/compat slice + L109 compat-range
    // whitelist face, the version face of §4.3 "World verifies ownership,
    // version, and identity"): the declared projection must fall inside
    // [this process's projection ∪ compatWhitelist] to be accepted --
    // undeclared (0) is unverifiable and always rejected with code 5. A
    // non-empty whitelist allows older-version projections (an old cell
    // coexisting with a newer World during a mixed-version window).
    const std::int64_t compat_projection = contract_compat_projection();
    bool compat_ok = request.compat == compat_projection;
    if (!compat_ok) {
        for (const auto accepted_compat : config_.compatWhitelist) {
            if (request.compat == accepted_compat && accepted_compat != 0) {
                compat_ok = true;
                break;
            }
        }
    }
    if (!compat_ok) {
        reply(false, kCellRegisterRejectedIncompatible,
              "incompatible contract compat: declared="
                  + std::to_string(request.compat) + " expected="
                  + std::to_string(compat_projection));
        return;
    }
    if (it == cellRegistrations_.end()) {
        CellRegistration reg;
        reg.cell_id = request.cell_id;
        reg.start_epoch = request.start_epoch;
        reg.host = request.host;
        reg.port = request.port;
        reg.capabilities = request.capabilities;
        reg.compat = request.compat;
        reg.load = request.load;
        reg.drain_state = request.drain_state;
        reg.ready = request.ready;
        reg.registered_at_ms = now_ms;
        reg.peer = peer;
        cellRegistrations_.emplace(request.cell_id, std::move(reg));
        recordEpochWatermark(request.cell_id, request.start_epoch);
        worldLog().info("cell registered: id=" + std::to_string(request.cell_id)
                        + " epoch=" + std::to_string(request.start_epoch)
                        + " peer=" + peer);
        reply(true, kCellRegisterAccepted, "registered");
        // Assignment push (962 assignment face): the ruling follows the
        // just-recorded self-reported face -- ready/drain/load take effect on
        // the same tick; a first registration claims unassigned Spaces from the
        // pool by eligibility
        pushSpaceAssignments(peer, cellRegistrations_.at(request.cell_id));
        return;
    }
    const bool idempotent = request.start_epoch == it->second.start_epoch;
    // Same-epoch idempotent refresh / new-epoch replacement: the self-reported
    // face is refreshed wholesale (the peer changes too -- a reconnect is the
    // same-named or new-named link, and replies are routed by name)
    it->second.start_epoch = request.start_epoch;
    it->second.host = request.host;
    it->second.port = request.port;
    it->second.capabilities = request.capabilities;
    it->second.compat = request.compat;
    it->second.load = request.load;
    it->second.drain_state = request.drain_state;
    it->second.ready = request.ready;
    it->second.registered_at_ms = now_ms;
    it->second.peer = peer;
    it->second.suspect = false;  // link-down recheck returned (961 admission passed) -- clear suspect
    // The watermark advances on acceptance and persists only when the tombstone
    // moves forward (recordEpochWatermark is the single forward-check; do not
    // write the map directly here -- writing first would fool the forward check
    // and skip persistence)
    recordEpochWatermark(request.cell_id, request.start_epoch);
    worldLog().info(std::string("cell re-") + (idempotent ? "registered: " : "placed (new epoch): ")
                    + "id=" + std::to_string(request.cell_id)
                    + " epoch=" + std::to_string(request.start_epoch)
                    + " peer=" + peer);
    reply(true, idempotent ? kCellRegisterAcceptedIdempotent : kCellRegisterAccepted,
          idempotent ? "re-registered (same epoch, refreshed)"
                     : "replaced (new epoch)");
    // Assignment push (962 assignment face; both code 1 and code 2 admissions
    // push -- assignments survive a link-down redial)
    pushSpaceAssignments(peer, it->second);
}

void WorldApp::onPeerLinkDown(const std::string& peer) {
    // Link-down suspect marking (L101 link-down-suspect slice; on_down runs in
    // the pump context = the registry's single-writer thread): a registration
    // matched by peer is marked suspect -- per gap list §line71, mark after
    // disconnect first and do not immediately rebuild authority on another end
    // (release/reclaim still goes through the existing expiry-window ruling).
    // Unknown peers (gateway/admin links with no registration) are a no-op; the
    // old flag is not cleared before a same-named reconnect (clearing happens
    // only via 961 recheck acceptance, see onCellRegister).
    for (auto& entry : cellRegistrations_) {
        if (entry.second.peer == peer && !entry.second.suspect) {
            entry.second.suspect = true;
            worldLog().info("cell link down marked suspect: cell_id="
                            + std::to_string(entry.first) + " peer=" + peer);
        }
    }
    dropCellReplyAccountsForPeer(peer);
}

std::size_t WorldApp::suspect_cell_count() const {
    std::size_t count = 0;
    for (const auto& entry : cellRegistrations_) {
        if (entry.second.suspect) {
            ++count;
        }
    }
    return count;
}

std::string WorldApp::firstReadyCellPeer() const {
    // Target cell peer selection (slice 2 forwarding): the link peer of the
    // first registered cell that is ready, not self-reporting drain, and not
    // retiring. Returns an empty string when no target qualifies.
    for (const auto& entry : cellRegistrations_) {
        const auto& reg = entry.second;
        if (reg.ready && reg.drain_state == 0 && !reg.retire && !reg.suspect) {
            return reg.peer;
        }
    }
    return {};
}

std::string WorldApp::firstRegisteredCellPeer() const {
    // Management-command cell peer selection: the first registered, non-retiring,
    // non-suspect cell (a draining cell can still receive 952/956 management
    // commands -- begin/status is the drain-advancement face).
    for (const auto& entry : cellRegistrations_) {
        const auto& reg = entry.second;
        if (!reg.retire && !reg.suspect) {
            return reg.peer;
        }
    }
    return {};
}

std::string WorldApp::routeIntentPeer(std::uint64_t space_id,
                                      std::uint64_t cell_id) const {
    // Simulation-input routing (multi-cell batch): a 932 envelope routing hint
    // goes straight to authoritative ownership adjudication instead of a
    // per-message directory proxy. Ruling order:
    //   1. space_id hint -> authoritative assignment table (spaceAssignments_ is
    //      the sole ownership source of truth; gateway hint projections may be
    //      late/stale -- this table rules so a late projection cannot misroute);
    //   2. owning cell unserviceable (unregistered/not ready/self-reporting
    //      drain/retiring/suspect) -> recheck the cell_id hint with the same
    //      criteria -- when a space is not in the pool (single-cell deployment
    //      with empty assignSpaces), the hint is the only routable fact;
    //   3. first-ready fallback (slice 2 single-cell behavior preserved -- no
    //      hint lands here).
    // An empty string = no serviceable cell (the caller replies immediately that
    // simulation is unhosted, never silently dropping).
    const auto serviceable = [](const CellRegistration& reg) {
        return reg.ready && reg.drain_state == 0 && !reg.retire && !reg.suspect;
    };
    if (space_id != 0) {
        const auto* assignment = find_space_assignment(space_id);
        if (assignment != nullptr && assignment->cell_id != 0) {
            const auto* reg = find_cell_registration(assignment->cell_id);
            if (reg != nullptr && serviceable(*reg)) {
                return reg->peer;
            }
        }
    }
    if (cell_id != 0) {
        const auto* reg = find_cell_registration(cell_id);
        if (reg != nullptr && serviceable(*reg)) {
            return reg->peer;
        }
    }
    return firstReadyCellPeer();
}

bool WorldApp::beginCellRetire(std::uint64_t cell_id) {
    // Retire orchestration (L104 retire slice, registry single-writer context):
    // set World's one-sided retire intent -- a face distinct from the cell's
    // self-reported drain_state (that report is the cell's own activity state;
    // this is World's scheduling decision). From then on the cell stops
    // claiming new Spaces; its owned assignments return to the pool immediately
    // (owner reset to zero, version unchanged -- in-flight activity drains
    // naturally in the cell, without forced teardown). The revoke marker is
    // sent by releaseCellSpaces as a direct ready=0 (L134 two-cell reclaim
    // confirmation batch) -- the cell side passes the version gate on the ready
    // 1->0 transition (release does not advance the version); an emptied Space
    // is destroyed immediately and confirmed via a 969 reply (D14 #4), while an
    // occupied one stays in the local pending-revoke table and retries each tick
    // until empty (in-flight activity drains naturally).
    auto it = cellRegistrations_.find(cell_id);
    if (it == cellRegistrations_.end()) {
        return false;
    }
    it->second.retire = true;
    releaseCellSpaces(cell_id);
    pushSpaceAssignments(it->second.peer, it->second);
    worldLog().info("cell retire begun: id=" + std::to_string(cell_id)
                    + " epoch=" + std::to_string(it->second.start_epoch)
                    + " peer=" + it->second.peer);
    return true;
}

bool WorldApp::cancelCellRetire(std::uint64_t cell_id) {
    // Cancel retire (design draft: "draining can be cancelled while no exit
    // command has been issued yet and capacity is short again"): only the intent
    // is cleared, ownership stays as-is -- what others have re-claimed is not
    // taken back (no migration, no redistribution); what is still released
    // (owner=0) is re-claimed by this peer once eligibility is restored, or by
    // the lowest-load peer, via this push (version +1).
    auto it = cellRegistrations_.find(cell_id);
    if (it == cellRegistrations_.end()) {
        return false;
    }
    it->second.retire = false;
    pushSpaceAssignments(it->second.peer, it->second);
    worldLog().info("cell retire cancelled: id=" + std::to_string(cell_id)
                    + " epoch=" + std::to_string(it->second.start_epoch)
                    + " peer=" + it->second.peer);
    return true;
}

void WorldApp::onCellRetire(const std::string& peer, const CellRetireRequest& request) {
    // Retire management-command admission (963 cell_retire_request -> 966, M1
    // pump context = registry single-writer context): the same entry point as
    // onCellRegister -- request and reply are sent back on the sender's link
    // synchronously on the same thread. Request validity first (unknown op or
    // illegal cell_id -> rejected without touching the table), then the
    // registration lookup (an unregistered target = an explicit miss, letting
    // ops tell whether the command targeted the wrong cell).
    if (m1Link_ == nullptr) {
        return;
    }
    if (request.cell_id == 0) {
        m1Link_->sendCellRetireReply(peer, request.request_id, false,
                                     kCellRetireRejectedInvalid,
                                     config_.m1AuthorityEpoch, request.cell_id,
                                     "invalid cell_id");
        return;
    }
    if (request.op == kCellRetireOpBegin) {
        if (!beginCellRetire(request.cell_id)) {
            m1Link_->sendCellRetireReply(peer, request.request_id, false,
                                         kCellRetireRejectedUnknownCell,
                                         config_.m1AuthorityEpoch, request.cell_id,
                                         "cell not registered");
            return;
        }
        m1Link_->sendCellRetireReply(peer, request.request_id, true, kCellRetireBegun,
                                     config_.m1AuthorityEpoch, request.cell_id,
                                     "retire intent set; assignments released to pool");
        return;
    }
    if (request.op == kCellRetireOpCancel) {
        if (!cancelCellRetire(request.cell_id)) {
            m1Link_->sendCellRetireReply(peer, request.request_id, false,
                                         kCellRetireRejectedUnknownCell,
                                         config_.m1AuthorityEpoch, request.cell_id,
                                         "cell not registered");
            return;
        }
        m1Link_->sendCellRetireReply(peer, request.request_id, true,
                                     kCellRetireCancelled, config_.m1AuthorityEpoch,
                                     request.cell_id,
                                     "retire intent cleared; ownership unchanged");
        return;
    }
    m1Link_->sendCellRetireReply(peer, request.request_id, false,
                                 kCellRetireRejectedInvalid,
                                 config_.m1AuthorityEpoch, request.cell_id,
                                 "unknown op");
}

// Squad capacity view (D11 issuer=Base batch-2 bridge, member class): the
// target instance is attributed through its owning cell (instances are
// cell-local authorities — the World's assignment table never sees squad
// instance ids, so batch ④'s real-chain e2e exposed the assignment-table
// lookup as a permanent reject); known = the owning cell is registered,
// ready and not suspect; draining = the owning cell self-reports drain_state
// or World has the retire intent; the cell free-slot figure = the
// config-side squadSlotsPerCell (the real self-reported capacity arrives
// with the S03 landing batch, which also tightens the attribution gate).
// Call context = the management pump (registry/assignment pool single writer);
// table lookups are direct and lock-free.
bool WorldApp::SquadCapacityBridgeView::instance_known(std::uint64_t cell_id,
                                                       std::uint64_t /*instance_id*/) const {
    if (owner == nullptr) {
        return false;  // not assembled = not admitted (defensive; owner is always present on normal paths)
    }
    const auto* reg = owner->find_cell_registration(cell_id);
    return reg != nullptr && reg->ready && !reg->suspect;
}

bool WorldApp::SquadCapacityBridgeView::instance_draining(std::uint64_t cell_id,
                                                          std::uint64_t /*instance_id*/) const {
    if (owner == nullptr) {
        return true;  // not assembled = not admitted (defensive; owner is always present on normal paths)
    }
    const auto* reg = owner->find_cell_registration(cell_id);
    return reg == nullptr || reg->drain_state != 0 || reg->retire;
}

std::int32_t WorldApp::SquadCapacityBridgeView::free_slots(std::uint64_t cell_id) const {
    (void)cell_id;  // bridge contract: all cells share one config value; per-cell differentiation arrives with S03 self-reporting
    return owner != nullptr ? owner->config_.squadSlotsPerCell : 0;
}

void WorldApp::onSquadCapacityRequest(const std::string& peer,
                                      const SquadCapacityRequest& request) {
    // Capacity-reservation admission (974 -> 975, D11 issuer=Base batch 2; M1
    // pump context = ledger single writer): after the ledger ruling (explicit
    // codes for unknown instance / draining / no capacity), reply 975 by name --
    // granted carries a reservation id + expiry window; whole-batch reclaim of
    // unconsumed expired grants happens in the management pump sweep.
    if (m1Link_ == nullptr) {
        return;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const auto reply = squadLedger_.request(request, now_ms);
    m1Link_->sendSquadCapacityGrant(peer, reply.request_id, reply.granted,
                                    reply.reservation_id, reply.expires_at,
                                    reply.code);
}

void WorldApp::onSpaceCreate(const std::string& peer, const SpaceCreateRequest& request) {
    // Dynamic-create allocation admission (970 -> 971, L134 dynamic-create path
    // batch; M1 pump context = registry/assignment-pool single-writer context):
    // same entry point as onCellRetire -- request validity first (illegal
    // cell_id -> reject with code 1), then target eligibility (unregistered /
    // not ready / draining / retiring / suspect -> code 1), then journal
    // evidence (missing-journal freeze -> code 2). A qualified request mints a
    // space_id (monotonic counter, skipping the static pool plus minted ids),
    // then pushes 962 and replies 971 after both write-ahead D row (mint marker)
    // and A row (ownership) persist (the reply carries the minted space_id, which
    // the caller uses to initiate the later 963 retire release).
    if (m1Link_ == nullptr) {
        return;
    }
    if (request.cell_id == 0) {
        m1Link_->sendSpaceCreateReply(peer, request.request_id, 0, request.cell_id,
                                      kSpaceCreateRejectedCellUnfit);
        return;
    }
    const auto it = cellRegistrations_.find(request.cell_id);
    // Eligibility face (contract 971 code 1): registered + ready + not draining
    // + no retire intent + not suspect (an unresolved link declares no new
    // ownership). Dynamic spaces have no static-pool needs declaration (needs=0
    // always covers -- capability_fit(any, 0) is always true, so no explicit
    // ruling is needed).
    const bool eligible = it != cellRegistrations_.end() && it->second.ready &&
                          it->second.drain_state == 0 && !it->second.retire &&
                          !it->second.suspect;
    if (!eligible) {
        m1Link_->sendSpaceCreateReply(peer, request.request_id, 0, request.cell_id,
                                      kSpaceCreateRejectedCellUnfit);
        return;
    }
    // Missing-journal evidence freeze (§2): no new allocations while the whole
    // pool is frozen -- a lost journal may contain already-minted ids (re-minting
    // after restart would collide with in-service dynamic spaces), so minting is
    // always rejected (code 2, journal face). Journal off (pure in-memory
    // semantics) is not subject to this gate.
    if (journalMissingAtBoot_ || missingJournal_) {
        m1Link_->sendSpaceCreateReply(peer, request.request_id, 0, request.cell_id,
                                      kSpaceCreateRejectedJournal);
        return;
    }
    if (nextDynamicSpaceId_ == 0 ||
        nextDynamicSpaceId_ == std::numeric_limits<std::uint64_t>::max()) {
        m1Link_->sendSpaceCreateReply(peer, request.request_id, 0, request.cell_id,
                                      kSpaceCreateRejectedJournal);
        return;
    }
    const std::uint64_t space_id = nextDynamicSpaceId_++;
    // Write-ahead (batch A journal v2 semantics, same as static claiming): 962
    // is pushed only after the D row (mint marker) + A row (ownership version 1)
    // append+flush succeeds -- the durable decision precedes any outward
    // declaration. On failure, roll back the mint counter and reject (a D row
    // already on disk = minted but unassigned; rolling the counter back lets a
    // same-process retry reuse the id; after restart the counter is already past
    // that id, leaving a small gap that is harmless). Journal off = always
    // succeeds.
    const bool journal_ok =
        config_.worldJournalPath.empty() ||
        (appendJournalRow("D " + std::to_string(space_id), true) &&
         appendJournalRow("A " + std::to_string(space_id) + "|"
                              + std::to_string(request.cell_id) + "|1",
                          true));
    if (!journal_ok) {
        --nextDynamicSpaceId_;
        worldLog().warning(
            "world journal append failed: " + config_.worldJournalPath
            + " (space create withheld: space=" + std::to_string(space_id)
            + " cell=" + std::to_string(request.cell_id) + ")");
        m1Link_->sendSpaceCreateReply(peer, request.request_id, 0, request.cell_id,
                                      kSpaceCreateRejectedJournal);
        return;
    }
    mintedDynamicSpaces_.insert(space_id);
    SpaceAssignment a;
    a.space_id = space_id;
    a.cell_id = request.cell_id;
    a.version = 1;
    spaceAssignments_.emplace(space_id, a);
    worldLog().info("dynamic space created: space=" + std::to_string(space_id)
                    + " cell=" + std::to_string(request.cell_id) + " version=1");
    // Position-projection publish (L115 timing as in static claiming: journal
    // rows -> 962 -> 968): ready=1; carried with the projection after the
    // topology version advances.
    ++topology_version_;
    publishProjection(space_id, request.cell_id, 1, topology_version_,
                      it->second.host,
                      static_cast<std::uint32_t>(it->second.port < 0 ? 0 : it->second.port),
                      true);
    // 962 pushed to the target cell (the cell's existing 962 listener builds a
    // scene -- space-agnostic; the default descriptor map_id=1 is the backstop
    // from space_descriptor_for).
    if (m1Link_) {
        m1Link_->sendCellSpaceAssign(it->second.peer, 1, config_.m1AuthorityEpoch,
                                     space_id, request.cell_id, true);
    }
    m1Link_->sendSpaceCreateReply(peer, request.request_id, space_id, request.cell_id,
                                  kSpaceCreateOk);
}

std::size_t WorldApp::retired_cell_count() const {
    std::size_t count = 0;
    for (const auto& entry : cellRegistrations_) {
        if (entry.second.retire) {
            ++count;
        }
    }
    return count;
}

const WorldApp::CellRegistration* WorldApp::find_cell_registration(
    std::uint64_t cell_id) const {
    // Pump-context read-only observation face (registry single writer = the M1
    // pump-context admission point)
    const auto it = cellRegistrations_.find(cell_id);
    return it != cellRegistrations_.end() ? &it->second : nullptr;
}

void WorldApp::driveCellRegistry() {
    // Execution-position projection seed (L115, once on the first tick): pour
    // committed ownership loaded from the journal into the publish mirror --
    // on a kUp link transition, a full mirror replay re-delivers to the
    // directory (directory rebuild over the World restart window, D05 §1.2).
    // Publish face absent (not injected / face off) = pending cleared without
    // retry, zero noise.
    if (projectionSeedPending_) {
        projectionSeedPending_ = false;
        if (projection_ != nullptr) {
            for (const auto& entry : spaceAssignments_) {
                if (entry.second.cell_id != 0) {
                    // Endpoint-discovery face (L122): the owning cell's M1 listen
                    // endpoint is carried with the projection; if the owner has
                    // not (re)registered yet (restart window) = empty/0
                    // undeclared -- the directory passes that through without
                    // inventing values, and the gateway falls back to World relay.
                    const auto* owning = find_cell_registration(entry.second.cell_id);
                    const std::string endpoint_host =
                        owning != nullptr ? owning->host : std::string{};
                    const std::uint32_t endpoint_port =
                        owning != nullptr
                            ? static_cast<std::uint32_t>(
                                  owning->port < 0 ? 0 : owning->port)
                            : 0;
                    publishProjection(entry.first, entry.second.cell_id,
                                      entry.second.version, topology_version_,
                                      endpoint_host, endpoint_port, true);
                }
            }
        }
    }
    // Registry expiry sweep (960 heartbeat batch; post-tick context = the
    // registry single-writer thread): last-heard (registered_at_ms, refreshed on
    // every admission) older than cellExpiryMs means the heartbeat lapsed and
    // the whole entry is removed. After removal that cell re-registers through
    // the admission face's first-registration path (registration forgotten --
    // epoch tombstones come with the stale-executor isolation batch); the cell
    // side's heartbeat = periodic 960 resends.
    if (config_.cellExpiryMs == 0) {
        return;
    }
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (!cellRegistrations_.empty()) {
        for (auto it = cellRegistrations_.begin(); it != cellRegistrations_.end();) {
            if (now_ms - it->second.registered_at_ms > config_.cellExpiryMs) {
                worldLog().info("cell expired: id=" + std::to_string(it->first)
                                + " epoch=" + std::to_string(it->second.start_epoch)
                                + " peer=" + it->second.peer);
                releaseCellSpaces(it->first);  // owned Spaces released back to the pool (L108 reclaim slice)
                it = cellRegistrations_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Journal-known ownership expiry window (batch A load-time terminal-state
    // rebuild): ownership rebuilt by the loading face whose owner has not shown
    // up through the registration face -- keep ownership within the window (do
    // not immediately rebuild on another end; the design draft's §4 "expiry
    // window does not arrive" row), and release back to the pool (R row) once
    // past the window without rejoining. The real owner having registered =
    // remove it (from then on the registration face's heartbeat/expiry semantics
    // apply -- no dual tracking).
    for (auto it = pendingJournalOwners_.begin(); it != pendingJournalOwners_.end();) {
        if (cellRegistrations_.count(it->first) > 0) {
            it = pendingJournalOwners_.erase(it);
            continue;
        }
        if (now_ms - it->second > config_.cellExpiryMs) {
            worldLog().info("journal owner expired: cell=" + std::to_string(it->first));
            releaseCellSpaces(it->first);
            it = pendingJournalOwners_.erase(it);
        } else {
            ++it;
        }
    }
    // In-flight associated-account expiry sweep (same window): a cell reply that
    // does not arrive within the window has its account removed with an explicit
    // timeout -- the same ruling window as registry removal, with no second set
    // of expiry terms.
    sweepExpiredCellReplyAccounts(now_ms);
}

} // namespace world_app
