#pragma once

// Login M1 client face (P4-4 batch items 3/4: nng migration -- login's
// outbound RPC chain re-equipped with link M1).
//
// The active endpoint dials the peer's M1 acceptance face via linkrpc RpcClient:
// request/response bodies are full MessageCodec frames, business semantics
// (encode/decode, success/failure adjudication) belong to the caller
// (LoginServer::preparePlayerOnline); this face only handles transport and
// correlation. peer_name selects the peer: item 3 = "world" (the base chain);
// item 4 = "baseappmgr" (AssignWorld landing adjudication -- AssignWorld has
// been split out into zone and is accepted by the manager control plane).
//
// The mechanism owns a pump thread (10 ms tick) -- preparePlayerOnline has
// synchronous wait semantics and is called on the login ingress host pump
// thread, so self-pumping and self-waiting would deadlock (same discipline as the
// admission face in batch item 1). port = 0 = face off (the process shell does
// not wire it; a missing RPC face is the caller's degradation seam); a missing
// route table = start false (misconfiguration surfaces, the caller degrades).

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace login {

struct M1BaseClientConfig {
    std::string self_name = "login";
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;              // 0 = face off
    std::string route_json;              // contract route table (absent = start false)
    std::string peer_name = "world";      // G-1 component name of the dialed peer
};

class M1BaseClient {
public:
    virtual ~M1BaseClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Synchronous RPC: input/return are full MessageCodec frames. Empty return
    // = transport unreachable / timeout (the caller degrades, same seam during
    // the stub era). Never call this on this class's pump thread.
    virtual std::optional<std::vector<std::uint8_t>> call(
        const std::vector<std::uint8_t>& frame, std::chrono::milliseconds timeout) = 0;

    // Peer link kUp (readiness observation face, for tests and orchestration).
    virtual bool peerUp() const = 0;
};

std::unique_ptr<M1BaseClient> makeM1BaseClient(M1BaseClientConfig config);

} // namespace login
