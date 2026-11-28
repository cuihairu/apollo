#include "online_directory/online_directory.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace online_directory {

namespace migration = player_store::migration;

OnlineDirectory::OnlineDirectory(uint16_t port, std::string host)
    : host_(std::move(host))
    , port_(port) {
    // directory event face (P1-2): events go to the log (observable); from P3-1 increment ② an additional listener chain
    // (the cross-process mirroring publisher is wired in by the process shell via set_directory_event_listener)
    directory_.set_event_sink([this](const apollo::game::session::PlayerDirectory::Event& event) {
        static const char* kKindNames[] = {"SessionUp", "SessionDown", "SessionMoved",
                                           "SessionKicked"};
        apollo::core::log::global_log_manager()
            .createLogger("directory")
            ->info(std::string(kKindNames[static_cast<int>(event.kind)])
                   + " player=" + std::to_string(event.player_id) + " epoch="
                   + std::to_string(event.anchor_epoch) + " zone="
                   + std::to_string(event.zone_id) + " reason="
                   + std::to_string(event.reason));
        if (directory_listener_) {
            directory_listener_(event);
        }
    });
}

void OnlineDirectory::set_directory_event_listener(
    apollo::game::session::PlayerDirectory::EventSink listener) {
    directory_listener_ = std::move(listener);
}

void OnlineDirectory::set_admission_gate(std::function<bool()> gate) {
    admission_gate_ = std::move(gate);
}

void OnlineDirectory::set_drain(bool on) {
    drain_.store(on, std::memory_order_release);
}

std::size_t OnlineDirectory::intake_directory_full_report(
    const std::vector<apollo::game::session::MirrorEntry>& sessions) {
    return directory_.intake_full_report(sessions);
}

std::size_t OnlineDirectory::suspend_zone_sessions(std::uint32_t zone_id,
                                              std::uint64_t now_tick,
                                              std::uint64_t window_ticks) {
    return directory_.mark_suspended_by_zone(zone_id, now_tick, window_ticks);
}

std::size_t OnlineDirectory::suspend_gateway_sessions(std::uint32_t gateway_id,
                                                 std::uint64_t now_tick,
                                                 std::uint64_t window_ticks) {
    return directory_.mark_suspended_by_gateway(gateway_id, now_tick, window_ticks);
}

std::size_t OnlineDirectory::sweep_suspended(std::uint64_t now_tick) {
    return directory_.sweep(now_tick);
}

OnlineDirectory::~OnlineDirectory() {
    stop();
}

bool OnlineDirectory::assignWorld(
    PlayerID playerId,
    const apollo::game::base::WorldAssignment& assignment
) {
    if (playerId == 0) {
        return false;
    }
    // recovery-phase exclusivity (P3-1 increment ③) and update draining (backup-revive §8 path 1 gap)
    // share one gate: during any closed period, refuse new placement - placement no longer points to a fleet process inside an update window
    if (drain_.load(std::memory_order_acquire)) {
        return false;
    }
    if (admission_gate_ && !admission_gate_()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(assignmentsMutex_);
        assignments_[playerId] = assignment;
    }
    // directory event face (P1-2): placement migration produces SessionMoved; when the player has no entry yet the directory
    // takes no action (SessionUp is carried by the anchor registered in bindSession)
    directory_.moved(playerId, assignment);
    return true;
}

void OnlineDirectory::updateWorldAssignment(
    PlayerID playerId, const apollo::game::base::WorldAssignment& assignment) {
    std::lock_guard<std::mutex> lock(assignmentsMutex_);
    assignments_[playerId] = assignment;
}

bool OnlineDirectory::clearWorldAssignment(PlayerID playerId) {
    std::lock_guard<std::mutex> lock(assignmentsMutex_);
    return assignments_.erase(playerId) > 0;
}

bool OnlineDirectory::bindSession(PlayerID playerId, const apollo::game::base::SessionBinding& binding) {
    if (playerId == 0 || binding.session_id == 0) {
        return false;
    }
    // recovery-phase exclusivity (P3-1 increment ③) and update draining (§8 path 1 gap) share one gate
    if (drain_.load(std::memory_order_acquire)) {
        return false;
    }
    if (admission_gate_ && !admission_gate_()) {
        return false;
    }
    // reject late input from an old session (D07 §3.2): within the same session line, reject a rebinding at a lower generation - overwriting would
    // roll the directory binding back. Rule is applied only within the same session_id line (bindGeneration is the gateway's
    // per-session in-memory counter, reset to 1 on restart): across session_id = a new line and a fresh login, accepted
    // as usual (strict cross-line monotonicity would kill legitimate relogins). 0 = the old peer declared nothing, accepted without inference.
    if (const auto* entry = directory_.find(playerId);
        entry != nullptr
        && binding.session_id == entry->binding.session_id
        && binding.session_version != 0 && entry->binding.session_version != 0
        && binding.session_version < entry->binding.session_version) {
        return false;
    }
    sessionLocator_.bind(playerId, binding);

    // directory registration anchor (P1-2): entry-level ground truth + SessionUp event; when the account already has an entry,
    // the directory completes the takeover in place (SessionKicked event face)
    apollo::game::base::WorldAssignment assignment;
    {
        std::lock_guard<std::mutex> lock(assignmentsMutex_);
        const auto it = assignments_.find(playerId);
        if (it != assignments_.end()) {
            assignment = it->second;
        }
    }
    directory_.session_up(playerId, binding, assignment);
    return true;
}

bool OnlineDirectory::unbindSession(protocol::SessionID sessionId) {
    const auto playerId = sessionLocator_.find_player_by_session(sessionId);
    if (!playerId.has_value()) {
        return false;
    }
    sessionLocator_.unbind_session(sessionId);
    sessionLocator_.unbind_player(*playerId);
    directory_.session_down(*playerId);
    return true;
}

bool OnlineDirectory::reconcileDirectory(const std::vector<PlayerID>& reported_online) const {
    return directory_.reconcile(reported_online);
}

std::optional<PlayerID> OnlineDirectory::findPlayerBySession(protocol::SessionID sessionId) const {
    return sessionLocator_.find_player_by_session(sessionId);
}

std::optional<apollo::game::base::WorldAssignment> OnlineDirectory::resolveWorldAssignment(
    PlayerID playerId,
    protocol::SessionID sessionId
) const {
    if (playerId == 0 && sessionId != 0) {
        const auto resolved = sessionLocator_.find_player_by_session(sessionId);
        if (!resolved.has_value()) {
            return std::nullopt;
        }
        playerId = *resolved;
    }

    std::lock_guard<std::mutex> lock(assignmentsMutex_);
    const auto it = assignments_.find(playerId);
    if (it == assignments_.end() || !it->second.is_assigned()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<apollo::game::base::SessionBinding> OnlineDirectory::resolveSessionBinding(
    PlayerID playerId,
    protocol::SessionID sessionId
) const {
    if (sessionId != 0) {
        const auto resolved = sessionLocator_.find_player_by_session(sessionId);
        if (resolved.has_value()) {
            const auto binding = sessionLocator_.find_by_player(*resolved);
            if (binding.has_value()) {
                return binding;
            }
        }
    }

    if (playerId == 0) {
        return std::nullopt;
    }

    return sessionLocator_.find_by_player(playerId);
}

void OnlineDirectory::start() {
    if (running_) return;

    running_ = true;

    // M1 control face (P4-4 batch ④): nonzero m1_port_ = link M1 face (dispatchRequest
    // passes straight through - nng REP was retired in batch ⑤ [stub transport dead face]); assembly failure degrades gracefully (warn + do not block
    // startup, control face absent).
    if (m1_enabled_) {
        M1ControlServerConfig m1Config;
        m1Config.host = host_;
        m1Config.port = m1_port_;
        m1Config.route_json = m1_route_json_;
        m1Server_ = makeM1ControlServer(
            std::move(m1Config), [this](const std::uint8_t* frame, std::size_t size) {
                // acceptance exceptions become error responses (audit M3): bad-frame decode / acceptance throws must not escape
                // the M1 pump thread (std::terminate takes down the host process face) - the player_store
                // M1 acceptance face uses the same backstop.
                try {
                    return dispatchRequest(std::vector<std::uint8_t>(frame, frame + size));
                } catch (const std::exception&) {
                    protocol::ErrorMessage error{};
                    error.code = 1;
                    error.message = "Directory request rejected";
                    return protocol::MessageCodec::encode(error);
                }
            });
        if (m1Server_->start()) {
            apollo::core::log::global_log_manager()
                .createLogger("login")
                ->info("M1 control face listening on " + host_ + ":"
                       + std::to_string(m1Server_->listenPort()));
        } else {
            apollo::core::log::global_log_manager()
                .createLogger("login")
                ->warning("M1 control face degraded: route table unavailable ("
                          + m1_route_json_ + "), nng transport stays");
            m1Server_.reset();
        }
    }

    apollo::core::log::global_log_manager()
        .createLogger("login")
        ->info("OnlineDirectory listening on " + host_ + ":" + std::to_string(port_));
}

void OnlineDirectory::stop() {
    running_ = false;

    // wind down the M1 face first (pump thread stops driving + listener torn down).
    if (m1Server_) {
        m1Server_->stop();
        m1Server_.reset();
    }
}

std::vector<uint8_t> OnlineDirectory::dispatchRequest(const std::vector<uint8_t>& data) {
    auto header = protocol::MessageCodec::parseHeader(data);
    auto msgType = static_cast<protocol::MessageType>(header.type);

    switch (msgType) {
        case protocol::MessageType::PLAYER_ASSIGN_WORLD_REQUEST:
            return handlePlayerAssignWorldRequest(data);

        case protocol::MessageType::PLAYER_RESOLVE_ROUTE_REQUEST:
            return handlePlayerResolveRouteRequest(data);

        // player migration orchestration command (P0-2 path 2; ops/fleetctl -> manager execution face.
        // TYPE pins the generator MsgId (the legacy enum lacks the internal family); case labels echo it back)
        case static_cast<protocol::MessageType>(migration::MigrateRequest::TYPE):
            return handlePlayerMigrateRequest(data);

        case protocol::MessageType::PING:
            return handlePing(data);

        default:
            protocol::ErrorMessage err;
            err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
            err.message = "Unknown message type";
            return protocol::MessageCodec::encode(err, header.sessionId);
    }
}

std::vector<uint8_t> OnlineDirectory::handlePlayerAssignWorldRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto assignReq = protocol::MessageCodec::decodeBody<protocol::PlayerAssignWorldRequest>(bodyData);

    protocol::PlayerAssignWorldResponse response;
    response.success = false;
    response.routeVersion = assignReq.routeVersion;

    apollo::game::base::WorldAssignment assignment;
    assignment.world_id = assignReq.worldId;
    assignment.map_id = assignReq.mapId;
    assignment.instance_id = assignReq.instanceId;
    assignment.space_id = assignReq.spaceId;
    assignment.route_version = assignReq.routeVersion;
    assignment.topology_version = assignReq.topologyVersion;  // L117: topology domain moves with the placement
    assignment.cell_id = assignReq.cellId;  // L116: executing process moves with the placement
    assignment.simulation_epoch = assignReq.simulationEpoch;
    assignment.write_gen = assignReq.writeGen;  // L118: ownership domain moves with the placement
    // L122: the M1 endpoint domain of the owning cell moves with the placement (968 is the carrying domain; the directory only carries it, not deciding)
    assignment.cell_host = assignReq.cellHost;
    assignment.cell_port = assignReq.cellPort;
    // D12: the M1 endpoint domain of the owning Base moves with the placement (stamped by the actual login dial, settled per Base
    // for routing; carrying domain, the directory only carries and does not decide)
    assignment.base_host = assignReq.baseHost;
    assignment.base_port = assignReq.basePort;

    if (assignWorld(assignReq.playerId, assignment)) {
        response.success = true;
    } else {
        response.errorMessage = "Failed to assign player world";
    }

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> OnlineDirectory::handlePlayerResolveRouteRequest(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    const auto resolveReq = protocol::MessageCodec::decodeBody<protocol::PlayerResolveRouteRequest>(bodyData);

    protocol::PlayerResolveRouteResponse response;
    response.success = false;
    response.playerId = resolveReq.playerId;
    response.sessionId = resolveReq.sessionId;

    const auto resolvedPlayerId = resolveReq.playerId != 0
        ? std::optional<PlayerID>(resolveReq.playerId)
        : findPlayerBySession(resolveReq.sessionId);

    if (!resolvedPlayerId.has_value()) {
        response.errorMessage = "Player not found for route resolution";
        return protocol::MessageCodec::encode(response, header.sessionId);
    }

    response.playerId = *resolvedPlayerId;

    const auto binding = resolveSessionBinding(*resolvedPlayerId, resolveReq.sessionId);
    const auto assignment = resolveWorldAssignment(*resolvedPlayerId, resolveReq.sessionId);
    if (!binding.has_value() || !assignment.has_value()) {
        response.errorMessage = "Player route is not ready";
        return protocol::MessageCodec::encode(response, header.sessionId);
    }

    response.success = true;
    response.sessionId = binding->session_id;
    response.gatewayId = binding->gateway_id;
    response.gatewayAddr = binding->gateway_addr;
    response.worldId = assignment->world_id;
    response.mapId = assignment->map_id;
    response.instanceId = assignment->instance_id;
    response.spaceId = assignment->space_id;
    response.routeVersion = assignment->route_version;
    response.topologyVersion = assignment->topology_version;  // L117: topology domain returned by the resolution face
    response.cellId = assignment->cell_id;
    response.simulationEpoch = assignment->simulation_epoch;
    response.sessionVersion = binding->session_version;  // written by the binding face, returned by the resolution face
    response.writeGen = assignment->write_gen;  // L118: ownership domain returned by the resolution face
    response.cellHost = assignment->cell_host;  // L122: owning cell endpoint domain returned by the resolution face
    response.cellPort = assignment->cell_port;
    response.baseHost = assignment->base_host;  // D12: owning Base endpoint domain returned by the resolution face
    response.basePort = assignment->base_port;

    return protocol::MessageCodec::encode(response, header.sessionId);
}

std::vector<uint8_t> OnlineDirectory::handlePing(const std::vector<uint8_t>& request) {
    auto header = protocol::MessageCodec::parseHeader(request);
    std::vector<uint8_t> bodyData(request.begin() + sizeof(protocol::MessageHeader), request.end());

    auto ping = protocol::MessageCodec::decodeBody<protocol::Ping>(bodyData);

    protocol::Pong pong;
    pong.timestamp = ping.timestamp;

    return protocol::MessageCodec::encode(pong, header.sessionId);
}

// orchestration command entry (942->943; ops/fleetctl synchronously waits on 943, duration fields returned as-is -
// the per-player switch timings of §9.8 are measured on this face). Parse failure returns ErrorMessage; the failure semantics of migratePlayer (including
// everything after step ③ being non-revocable) live entirely inside the orchestration function; this layer only translates.
// migration identity idempotence (P3-6): replay of the same (player, request_id) = the cached success receipt returned verbatim
// (no re-run of orchestration - a re-run would freeze the source and adopt the target a second time); failures are not cached,
// and request_id = 0 does not count (see the member note).
std::vector<uint8_t> OnlineDirectory::handlePlayerMigrateRequest(
    const std::vector<uint8_t>& request) {
    protocol::SessionID session = 0;
    migration::MigrateRequest req;
    if (!migration::decodeFrame(request, req, session)) {
        protocol::ErrorMessage err;
        err.code = static_cast<uint32_t>(protocol::MessageType::ERROR);
        err.message = "Bad player migrate request";
        return protocol::MessageCodec::encode(
            err, protocol::MessageCodec::parseHeader(request).sessionId);
    }

    if (req.request_id != 0) {
        const auto it = migrateReplies_.find(req.player_id);
        if (it != migrateReplies_.end() && it->second.first == req.request_id) {
            return it->second.second;
        }
    }

    const auto res = migratePlayer(req.player_id, req.source_host,
                                   static_cast<std::uint16_t>(req.source_port),
                                   req.target_host,
                                   static_cast<std::uint16_t>(req.target_port),
                                   req.target_zone_id);

    migration::MigrateReply reply;
    reply.request_id = req.request_id;
    reply.player_id = req.player_id;
    reply.ok = res.ok;
    reply.new_epoch = res.new_epoch;
    reply.error_message = res.error_message;
    reply.freeze_ms = res.freeze_ms;
    reply.handoff_ms = res.handoff_ms;
    reply.total_ms = res.total_ms;
    apollo::core::log::global_log_manager().createLogger("login")
        ->info("migrate player " + std::to_string(req.player_id)
               + " -> zone " + std::to_string(req.target_zone_id)
               + (res.ok ? std::string(" ok total_ms=") : std::string(" failed (")
                  + res.error_message + ") total_ms=")
               + std::to_string(res.total_ms));
    std::vector<uint8_t> out = migration::encodeFrame(reply, session);
    if (res.ok && req.request_id != 0) {
        migrateReplies_[req.player_id] = {req.request_id, out};
    }
    return out;
}

int64_t OnlineDirectory::getCurrentTimeMs() const {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

// ---- player migration orchestration (P0-2 path 2, five steps, backup-revive §9.2; the five steps are strictly ordered -
// the next step may not start until the previous one is confirmed complete) ----

void OnlineDirectory::set_snapshot_publisher(
    std::shared_ptr<apollo::game::session::DirectoryPublisher> publisher) {
    snapshot_publisher_ = std::move(publisher);
}

std::vector<apollo::game::session::MirrorEntry> OnlineDirectory::collectMirrorEntries() const {
    std::vector<apollo::game::session::MirrorEntry> entries;
    entries.reserve(directory_.size());
    for (const auto player_id : directory_.online_ids()) {
        const auto* entry = directory_.find(player_id);
        if (entry == nullptr) {
            continue;
        }
        apollo::game::session::MirrorEntry me;
        me.player_id = player_id;
        me.anchor_epoch = entry->anchor_epoch;
        me.session_id = entry->binding.session_id;
        me.gateway_id = entry->binding.gateway_id;
        me.zone_id = entry->zone_id;
        me.state = entry->state;
        me.assignment = entry->assignment;
        entries.push_back(me);
    }
    return entries;
}

OnlineDirectory::MigrationResult OnlineDirectory::migratePlayer(
    std::uint64_t player_id,
    const std::string& source_host, std::uint16_t source_port,
    const std::string& target_host, std::uint16_t target_port,
    std::uint32_t target_zone_id) {
    MigrationResult out;
    const auto t0 = std::chrono::steady_clock::now();
    auto msSince = [&t0]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0).count();
    };

#if !APOLLO_NET_LINK_HAS_JSON
    (void)player_id; (void)source_host; (void)source_port;
    (void)target_host; (void)target_port; (void)target_zone_id;
    out.error_message = "migration dial unavailable (no json)";
    return out;
#else
    // precondition: directory entry registered + parameters complete (zone reverse-lookup key 0 = undeclared, reject - same
    // contract as mark_suspended_by_zone)
    const auto* entry = directory_.find(player_id);
    if (entry == nullptr) {
        out.error_message = "unknown player in directory";
        return out;
    }
    if (target_zone_id == 0) {
        out.error_message = "target zone id required";
        return out;
    }
    if (source_port == 0 || target_port == 0) {
        out.error_message = "source/target m1 address required";
        return out;
    }
    const std::uint64_t oldEpoch = entry->anchor_epoch;
    const std::uint64_t sessionId = entry->binding.session_id;
    const std::uint32_t gatewayId = entry->binding.gateway_id;
    const auto assignment = entry->assignment;
    const std::uint64_t requestId = migrateSeq_++;

    // ① stop writes (933 -> 934 accepted)
    {
        migration::FreezeRequest req;
        req.player_id = player_id;
        req.request_id = requestId;
        player_store::StoreDial dial(m1_route_json_, "login", "world",
                            source_host, source_port);
        auto reply = dial.ready() && dial.waitUp()
                         ? dial.call(migration::encodeFrame(req))
                         : std::nullopt;
        if (!reply) {
            out.error_message = "freeze: source unreachable or timeout";
            return out;
        }
        migration::FreezeReply fr;
        protocol::SessionID session = 0;
        if (!migration::decodeFrame(*reply, fr, session) || !fr.accepted) {
            out.error_message = "freeze rejected: "
                + (fr.error_message.empty() ? std::string("undecodable reply")
                                            : fr.error_message);
            return out;
        }
    }
    out.freeze_ms = msSince();

    // ③ hand over write rights (937 -> 938 accepted; epoch = old+1, §9.2 ③; carries the source address -
    // the new zone pulls 935/936 on-site; the faster side has already flushed before sending)
    const std::uint64_t newEpoch = oldEpoch + 1;
    {
        migration::HandoffRequest req;
        req.player_id = player_id;
        req.request_id = requestId;
        req.new_epoch = newEpoch;
        req.session_id = sessionId;
        req.gateway_id = gatewayId;
        req.source_host = source_host;
        req.source_port = source_port;
        player_store::StoreDial dial(m1_route_json_, "login", "world",
                            target_host, target_port);
        auto reply = dial.ready() && dial.waitUp()
                         ? dial.call(migration::encodeFrame(req))
                         : std::nullopt;
        if (!reply) {
            out.error_message = "handoff: target unreachable or timeout";
            return out;
        }
        migration::HandoffReply hr;
        protocol::SessionID session = 0;
        if (!migration::decodeFrame(*reply, hr, session) || !hr.accepted) {
            out.error_message = "handoff rejected: "
                + (hr.error_message.empty() ? std::string("undecodable reply")
                                            : hr.error_message);
            return out;  // post-③ non-revocable face - on failure stays in Transferring (§9.2 manual intervention)
        }
    }
    out.handoff_ms = msSince();

    // ④ directory repoint + immediate snapshot push (§9.2 ④: no waiting for the 10s snapshot period). The owning Base
    // endpoint is refreshed to the target along with the repoint (D22 drill line ③ refreshes Base routing: 918 resolution returns the new
    // owner, and the settlement face re-drives placement onto the new Base rather than calling back to the frozen source); write_gen stays
    // in its own domain - the profile write-rights generation moves with the 915 placement, and the migration orchestration does not infer it (L118 domain discipline).
    auto rehomed = assignment;
    rehomed.base_host = target_host;
    rehomed.base_port = target_port;
    if (!directory_.moved(player_id, rehomed, newEpoch, target_zone_id)) {
        out.error_message = "directory moved rejected";
        return out;
    }
    updateWorldAssignment(player_id, rehomed);  // 918 reads the projection table, repoints synchronously
    std::size_t pushed_parts = 0;
    if (snapshot_publisher_) {
        pushed_parts = snapshot_publisher_->publish_snapshot(collectMirrorEntries());
    }
    apollo::core::log::global_log_manager().createLogger("login")
        ->info("directory rehome: player " + std::to_string(player_id)
               + " -> zone " + std::to_string(target_zone_id)
               + " epoch=" + std::to_string(newEpoch)
               + " snapshot_parts=" + std::to_string(pushed_parts));

    out.new_epoch = newEpoch;
    out.new_zone_id = target_zone_id;
    out.ok = true;
    out.total_ms = msSince();
    return out;
#endif
}

} // namespace online_directory
