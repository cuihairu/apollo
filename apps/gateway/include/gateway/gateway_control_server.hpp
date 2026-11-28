#pragma once

// Gateway drain control admission face (P4 drain batch; contract 954/955): an
// ops control-plane uplink — when the Gateway is updated, the old instance
// stops accepting new connections and serves existing connections until they
// drain naturally or until an explicit deadline
// (session-and-online-directory §2, gateway-topology-survey §2).
//
// Seam discipline same as the world M1 receiver (host-pump driven, the
// mechanism spawns zero internal threads): the pump runs on the same thread as
// the Gateway client ingress pump (the acceptNewConnections loop), and the
// on_request callback fires inside this call — the drain state machine is
// therefore single-threaded and exclusive, no lock. The POSIX real
// implementation / the Windows fallback null stub are closed out by the
// factory (the link TCP base does not enter the M1 batch, same contract as the
// ingress face).
//
// Admission-face discipline: 954 is admitted as a bare frame (same shape as
// 952 — the control-orchestration family does not use the 932 envelope); the
// 955 reply is written back inline as kReliable (synchronously at the
// admission point, no delayed face).

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace gateway {

// Raw drain state machine values (contract of the 955 state field)
inline constexpr std::int32_t kDrainServing = 0;   // serving normally (not draining)
inline constexpr std::int32_t kDrainDraining = 1;  // listener closed, existing connections still served
inline constexpr std::int32_t kDrainDrained = 2;   // terminal: connections drained to zero or deadline forced close

// 954 gateway_drain_request unpack face
struct DrainControlRequest {
    std::uint64_t request_id = 0;
    std::int32_t op = 0;  // 1=begin 2=status
    std::uint64_t deadline_s = 0;  // drain deadline (seconds; 0 = drain naturally with no deadline)
};

// 955 gateway_drain_reply render face (host state snapshot; when ok=0, detail carries the rejection reason)
struct DrainStatus {
    bool ok = true;
    std::int32_t state = kDrainServing;
    std::size_t active_connections = 0;
    std::string detail;
};

class GatewayControlServer {
public:
    virtual ~GatewayControlServer() = default;

    // Assemble + listen (passive bind/listen); false on failure — the assembly
    // error becomes visible and the host degrades as its close-out path
    // (warning + ops unreachable; client service unaffected).
    // The default implementation = the Windows null stub (start true / pump
    // idles / port 0 — same contract as the WorldApp M1 seam default
    // implementation), so the host assembly face needs no #if.
    virtual bool start() { return true; }

    // Shutdown (listener and links close with the manager's destructor).
    virtual void stop() {}

    // One host-pump tick (accept / link rx-tx). The on_request callback fires inside this call.
    virtual void pump(std::uint64_t now_ms) { (void)now_ms; }

    // Actual listening port (a kernel-assigned port 0 is read back here; the null stub is always 0).
    virtual std::uint16_t listenPort() const { return 0; }
};

struct GatewayControlConfig {
    std::string host = "0.0.0.0";
    std::uint16_t port = 9106;  // 0 = kernel-assigned (query listenPort for the actual port)
    // Contract route table JSON (a generated artifact): the source of truth for
    // the dispatcher whitelist + handshake route_version.
    // Empty path = assembly failure (start false).
    std::string route_json;
    std::string self_name = "gateway";  // this process's M1 handshake identity (unique across gateway processes)
};

// Factory: on_request is invoked synchronously on the pump thread (the host =
// the GatewayServer pump thread); the return value is rendered back inline as 955.
std::unique_ptr<GatewayControlServer> makeGatewayControlServer(
    GatewayControlConfig config,
    std::function<DrainStatus(const DrainControlRequest&)> on_request);

} // namespace gateway
