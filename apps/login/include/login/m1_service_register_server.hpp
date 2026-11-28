#pragma once

// Login M1 service-registration acceptance face (L123 service-directory first
// slice): Base/World dial in with bare 964 service_register_request (same
// convention as 960 cell_register -- control-plane fact registration, not a
// business RPC). The acceptance point adjudicates synchronously
// (ServiceRegistry) and replies with 965 service_register_reply, addressed by
// the peer's self-reported name.
//
// Distinct from m1_admission_server: admission is a gateway->login linkrpc
// business call; service registration is the control-plane registration of each
// service process (late redial / generation-change semantics follow the
// registration discipline, not the RPC request/response lifecycle). The
// mechanism owns a pump thread (10 ms tick, same as admission); the registry is
// owned by the host (LoginServer) -- this face only accepts, it does not own.
//
// m1ServiceRegisterPort = 0 = face off (default form is not wired); a missing
// route table / port bind failure = start false (misconfiguration surfaces, the
// host degrades with a warning).

#include "login/position_projection_registry.hpp"
#include "login/service_registry.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace login {

struct M1ServiceRegisterConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;  // 0 = kernel-assigned (tests read back via listenPort)
    std::string route_json;  // contract route table (absent = start false)
    // Heartbeat expiry window (milliseconds; 0 = no sweep): registrations whose
    // last-heard exceeds the window leave the directory. Dialers heartbeat every
    // 5000 ms by default (M1ServiceRegisterClientConfig); the window takes three
    // ticks to tolerate dropped ticks.
    std::uint64_t heartbeat_timeout_ms = 15000;
};

class M1ServiceRegisterServer {
public:
    virtual ~M1ServiceRegisterServer() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Actual bound listening port (face off / not started = 0)
    virtual std::uint16_t listenPort() const = 0;

    // Rejected-frame count (decode failure / wrong field count; test/ops
    // observation face)
    virtual std::uint64_t rejectedFrames() const = 0;
};

// Factory: POSIX real implementation (link passive endpoint + bare 964 frame
// dispatch -> registry) / Windows null stub (start false = face off, no #if in
// host assembly). When projection_registry is non-null the same face also
// accepts 968 execution-position projections (L115: the same passive endpoint,
// with a handler attached per peer on the World dial-in link; default nullptr =
// face off).
std::unique_ptr<M1ServiceRegisterServer> makeM1ServiceRegisterServer(
    M1ServiceRegisterConfig config, ServiceRegistry* registry,
    PositionProjectionRegistry* projection_registry = nullptr);

} // namespace login
