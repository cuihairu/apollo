#pragma once

// ManagerApp M1 control plane (P4-4 batch 4: nng migration — the baseappmgr RepSocket control
// plane is re-outfitted as link M1).
//
// Passive endpoint + linkrpc RpcServer: login (AssignWorld placement arbitration) and gateway
// (ResolveRoute route resolution) each dial in over a link active endpoint, both accepted on the
// same face — the link manager's passive endpoint fans them out into the table by the dialer's
// self-reported name (link_manager.hpp discipline); the RpcServer is installed on peer_listener
// (one install per peer pair, same shape as the batch-1 admission face).
// Request body = a full MessageCodec frame; this face does not interpret business logic — the
// handler (OnlineDirectory's dispatch path) passes frames through unchanged, so the transport
// re-outfit leaves zero fork on the execution side.
//
// The mechanism face owns its pump thread (10ms tick; the caller thread does not pump).
// m1_port = 0 = face off (the process shell leaves it unwired, the control plane is absent);
// missing route table / port already bound = start false (assembly errors surface visibly,
// the caller degrades).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace online_directory {

struct M1ControlServerConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;              // 0 = face off
    std::string route_json;              // contract route table (missing = start false)
};

class M1ControlServer {
public:
    // Request handler: input = full MessageCodec frame, return = full response frame.
    // Called on the pump thread — must not block.
    using Handler = std::function<std::vector<std::uint8_t>(const std::uint8_t* frame,
                                                            std::size_t size)>;

    virtual ~M1ControlServer() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Actual listening port (port 0 = kernel-assigned; tests read back through this).
    virtual std::uint16_t listenPort() const = 0;
    // Number of handshaked peers (one each for login + gateway, the fan-out face).
    virtual std::size_t peerCount() const = 0;
};

std::unique_ptr<M1ControlServer> makeM1ControlServer(M1ControlServerConfig config,
                                                     M1ControlServer::Handler handler);

} // namespace online_directory
