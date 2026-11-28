#pragma once

// Gateway M1 Base client plane (L53 third link of the login chain: Base
// activation via database).
//
// The active endpoint dials the Base PlayerStore M1 admission plane with
// linkrpc RpcClient: request/response bodies are full MessageCodec frames,
// business semantics (encoding/decoding, success/failure ruling) belong to the
// caller (GatewayServer::activateAndBindAtBase); this plane only handles
// transport and correlation (same shape as the batch 4 route client, same
// family as the batch 3 login Base client plane).
//
// The mechanism runs its own pump thread (10ms tick) -- activateAndBindAtBase
// has synchronous wait semantics and its call site sits on the gateway ingress
// host pump thread, so pumping and waiting on the same thread would deadlock
// (same discipline as the admission plane). port = 0 = plane off (not
// assembled, authentication falls back to the tolerance plane); missing route
// table = start false (wiring error made visible, caller degrades).

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gateway {

struct M1BaseClientConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;              // 0 = plane off
    std::string route_json;              // contract route table (missing = start false)
    std::string self_name = "gateway";   // this process's M1 handshake identity (unique per gateway process)
};

class M1BaseClient {
public:
    using ResponseFn = std::function<void(std::optional<std::vector<std::uint8_t>>)>;

    virtual ~M1BaseClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Synchronous RPC: input/return are full MessageCodec frames. Empty return
    // = transport unreachable / timeout (caller rules rejection based on plane
    // presence, same contract as the admission plane). Must not be called on
    // this class's pump thread.
    virtual std::optional<std::vector<std::uint8_t>> call(
        const std::vector<std::uint8_t>& frame, std::chrono::milliseconds timeout) = 0;

    // Start one opaque game-frame RPC. Completion runs on the client pump
    // thread; the host only records state and returns.
    virtual std::uint64_t callAsync(const std::vector<std::uint8_t>& frame,
                                    std::chrono::milliseconds timeout,
                                    ResponseFn onResponse) = 0;

    // Peer link kUp (readiness observation plane, for tests and orchestration).
    virtual bool peerUp() const = 0;
};

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig config);

} // namespace gateway
