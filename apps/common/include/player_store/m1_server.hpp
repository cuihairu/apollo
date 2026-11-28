#pragma once

// Zone M1 base acceptance face (P4-4 batch ③: nng migration — the login→base RPC chain is
// re-dressed onto link M1).
//
// Passive endpoint + linkrpc RpcServer: login dials in with a link active endpoint, and the
// request body is a full MessageCodec frame (header + body). This face does not interpret the
// payload — the handler (a straight pass-through to PlayerStore's dispatchRequest) takes it in
// and returns it unchanged, so the transport swap causes no divergence on the execution side.
//
// The mechanism owns its pump thread (10 ms ticks; the caller thread never pumps — acceptance
// and replies all run inside the pump-tick chain, same shape as the LogPushClient/batch ①
// admission face). m1_port = 0 means face off (the process shell wires nothing, and the nng
// REP path behaves as before); a missing route table or a port already in use makes start()
// return false (surfacing assembly errors so the caller can degrade).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace player_store {

struct PlayerStoreLinkServerConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;              // 0 = face off
    std::string route_json;              // Contract route table (missing = start false)
    std::string self_name = "world";
    std::string endpoint_name = "login";
};

class PlayerStoreLinkServer {
public:
    // Request handler: input = a full MessageCodec frame, return = a full response frame.
    // Invoked on the pump thread — must not block.
    using Handler = std::function<std::vector<std::uint8_t>(const std::uint8_t* frame,
                                                            std::size_t size)>;

    virtual ~PlayerStoreLinkServer() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Actual listening port (port 0 = kernel-assigned; tests read it back here).
    virtual std::uint16_t listenPort() const = 0;
    // Whether a handshaken peer exists (login link kUp).
    virtual bool peerConnected() const = 0;
};

std::unique_ptr<PlayerStoreLinkServer> makePlayerStoreLinkServer(PlayerStoreLinkServerConfig config,
                                               PlayerStoreLinkServer::Handler handler);

} // namespace player_store
