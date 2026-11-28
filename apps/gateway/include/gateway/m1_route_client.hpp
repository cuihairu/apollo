#pragma once

// Gateway M1 route resolution client plane (P4-4 batch 4: nng migration --
// gateway->manager ResolveRoute reworked onto link M1).
//
// The active endpoint dials the manager M1 control plane with linkrpc RpcClient:
// request/response bodies are full MessageCodec frames, business semantics
// (encoding/decoding, success/failure ruling) belong to the caller
// (GatewayServer::fetchRouteSnapshot); this plane only handles transport and
// correlation.
//
// The mechanism runs its own pump thread (10ms tick) -- fetchRouteSnapshot has
// synchronous wait semantics and its call site sits on the gateway ingress host
// pump thread, so pumping and waiting on the same thread would deadlock
// (same discipline as batches 1/3). port = 0 = plane off (process shell does not
// wire up; nng stub-path behavior unchanged); missing route table = start false
// (wiring error made visible, caller degrades).

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gateway {

struct M1RouteClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;              // 0 = plane off
    std::string route_json;              // contract route table (missing = start false)
    std::string self_name = "gateway";   // this process's M1 handshake identity (unique per gateway process)
};

class M1RouteClient {
public:
    virtual ~M1RouteClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Synchronous RPC: input/return are full MessageCodec frames. Empty return
    // = transport unreachable / timeout (caller degrades, same seam as the stub
    // era). Must not be called on this class's pump thread.
    virtual std::optional<std::vector<std::uint8_t>> call(
        const std::vector<std::uint8_t>& frame, std::chrono::milliseconds timeout) = 0;

    // Peer link kUp (readiness observation plane, for tests and orchestration).
    virtual bool peerUp() const = 0;
};

std::unique_ptr<M1RouteClient> makeM1RouteClient(M1RouteClientConfig config);

} // namespace gateway
