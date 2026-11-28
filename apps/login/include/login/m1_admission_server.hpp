#pragma once

// Login M1 admission acceptance face (P4-4 batch item 1: nng migration -- the
// gateway admission RPC re-equipped with link M1).
//
// Passive endpoint + linkrpc RpcServer: gateway dials in with a link active
// endpoint; the request body is a full MessageCodec frame (header+body). This
// face interprets no business -- the handler (LoginServer's session-validation
// path) passes through verbatim, so the transport re-equipment costs the
// execution side zero changes.
//
// The mechanism owns a pump thread (10 ms tick; the caller's thread never pumps
// -- the admission RPC has synchronous wait semantics, so the pump must live
// independently of the caller). m1_port = 0 = face off (the process shell does
// not wire it; v1 behavior unchanged); a missing route table / port bind failure
// = start false (misconfiguration surfaces, the caller degrades).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace login {

struct M1AdmissionConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;              // 0 = face off
    std::string route_json;              // contract route table (absent = start false)
};

class M1AdmissionServer {
public:
    // Request handler: input = full MessageCodec frame, return = full response
    // frame.
    // Called on the pump thread -- must not block.
    using Handler = std::function<std::vector<std::uint8_t>(const std::uint8_t* frame,
                                                            std::size_t size)>;

    virtual ~M1AdmissionServer() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Actual listening port (port 0 = kernel-assigned; tests read back here).
    virtual std::uint16_t listenPort() const = 0;
    // Whether a handshaked peer exists (gateway link kUp).
    virtual bool peerConnected() const = 0;
};

std::unique_ptr<M1AdmissionServer> makeM1AdmissionServer(M1AdmissionConfig config,
                                                         M1AdmissionServer::Handler handler);

} // namespace login
