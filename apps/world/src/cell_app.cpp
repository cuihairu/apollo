#include "world_app/cell_app.hpp"
#include "player_store/business_wire.hpp"
#include "squad_instance/settlement_id.hpp"
#include "player_store/settlement_base_router.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/linktrace/span_emitter.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/game/world/instance.hpp"
#include "apollo/game/world/scene.hpp"
#include "apollo/game/world/scene_transfer.hpp"
#include "apollo/script/script_runtime.hpp"
#include "apollo_contract.h"
#include <algorithm>
#include <fstream>
#include <optional>
#include <stdexcept>

#include "cell_app_detail.hpp"

namespace world_app {

namespace protocol = apollo::protocol;

// Shared log outlet for the CellApp split implementation units (LAY-001; declared in cell_app_detail.hpp)
apollo::core::log::Logger& cell_detail::world_log() {
    return *apollo::core::log::global_log_manager().createLogger("world_app");
}

namespace {

// Log outlet alias carried over by this TU (LAY-001 split surface; single definition in cell_app.cpp)
apollo::core::log::Logger& worldLog() {
    return cell_detail::world_log();
}

// Read an entire Lua source file (binary mode — Windows CRLF on-disk discipline);
// returns std::nullopt when the file is missing. Called only from the startup
// load sequence (kernel thread, first tick, §2 one state / one logic thread).
std::optional<std::string> read_script_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// World tick service adapter (P0-3): a world tick = six phases per scene
// (simulate/recalc/aoidecay/collect/budget+flush/persist-batch)
class CellWorldService final : public apollo::runtime::IWorldService {
public:
    CellWorldService(
        apollo::game::world::World& world,
        WorldAppConfig config)
        : world_(world)
        , config_(std::move(config)) {
    }

    std::string_view service_name() const override {
        return "CellWorldService";
    }

    bool initialize() override {
        tick_count_ = 0;
        return true;
    }

    void tick(const apollo::runtime::WorldTickContext& context) override {
        tick_count_ = context.tick_index;
        world_.tick(static_cast<double>(context.delta_seconds));
    }

    void shutdown() override {
        tick_count_ = 0;
    }

private:
    apollo::game::world::World& world_;
    WorldAppConfig config_;
    std::uint64_t tick_count_ = 0;
};

} // namespace

//==============================================================================
// CellApp implementation (cell execution kernel)
//==============================================================================

CellApp::CellApp(const WorldAppConfig& config)
    : config_(config)
    , world_(std::make_unique<apollo::game::world::World>())
    , worldSessionManager_(std::make_shared<apollo::game::world::WorldSessionManager>())
    , worldHost_(std::make_shared<apollo::runtime::WorldHost>(
          static_cast<std::uint32_t>(1000 / std::max(config.tickRateMs, 1)))) {
    worldId_ = config.worldId;
    worldHost_->add_world_service(
        std::make_shared<CellWorldService>(*world_, config_));
    // Squad-instance acceptance surface (P2): register this World's capacity;
    // the online predicate is decided from this process's session surface
    // (the authoritative online directory lives on the Login side; cross-process
    // validation is wired up by a later item).
    squadInstanceService_ = std::make_unique<squad_instance::SquadInstanceService>(
        squadParties_, world_.get(), config_.worldId);
    // Profile-ownership switch (L19): the profile host = base, the kernel holds
    // no PlayerStore — the settlement posting resolver is left empty (the
    // designed degraded state while SettlementLedger stays on the books), and
    // posting resumes once the base business acceptance interface is wired by a
    // later item.
    squadInstanceService_->register_world(config_.worldId, config_.maxInstances);
    squadInstanceService_->set_member_online(
        [sessions = worldSessionManager_](std::uint64_t player_id) {
            return sessions &&
                   sessions->find_by_player(
                       apollo::game::core::PlayerId{player_id}) != nullptr;
        });
    // D11 entry-admission credentials (trusted binding for cell admission): when
    // accepting an instance, issue an expiring, single-use credential per member
    // from the acceptance snapshot; enter admission validates before entering
    // (four negative cases are refused). In this batch the issuer is the
    // acceptance surface itself (the cell host); issuing from Base after World
    // reserves capacity switches over with a later link batch. Five-minute
    // validity (covers the normal acceptance → everyone assembled → startup window).
    squadInstanceService_->enable_admission_credentials(
        "cell:" + std::to_string(config_.worldId), /*ttl_ms=*/300000);
    if (config_.squadCredentialsViaBase) {
        // Issuer=Base acceptance reroute (04 §4.3 batch ④): the face stays
        // enabled (enter admission five gates unchanged) but launch stops
        // self-issuing — the wire credentials pushed down as 976 enter through
        // ingest_admission_credential and carry Base's issuer/expiry verbatim.
        squadInstanceService_->set_wire_issued_credentials(true);
    }
    // L132 settlement ID simulated epoch domain: the settlement idempotency key
    // folds in the process incarnation (same origin as the 960 registration
    // epoch) and cell identity — the instance number is a bare in-process
    // counter (resets to 1 on restart), so using it directly would collide across
    // epochs on restart or with multiple co-resident cells, and Base's
    // dedup loop would misjudge it as a duplicate and silently drop rewards.
    squadInstanceService_->set_settlement_id_salt(squad_instance::settlement_id_salt(
        config_.worldId, static_cast<std::uint64_t>(config_.cellId),
        config_.startEpochMs));
}

CellApp::~CellApp() {
    stop();
}

void CellApp::start() {
    if (running_) return;

    ensureDefaultScene();

    // L100 multi-Space declaration surface: extra Spaces declared in config are
    // registered one by one during the startup window (same idempotent semantics
    // as add_space; instance-less — only scene + routing are created, instances
    // are built by the gameplay instance flow itself). Missing id, collision
    // with the default Space, or an invalid descriptor = startup failure made
    // visible (no implicit fallback).
    for (const auto& decl : config_.spaces) {
        if (decl.space_id == 0) {
            throw std::runtime_error("declared space id 0 invalid");
        }
        if (decl.space_id == defaultSpaceId_) {
            throw std::runtime_error("declared space id "
                                     + std::to_string(decl.space_id)
                                     + " collides with default space");
        }
        const auto descriptor = space_descriptor_for(config_, decl.space_id, decl.name);
        if (add_space(decl.space_id, descriptor) == 0) {
            throw std::runtime_error("failed to create declared space "
                                     + std::to_string(decl.space_id)
                                     + " (invalid descriptor)");
        }
        worldLog().info("declared space: id=" + std::to_string(decl.space_id) + " name="
                        + descriptor.map_name);
    }

    if (!worldHost_->start()) {
        throw std::runtime_error("failed to start WorldHost");
    }

    // Base business acceptance surface (P1 settlement migration): settlement
    // posting = returning the business request over the base store M1 surface
    // (958/959 — after the profile-ownership switch, anchor write authority is
    // on Base). Dial assembly failure degrades (warning + the on-the-books
    // surface as before) without blocking startup. The sink calls synchronously
    // from the kernel thread's settlement phase (the no-self-call rule for
    // self-pumping threads does not apply — the StoreDial pump is a separate thread).
    if (config_.baseBusinessPort != 0) {
        baseBusinessDial_ = std::make_unique<player_store::StoreDial>(
            config_.m1RouteJson, "world", "base", config_.baseBusinessHost,
            config_.baseBusinessPort);
        if (baseBusinessDial_->ready()) {
            // D12 per-Base settlement routing: only when the directory
            // resolution surface (917/918) is configured is each player's owning
            // Base endpoint resolved (the actual login dial endpoint is formed
            // with the landing); unconfigured = single-Base backstop
            // (baseBusinessDial_ is borrowed as the backstop dial — zero
            // regression on current semantics).
            player_store::SettlementBaseRouter::Config router_config;
            router_config.route_json = config_.m1RouteJson;
            router_config.default_host = config_.baseBusinessHost;
            router_config.default_port = config_.baseBusinessPort;
            router_config.default_dial = baseBusinessDial_.get();
            router_config.directory_host = config_.settlementDirectoryHost;
            router_config.directory_port = config_.settlementDirectoryPort;
            baseBusinessRouter_ =
                std::make_unique<player_store::SettlementBaseRouter>(
                    std::move(router_config));
            squadInstanceService_->set_business_sink(
                [this](std::uint64_t player_id, std::int64_t score,
                       std::uint64_t settlement_id) {
                    player_store::business::ScoreCreditRequest req;
                    req.request_id = businessSeq_++;
                    req.player_id = player_id;
                    req.score = score;
                    req.source_zone_id = config_.worldId;
                    // Stable gameplay/settlement ID (L132): retries and replays
                    // after a lost receipt keep it unchanged — the Base side is
                    // idempotent on the same ID (a duplicate receipt is not
                    // double-posted)
                    req.settlement_id = settlement_id;
                    const bool accepted =
                        baseBusinessRouter_->send(player_id, req);
                    return accepted
                               ? squad_instance::SettlementLedger::ApplyError::Ok
                               : squad_instance::SettlementLedger::ApplyError::
                                     AvatarUnavailable;  // transport unreachable / malformed reply / migrating offline: stays on the books
                });
            worldLog().info(
                "base business dialing " + config_.baseBusinessHost + ":"
                + std::to_string(config_.baseBusinessPort)
                + (config_.settlementDirectoryPort != 0
                       ? " (per-player base via directory "
                             + config_.settlementDirectoryHost + ":"
                             + std::to_string(config_.settlementDirectoryPort) + ")"
                       : " (single-base fallback)"));
        } else {
            baseBusinessDial_.reset();
            worldLog().warning(
                "base business dial degraded: route table unavailable ("
                + config_.m1RouteJson + "), settlement stays deferred");
        }
    }

    // Settlement credential persistence (L67 dedup-credential surface wired for
    // production): durably commit (party, player, score) credentials in the
    // runtime directory — on restart within the settle/release crash window
    // they are loaded back so a replay is not double-posted; unconfigured =
    // degraded state (credentials live only in process memory).
    if (!config_.settlementCredentialDir.empty()) {
        squadInstanceService_->set_credential_dir(
            config_.settlementCredentialDir);
        const auto restored =
            squadInstanceService_->ingest_restored_credentials();
        worldLog().info("settlement credentials dir "
                        + config_.settlementCredentialDir + " (restored parties="
                        + std::to_string(restored) + ")");
    }

    // Settlement recovery records (D13 the single settlement and recovery
    // record): durable intent records keyed by the stable settlement ID —
    // pending as soon as opened, per-player confirmations written as postings
    // land, deleted only when all required confirmations are in; a failed
    // cancellation sets cancelled (no success reward, any portion already
    // issued stays with the record). Unconfigured = degraded state (records
    // live only in process memory).
    if (!config_.settlementRecordDir.empty()) {
        squadInstanceService_->set_settlement_record_dir(
            config_.settlementRecordDir);
        const auto pending =
            squadInstanceService_->ingest_restored_settlement_records();
        worldLog().info("settlement records dir "
                        + config_.settlementRecordDir + " (pending records="
                        + std::to_string(pending) + ")");
    }

    // Open the gate ahead of host transport listening (WorldApp::start attaches
    // the M1 endpoint afterwards): only after the acceptance surface is ready
    // can the gateway see the entry point
    accepting_ = true;
    running_ = true;

    // Start the kernel loop thread
    gameThread_ = std::thread(&CellApp::gameLoop, this);

    worldLog().info("Space: " + config_.spaceName + " ("
                + std::to_string(config_.spaceWidth) + "x"
                + std::to_string(config_.spaceHeight) + ")");
}

void CellApp::set_frozen(bool frozen) {
    // Freeze surface (L101 link-loss policy slice; §4: freeze at the tick
    // boundary when the grace period expires + close new acceptance at the IO
    // layer; unfreeze only on the 961 recheck, with the host listener calling
    // this surface). Calling context = pre-tick pump context (kernel thread) or
    // a test thread — frozen_/accepting_ are both atomic.
    const bool was = frozen_.exchange(frozen, std::memory_order_acq_rel);
    if (was == frozen) {
        return;
    }
    if (frozen) {
        accepting_ = false;  // IO layer closes new input acceptance (new intents get 2001)
        worldLog().warning("kernel frozen: simulation paused (control link lost)");
    } else {
        accepting_ = running_.load(std::memory_order_acquire);  // gate recovers with unfreeze
        worldLog().info("kernel resumed: re-admitted by world");
    }
}

void CellApp::stop() {
    // Shutdown G-3 mirror order (ADR-016): stop acceptance → queue tail sweep
    // (before kernel loop exits) → join → close out the dial surface → worldHost
    // stop. Deferred replies go through the egress seam — the host transport
    // surface is stopped by WorldApp::stop after this call returns (the tail
    // sweep's receipts still need a send surface). Shutdown semantics override
    // freezing: the tail sweep drains the queue as usual (a freeze only pauses
    // simulation progress, it is not a shutdown request).
    accepting_ = false;
    running_ = false;

    if (gameThread_.joinable()) {
        gameThread_.join();
    }

    // The base business dial surface closes out with the kernel thread (the
    // settlement surface's only caller has joined; close the router first —
    // the borrowed dial still holds a raw pointer to baseBusinessDial_).
    if (baseBusinessRouter_) {
        baseBusinessRouter_.reset();
    }
    if (baseBusinessDial_) {
        baseBusinessDial_->shutdown();
        baseBusinessDial_.reset();
    }

    // Clear the pending-revocation retry table as the kernel thread closes out
    // (the consumer has joined, so no competition; unfinished revocations are
    // backstopped by the World-side authoritative view — convergence via
    // re-registration)
    {
        std::lock_guard<std::mutex> lock(pendingRevokesMutex_);
        pendingRevokes_.store(0, std::memory_order_release);
        pendingRevokesSet_.clear();
    }

    if (worldHost_) {
        worldHost_->stop();
    }
}

bool CellApp::submitIntent(IntentEnvelope intent) {
    // Acceptance-point decision (ADR-017 decision 1, shared by the M1 surface
    // and tests): only enqueue the intent envelope, no world reads or writes;
    // receipt discipline is described at onIntent.
    if (!accepting_.load(std::memory_order_acquire)) {
        return false;
    }
    auto result = acceptanceQueue_.push(std::move(intent));
    if (!result.accepted) {
        return false;  // ADR-016: cap-full rejection keeps the old entries, M1 surface replies 2101
    }
    if (result.high_watermark) {
        // ADR-016 two-level watermark: warn once when crossing the alert line,
        // report again only after dropping back through the hysteresis
        worldLog().warning("acceptance queue high watermark: pending="
                       + std::to_string(acceptanceQueue_.size()) + "/"
                       + std::to_string(acceptanceQueue_.cap()));
    }
    return true;
}

void CellApp::onIntent(IntentEnvelope intent) {
    // M1 acceptance point (pump thread = kernel thread): submitIntent decision
    // plus immediate receipt on rejection. Deferred reply (ADR-017): a
    // successful acceptance sends no packet; the receipt is carried back by
    // request_id after executeIntent consumes it; the immediate-receipt surface
    // is left with only the two rejection kinds that are never enqueued.
    const auto request_id = intent.request_id;
    if (submitIntent(std::move(intent))) {
        return;
    }
    if (accepting_.load(std::memory_order_acquire)) {
        // ADR-016: cap-full rejection neither drops old entries nor stays
        // silent — the M1 surface replies with contract error code 2101
        sendAck(request_id, kIntentAckBackpressure,
                "server overloaded: acceptance queue full");
    } else {
        // Maintenance gate: before start / after stop always reply 2001 (in a
        // narrow-window race the receipt takes the state at reply time, between
        // the acceptance decision and the gate state — same observation surface
        // shape as a rejection)
        sendAck(request_id, kIntentAckInternal,
                "server maintenance: not accepting requests");
    }
}

void CellApp::sendAck(std::uint64_t request_id, std::int32_t code, const std::string& message) {
    if (request_id == 0) {
        return;  // legacy path (ack-on-accept) has no reply correlation key
    }
    if (egress_) {
        egress_->sendIntentAck(request_id, code, message);
    }
}

void CellApp::deliverToClient(std::uint64_t session_id, const std::vector<uint8_t>& frame) {
    if (!egress_ || frame.empty()) return;  // link not assembled = best-effort delivery
    egress_->sendClientDeliver(session_id, 0, frame);
}

void CellApp::executeIntent(const IntentEnvelope& intent) {
    // Execution surface (ADR-015(a)): kernel thread tick boundary — reuse the
    // existing handlers' full semantics (decode + validate + world mutation +
    // broadcast); mutation handlers return an empty ack, discarded here
    switch (intent.type) {
        case protocol::MessageType::CELL_CREATE_ENTITY:
            (void)handleCellCreateEntity(intent.frame);
            break;
        case protocol::MessageType::CELL_DESTROY_ENTITY:
            (void)handleCellDestroyEntity(intent.frame);
            break;
        case protocol::MessageType::CELL_ENTITY_MOVE:
            (void)handleCellEntityMove(intent.frame);
            break;
        case protocol::MessageType::CELL_CROSS_BORDER:
            (void)handleCellCrossBorder(intent.frame);
            break;
        case protocol::MessageType::COMBAT_SKILL_CAST:
            (void)handleCombatSkillCast(intent.frame);
            break;
        // Party and squad-instance family (P2 real link): full acceptance-surface
        // semantics + result/state downstream
        case protocol::MessageType::PARTY_CREATE_REQUEST:
            (void)handlePartyCreate(intent.frame);
            break;
        case protocol::MessageType::PARTY_JOIN_REQUEST:
            (void)handlePartyJoin(intent.frame);
            break;
        case protocol::MessageType::PARTY_LEAVE_REQUEST:
            (void)handlePartyLeave(intent.frame);
            break;
        case protocol::MessageType::SQUAD_LAUNCH:
            (void)handleSquadLaunch(intent.frame);
            break;
        case protocol::MessageType::SQUAD_ENTER:
            (void)handleSquadEnter(intent.frame);
            break;
        case protocol::MessageType::SQUAD_START:
            (void)handleSquadStart(intent.frame);
            break;
        case protocol::MessageType::SQUAD_KILL:
            (void)handleSquadKill(intent.frame);
            break;
        default:
            break;
    }

    // Client messages → Lua consumers (L51 wiring): C++ handlers run first
    // (authoritative state), then contract-routed dispatch carries the
    // parameters — scene scripts hang gameplay consumers / push sources here.
    dispatch_script_intent(intent);

    // trace subset (P3-3 semantic-layer batch): sampled intents emit a span
    // (acceptance → execution end to end; parent = sending gateway's span id,
    // carried upstream in the 932 envelope). Unsampled /bare paths skip with
    // zero overhead — emit_span gates itself, this site only prepares data.
    if (intent.trace.has_trace() && intent.trace.sampled) {
        trace::SpanRecord span;
        span.name = "world_intent_execute";
        span.ctx = intent.trace;
        span.span_id = trace::generate_span_id();
        span.start_ms = intent.received_ms;
        span.end_ms = trace::now_ms();
        trace::emit_span(span);
    }

    // ADR-017 deferred reply (M1 upgrade landed): acknowledge by request_id
    // after the intent is consumed (code 0 = consumed; business-rejection
    // semantics stay in the handler surface, not pushed down into receipt
    // codes); the legacy path (request_id = 0) is silent here, with the
    // ack-on-accept status unchanged.
    sendAck(intent.request_id, kIntentAckOk, "");
}

void CellApp::drainAcceptanceQueue() {
    while (auto intent = acceptanceQueue_.try_pop()) {
        // L69/L42 compatibility floor: a malformed intent (truncated frame
        // header/body) drops only that entry (already dequeued, so the queue is
        // not blocked and gameLoop is not blown up); no deferred reply = the
        // requester converges via its timeout contract (the receipt-discipline
        // margin of the P2 split surfaces).
        try {
            executeIntent(*intent);
        } catch (const std::exception& error) {
            worldLog().warning("malformed intent dropped: type=" +
                           std::to_string(static_cast<int>(intent->type)) +
                           " reason=" + error.what());
        }
    }
}

void CellApp::gameLoop() {
    // Script host lifecycle (scripting-lua §2 one state / one logic thread):
    // the runtime is created, used, and destroyed entirely on this thread. A
    // boot source load failure does not stop service (the fault goes through
    // the runtime event surface, and the cell keeps serving).
    script_ = std::make_unique<apollo::script::ScriptRuntime>();
    if (faultSink_) {
        script_->set_fault_sink(faultSink_);
    }
    // The world module lands before handlers/contract/boot (§4.1 the sole
    // injection channel at startup) — the handler surface and boot source can
    // then use world.* to attach push sources.
    register_world_module();
    // Startup load order (scripting-lua §3.4): handler surface → contract →
    // boot source. The contract load gate calls resolve_handler for each route
    // — if a handler is not in place first, loading is refused; the boot source
    // can read the contract global. Any failure only emits a warning and the
    // cell keeps serving (same discipline as the boot source; faults go through
    // the runtime event surface).
    if (!config_.scriptHandersFile.empty()) {
        const std::optional<std::string> handlers = read_script_file(config_.scriptHandersFile);
        if (!handlers) {
            worldLog().warning("script handlers file missing: " + config_.scriptHandersFile);
        } else if (!script_->call_string("cell_handlers", *handlers)) {
            worldLog().warning("script handlers load failed: " + config_.scriptHandersFile);
        }
    }
    if (!config_.scriptContractFile.empty()) {
        const std::optional<std::string> contract = read_script_file(config_.scriptContractFile);
        if (!contract) {
            worldLog().warning("script contract file missing: " + config_.scriptContractFile);
        } else if (!script_->load_contract(*contract)) {
            worldLog().warning("script contract load failed: " + config_.scriptContractFile);
        }
    }
    if (!config_.scriptBootFile.empty()) {
        const std::optional<std::string> boot = read_script_file(config_.scriptBootFile);
        if (!boot) {
            worldLog().warning("script boot file missing: " + config_.scriptBootFile);
        } else if (!script_->call_string("cell_boot", *boot)) {
            worldLog().warning("script boot failed: " + config_.scriptBootFile);
        }
    }

    while (running_) {
        auto startTime = std::chrono::steady_clock::now();

        // Beat-head hook (one beat of the host transport pump): link pump and
        // acceptance-queue enqueue share one thread (single-writer discipline,
        // ADR-015(a)); receipt sending comes online within later beats' pumps
        if (preTick_) {
            preTick_(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    startTime.time_since_epoch()).count()));
        }

        // Frozen beat (L101 link-loss policy): stop simulation progress (intent
        // consumption / script re-attach / worldHost tick / gameplay beat —
        // accepted intents stay queued in order); the pump and hooks keep
        // running because the link must stay alive to hear World's unfreeze
        // recheck
        const auto delta_seconds = static_cast<double>(tickInterval().count()) / 1000.0;
        if (!frozen_.load(std::memory_order_acquire)) {
            // ADR-015(a): intent consumption happens at the tick boundary
            // (world mutations occur only on this thread)
            drainAcceptanceQueue();

            // Script host wiring: idempotently attach scenes that are not yet
            // hooked up (a new scene takes effect on the next beat)
            attach_script_to_scenes();

            worldHost_->tick();

            // Occupancy-revocation retries (L108 occupancy linkage slice): a
            // revocation that succeeds after cross-border freeing this beat can
            // go through on the next beat, with no World re-push
            drainPendingRevokes();

            // Squad-instance gameplay beat (P2 real link): advance Running
            // instance ticks (including battle input sequences with accepted
            // kills) + wrap up instances in settlement; state frames are sent
            // with subsequent actions / wrap-up
            driveSquadGameplay(delta_seconds);

            // Periodic settlement-recovery redrive (D13 #1 retry cadence):
            // pending records left on the books because Base was unreachable at
            // startup scan are caught up at the config.settlementRedriveMs
            // cadence, without depending on a restart; beats where the Base link
            // is not up skip and do not advance the cadence (no tick drag).
            driveSettlementRedrive();
        }

        // Post-gameplay hook (admin progress: draining / eval accounting /
        // module orchestration — driven by the host inside the kernel thread,
        // so the single-writer discipline holds)
        if (postTick_) {
            postTick_(delta_seconds);
        }

        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startTime
        ).count();

        // Instrumentation primitive wiring (metrics admin channel batch): the
        // per-beat snapshot is consumed at the source
        record_metrics(elapsed);

        const auto interval = tickInterval();
        const auto sleepMs = static_cast<int>(interval.count() - elapsed);
        if (sleepMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
    }

    // Shutdown G-3 tail sweep: clear all residual intents at once after the
    // gate closes (no new acceptance from this point on)
    drainAcceptanceQueue();

    // The script host dies with the kernel thread's exit (scripting-lua §2):
    // detach every scene first, then destroy the runtime, so no dangling scene-side
    // references remain.
    for (auto* scene : world_->scenes()) {
        scene->detach_script();
    }
    script_.reset();
}

apollo::game::world::Scene* CellApp::find_scene(std::uint64_t scene_id) {
    return world_ ? world_->find_scene(scene_id) : nullptr;
}

std::chrono::milliseconds CellApp::tickInterval() const {
    return std::chrono::milliseconds(std::max(config_.tickRateMs, 1));
}

void CellApp::record_metrics(std::int64_t elapsed_ms) {
    auto& registry = apollo::core::metrics::MetricRegistry::instance();
    // The last-beat instantaneous value goes to a gauge (the _last suffix keeps
    // it apart from the same-named histogram family — two TYPE lines in one
    // family are a scrape error at the export surface)
    registry.gauge("world_tick_frame_ms_last").store(elapsed_ms);
    // Frame-time distribution (P3-3 leftover batch): the ms buckets span
    // sub-millisecond jitter to second-scale stalls, with 20ms = the ADR-016
    // message-segment budget anchor
    static const std::vector<double> kFrameMsBuckets = {
        0.1, 0.5, 1, 2, 5, 10, 20, 50, 100, 500, 1000};
    registry.histogram("world_tick_frame_ms", {}, kFrameMsBuckets)
        .observe(static_cast<double>(elapsed_ms));
    registry.gauge("world_queue_depth")
        .store(static_cast<std::int64_t>(acceptanceQueue_.size()));
    cellTicksTotal_.increment(1);
    // M1 accepted/rejected counters are process-lifetime monotonic atoms
    // (absolute values at the export seam) — advance them by delta
    counter_advance_to(cellIntentsReceivedTotal_, lastIntentsReceived_,
                       egress_ ? egress_->receivedIntents() : 0);
    counter_advance_to(cellFramesRejectedTotal_, lastFramesRejected_,
                       egress_ ? egress_->rejectedFrames() : 0);
    for (const auto* scene : world_->scenes()) {
        const std::string scene_label = std::to_string(scene->scene_id());
        registry.gauge("world_entities", {{"scene", scene_label}})
            .store(static_cast<std::int64_t>(scene->get_entity_count()));
        registry.gauge("world_scene_tick", {{"scene", scene_label}})
            .store(static_cast<std::int64_t>(scene->tick_count()));
    }
}

} // namespace world_app
