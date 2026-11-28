#pragma once

// Base/World-side service-registration dialer (L123 dialer slice, contracts
// 964/965): the service process actively dials loginServer's service-registration
// acceptance face (m1_service_register_server), sends 964
// service_register_request and receives 965 accounting.
//
// Same seam discipline as cell_register_client (cell->World 960/961): driven by
// the host pump, with no internal threads of its own -- pump() is called from a
// host tick hook; the threading contract is start/stop/pump on the host's single
// thread, state()/set_ready from any thread (guarded by a mutex; the mutex is
// never held across manager_ pump() -- the 965 handler calls back synchronously
// inside pump, so re-locking would deadlock).
//
// Lifecycle (registration is idempotent, resends are harmless): each link kUp
// transition (first connect and reconnect) sends one 964; while up, heartbeat_ms
// periodically resends -- idempotently refreshing login's last-heard
// (registry.registered_at_ms) and doubling as a retry for lost 965 replies.
// Adjudication lives only on the acceptance face: this class records the code
// verbatim (1/2/3/4), does not re-adjudicate, does not retry-storm and does not
// retire itself -- rejection of a stale generation (code 3) is decided by the
// host reading state() (the service has been replaced, this end is no longer
// authoritative).
//
// POSIX real implementation / Windows null stub are closed over by the factory
// (start false = no registration), so consumers are not polluted with #if.

#include "login/service_registry.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace login {

struct M1ServiceRegisterClientConfig {
    // login service-registration acceptance address; empty host / port 0 = no
    // registration (default single-server form).
    std::string login_host;
    std::uint16_t login_port = 0;
    // Logical identity (964): kind is limited to kServiceKindBase /
    // kServiceKindWorld (the acceptance face rejects unknown values);
    // logical_id = Base zone id / World id (0 = misconfiguration, surfaced as a
    // rejection).
    std::int32_t service_kind = kServiceKindBase;
    std::uint64_t logical_id = 0;
    // Process incarnation (0 = self-minted: steady-clock milliseconds at
    // construction -- CLOCK_MONOTONIC is monotonic per machine, always advances
    // across restarts, which is what makes "a stale incarnation cannot override
    // a newer one" hold; cross-machine deployments must configure this
    // explicitly).
    std::uint64_t incarnation = 0;
    // Self-reported management/service-plane address (964 host/port; recorded
    // by the acceptance face, never dialed back).
    std::string advertise_host;
    std::uint16_t advertise_port = 0;
    // Legacy compatibility fact projection (recorded, not adjudicated -- same
    // contract on the acceptance face).
    std::int64_t compat = 0;
    // Contract route-table JSON (empty path = misconfiguration surfaces; no
    // implicit fallback).
    std::string route_json;
    // Periodic heartbeat interval in milliseconds: while the link is up, one
    // 964 is resent per interval. 0 = off (only a single send on the kUp
    // transition -- registration is idempotent, resends are harmless).
    std::uint64_t heartbeat_ms = 5000;
    // Link self-reported name (replies are routed by name; empty = self-minted
    // "svc-<kind>-<logical_id>").
    std::string self_name;
};

// Registration ledger snapshot (written in pump context, read cross-thread by
// the host/tests -- mutex guarded).
struct M1ServiceRegisterState {
    bool sent = false;     // at least one 964 has been sent
    bool replied = false;  // at least one 965 has been received
    bool accepted = false; // most recent reply was accepted
    std::int32_t code = 0;  // most recent verdict code (recorded verbatim from
                           // the acceptance face)
    std::int32_t service_kind = 0;  // echoed confirmed identity
    std::uint64_t logical_id = 0;
    std::string detail;    // acceptance-face reply detail
    std::uint64_t attempts = 0;  // 964 sends (kUp transitions + heartbeats)
    std::uint64_t replies = 0;   // 965 replies received
};

class M1ServiceRegisterClient {
public:
    virtual ~M1ServiceRegisterClient() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;

    // Host pump: advances the link + sends 964 on kUp transitions/heartbeats +
    // accounts for 965 (the handler calls back synchronously within this call).
    virtual void pump(std::uint64_t now_ms) = 0;

    virtual bool linkUp() const = 0;
    virtual M1ServiceRegisterState state() const = 0;

    // Readiness-face change report: takes effect as soon as set, carried by the
    // next send (kUp transition or heartbeat tick); it does not disturb the
    // cadence -- in the registration discipline readiness is not a new event but
    // a self-reported field.
    virtual void set_ready(bool ready) = 0;
};

// Factory: POSIX real implementation / Windows null stub (start false = no
// registration).
std::unique_ptr<M1ServiceRegisterClient> makeM1ServiceRegisterClient(
    M1ServiceRegisterClientConfig config);

} // namespace login
