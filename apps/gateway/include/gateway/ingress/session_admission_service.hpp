#pragma once

#include "gateway/session_manager.hpp"

#include <memory>
#include <string>

namespace gateway {

struct AdmissionRequest {
    SessionID sessionId{0};
    PlayerID playerId{0};
    std::string loginTicket;
};

struct AdmissionResult {
    bool accepted{false};
    std::string rejectReason;
};

class SessionAdmissionService {
public:
    virtual ~SessionAdmissionService() = default;

    virtual AdmissionResult admit(const AdmissionRequest& request) = 0;

    // Close-out surface (an implementation with its own pump thread must be
    // stopped before being torn down -- the host stop ordering guarantees
    // in-flight admits close out first); default no-op (the degenerate
    // implementation has no lifecycle).
    virtual void shutdown() {}
};

// Degenerate tolerance plane (P4-4 batch 5: the non-M1 wiring face after the
// nng stub admission retired): only empty tickets are rejected, non-empty
// tickets pass -- same seam as the stub era (stub transport always threw ->
// caught and tolerated), admit stays tolerant until the ingress main line is
// fully wired (P3-2 close out).
std::unique_ptr<SessionAdmissionService> makeDefaultSessionAdmissionService();

// Link M1 admission plane (P4-4 batch 1): an active endpoint dials the login
// admission plane with the linkrpc correlation primitive. The factory assembles
// (returns a ready service whose plane is already up); null = assembly missing
// (route table absent / Windows), the caller falls back to the degenerate
// tolerance plane.
// self_name defaults to "gateway" (single-gateway batch default plane); in the
// multi-gateway batch the host derives it from the process identity
// (gateway_self_name(gatewayId)) and passes it in -- the peer side keys slots
// by name, so duplicate names evict each other.
std::unique_ptr<SessionAdmissionService> makeLinkSessionAdmissionService(
    const std::string& host, std::uint16_t port, const std::string& route_json,
    std::string self_name = "gateway"
);

} // namespace gateway
