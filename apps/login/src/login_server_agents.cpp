#include "login/login_server.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include <cstdint>
#include <iostream>
#include <chrono>
#include <utility>
#include <random>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <filesystem>
#include "apollo/utils/crypto.h"

using apollo::utils::PasswordHash;

namespace login {
namespace {

// P4-4 batch-3 retrofit seam (batch-5 retires the nng stub path): the M1 face = the only transport (all frames in/out +
// corr correlation belongs to linkrpc). Missing/failed face assembly always throws -> preparePlayerOnline
// catches -> degradation seam (same spot as the stub era: transport absent / envelope incomplete != session fact); only a response with
// success=false is a real rejection.
constexpr std::uint32_t kM1BaseTimeoutMs = 500;  // Per-call synchronous wait upper bound

template <typename Req, typename Resp>
Resp callBaseRpc(M1BaseClient* m1, const Req& request, SessionID sessionId,
                 protocol::MessageType expect) {
    if (m1 == nullptr) {
        throw std::runtime_error("base M1 rpc face not assembled");
    }
    const auto response = m1->call(protocol::MessageCodec::encode(request, sessionId),
                                   std::chrono::milliseconds(kM1BaseTimeoutMs));
    if (!response) {
        throw std::runtime_error("base M1 rpc unreachable or timed out");
    }
    const auto header = protocol::MessageCodec::parseHeader(*response);
    if (static_cast<protocol::MessageType>(header.type) != expect) {
        throw std::runtime_error("base M1 rpc envelope mismatch");
    }
    const std::vector<std::uint8_t> body(response->begin() +
                                             sizeof(protocol::MessageHeader),
                                         response->end());
    Resp parsed;
    protocol::MessageCodec::decodeBody(body, parsed);
    return parsed;
}

} // namespace

bool LoginServer::preparePlayerOnline(
    PlayerID playerId,
    SessionID sessionId,
    const std::string& gatewayUrl,
    std::string& errorMessage
) {
    try {
        // Layout generation stamp (L120 topology producer wiring): the directory registry holds World's committed
        // 968 position projection -- look up the layout generation by the initial (world, space); no projection = 0 undeclared
        // (before first start / first layout change; do not fabricate a value). Cross-thread read-only (registry same as the WorldApp
        // registry contract: written by the M1 pump thread, read by the address-lookup thread).
        const auto topology_from_projection = [this]() -> std::uint64_t {
            if (positionProjectionRegistry_ == nullptr) {
                return 0;
            }
            const auto* proj = positionProjectionRegistry_->find_projection(
                config_.initialWorldId, config_.initialSpaceId);
            return proj != nullptr ? proj->topology_version : 0;
        };
        // Position routing watermark stamp (L120 route-version producer wiring): route_version = 968
        // projection's assignment_version (ownership version watermark, same source as 962, produced by the World allocator)
        // -- rejecting stale projections is already handled by the 968 watermark verdict; this field only carries the watermark (the gateway route
        // cache judges staleness by it). No projection = 0 undeclared (do not fabricate; do not reuse the old hardcoded 1).
        const auto route_version_from_projection = [this]() -> std::uint64_t {
            if (positionProjectionRegistry_ == nullptr) {
                return 0;
            }
            const auto* proj = positionProjectionRegistry_->find_projection(
                config_.initialWorldId, config_.initialSpaceId);
            return proj != nullptr ? proj->assignment_version : 0;
        };
        // Owning cell M1 endpoint stamp (L122 gateway direct-connect endpoint discovery face): the directory registry
        // holds the owning cell M1 listen endpoint from the 968 projection (same source as 960 host/port) -- carried along
        // with the landing row into 915, and the gateway connects directly to the owning cell via 918. No projection / cell has not declared a listen
        // = empty/0 undeclared (do not fabricate; the gateway side falls back to the World relay).
        const auto cell_endpoint_from_projection =
            [this]() -> std::pair<std::string, std::uint32_t> {
                if (positionProjectionRegistry_ == nullptr) {
                    return {};
                }
                const auto* proj = positionProjectionRegistry_->find_projection(
                    config_.initialWorldId, config_.initialSpaceId);
                if (proj == nullptr) {
                    return {};
                }
                return {proj->cell_host, proj->cell_port};
            };
        protocol::PlayerActivateRequest activateReq;
        activateReq.playerId = playerId;
        const auto activateResp =
            callBaseRpc<protocol::PlayerActivateRequest, protocol::PlayerActivateResponse>(
                worldStoreClient_.get(), activateReq, sessionId,
                protocol::MessageType::PLAYER_ACTIVATE_RESPONSE
            );

        if (!activateResp.success) {
            errorMessage = activateResp.errorMessage.empty()
                ? "BaseApp rejected player activation"
                : activateResp.errorMessage;
            return false;
        }

        protocol::PlayerBindSessionRequest bindReq;
        bindReq.playerId = playerId;
        bindReq.sessionId = sessionId;
        bindReq.gatewayId = 1;
        bindReq.gatewayAddr = gatewayUrl;
        bindReq.sessionVersion = 1;  // Login = first bind of a new session (rebind generation follows the gateway reconnect face)

        const auto bindResp =
            callBaseRpc<protocol::PlayerBindSessionRequest, protocol::PlayerBindSessionResponse>(
                worldStoreClient_.get(), bindReq, sessionId,
                protocol::MessageType::PLAYER_BIND_SESSION_RESPONSE
            );

        if (!bindResp.success) {
            errorMessage = bindResp.errorMessage.empty()
                ? "BaseApp rejected session binding"
                : bindResp.errorMessage;
            return false;
        }

        if (directory_) {
            apollo::game::base::SessionBinding binding;
            binding.session_id = sessionId;
            binding.gateway_id = bindReq.gatewayId;
            binding.gateway_addr = gatewayUrl;
            binding.session_version = bindReq.sessionVersion;
            apollo::game::base::WorldAssignment assignment;
            assignment.world_id = config_.initialWorldId;
            assignment.map_id = config_.initialMapId;
            assignment.instance_id = config_.initialInstanceId;
            assignment.space_id = config_.initialSpaceId;
            assignment.route_version = route_version_from_projection();
            assignment.topology_version = topology_from_projection();
            const auto cell_endpoint = cell_endpoint_from_projection();
            assignment.cell_host = cell_endpoint.first;  // L122: endpoint fields carried along with the landing row
            assignment.cell_port = cell_endpoint.second;
            // D12 per-Base settlement routing: login actually dials the owning Base's M1 endpoint carried along with the landing row --
            // the cell settlement face dials 958 per player based on this. Face off (port 0) = undeclared (empty/0 does not fabricate
            // a value); the settlement face falls back to the single-Base config).
            assignment.base_host = config_.worldStoreM1Port != 0
                                       ? config_.worldStoreM1Host
                                       : std::string();
            assignment.base_port =
                config_.worldStoreM1Port != 0 ? config_.worldStoreM1Port : 0;
            if (!directory_->bindSession(playerId, binding) || !directory_->assignWorld(playerId, assignment)) {
                errorMessage = "Login directory rejected admission";
                return false;
            }
            return true;
        }

        protocol::PlayerAssignWorldRequest assignReq;
        assignReq.playerId = playerId;
        assignReq.worldId = config_.initialWorldId;
        assignReq.mapId = config_.initialMapId;
        assignReq.instanceId = config_.initialInstanceId;
        assignReq.spaceId = config_.initialSpaceId;
        assignReq.routeVersion = route_version_from_projection();
        assignReq.topologyVersion = topology_from_projection();
        const auto cell_endpoint = cell_endpoint_from_projection();
        assignReq.cellHost = cell_endpoint.first;  // L122: endpoint fields carried along with the landing row
        assignReq.cellPort = cell_endpoint.second;
        // D12 per-Base settlement routing: login actually dials the owning Base's M1 endpoint carried along with the landing row (face off
        // = empty/0 undeclared, do not fabricate).
        assignReq.baseHost = config_.worldStoreM1Port != 0
                                 ? config_.worldStoreM1Host
                                 : std::string();
        assignReq.basePort =
            config_.worldStoreM1Port != 0 ? config_.worldStoreM1Port : 0;

        const auto assignResp =
            callBaseRpc<protocol::PlayerAssignWorldRequest, protocol::PlayerAssignWorldResponse>(
                m1OnlineDirectoryClient_.get(), assignReq, sessionId,
                protocol::MessageType::PLAYER_ASSIGN_WORLD_RESPONSE
            );

        if (!assignResp.success) {
            errorMessage = assignResp.errorMessage.empty()
                ? "BaseApp rejected initial world assignment"
                : assignResp.errorMessage;
            return false;
        }

        return true;
    } catch (const std::exception& ex) {
        // Do not issue a usable login ticket until player data and routing are authoritatively confirmed.
        apollo::core::log::global_log_manager()
            .createLogger("login_server")
            ->warning("Player admission failed for player "
                      + std::to_string(playerId) + ": " + ex.what());
        errorMessage = std::string("Player data or routing unavailable: ") + ex.what();
        return false;
    }
}

bool LoginServer::parseGatewayEndpoint(
    const std::string& gatewayUrl,
    std::string& outHost,
    uint16_t& outPort
) {
    constexpr const char* scheme = "tcp://";
    std::string endpoint = gatewayUrl;
    if (endpoint.rfind(scheme, 0) == 0) {
        endpoint.erase(0, 6);
    }

    const auto colon = endpoint.rfind(':');
    if (colon == std::string::npos) {
        return false;
    }

    outHost = endpoint.substr(0, colon);
    if (outHost.empty()) {
        return false;
    }

    try {
        const auto port = std::stoi(endpoint.substr(colon + 1));
        if (port < 0 || port > 65535) {
            return false;
        }
        outPort = static_cast<uint16_t>(port);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace login
