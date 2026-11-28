#pragma once

// Gateway M1 egress seam (M1 upper-layer wiring batch 2b-iii): the cell plane
// moves onto an InterServerLink active endpoint -- legacy world frames (five
// intent families) -> contract wire (924-928, keyed by request_id) -> reliable
// send; 929 acknowledgments flow back -> pending correlation map reclaimed
// (timeout sweep).
//
// Threading discipline (same as the cell receiving side, ADR-015(a)): the
// mechanism has zero internal threads -- send/receive, handshake and ack
// reclamation all advance within one host pump(now_ms) tick (the gateway pump
// thread = the acceptNewConnections loop); forwardIntent may be called
// concurrently by the admission thread and the heartbeat thread, returning as
// soon as it enqueues to the mutex-protected inbox; translation and sending
// happen inside the pump tick (the link has a single writer, the pump thread).
//
// Observation-plane contract (same shape as the legacy nng channel's dead
// plane): forward failures, full inbox and untranslatable frames are all
// dropped without blocking the caller, only counted -- the client-visible
// reply plane is unchanged (legacy forwarding never replied to the client).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gateway {

struct M1EgressConfig {
    std::string host = "127.0.0.1";       // WorldApp M1 receiving endpoint address
    std::uint16_t port = 9101;
    std::string route_json;               // contract route table (same source of truth as the cell)
    std::uint64_t ack_timeout_ms = 5000;  // ack timeout: the pending-correlation sweep line
    std::size_t inbox_cap = 4096;         // inbox cap: overflow is dropped (same shape as legacy dead plane)
    std::uint32_t gateway_id = 0;         // this gateway's identity (0 = unconfigured; when 939 carries a
                                          // nonzero mismatch, drop without delivering -- cross-gateway
                                          // misdelivery guard)
    // Transparent retry for rejected intents (final L122 batch, user ruled "retry
    // once transparently inside the gateway"): when World replies 2001
    // "simulation not hosted" (a route-type rejection -- no serviceable cell yet),
    // the gateway transparently resends the same intent once inside the link (no
    // protocol rewrite, no client-visible synchronous surface -- the requester
    // still resolves via timeout). A second rejection / dropped send is terminal
    // failure (failed/dropped counters), no further retries. The retry payload
    // keeps the original route hint (freeze-on-enqueue discipline: routing facts
    // are as of admission time and are not rewritten by a later pump tick --
    // spatial ownership on the World side is the authoritative ruling, the hint
    // is only an out-of-pool fallback).
    bool intent_retry_enabled = true;
    std::uint64_t intent_retry_delay_ms = 500;  // retry delay (gives World/cell a readiness window)
    // D08 #4 redirect limit (final L122 batch): a session receiving 2001
    // consecutively on the same route version counts as a redirect loop -- upon
    // hitting the limit, stop transparent retries and let the host close out with
    // a directory re-resolution. 0 = unlimited (legacy semantics); the counter
    // resets on a new route version or a successful ack.
    std::uint32_t max_redirects_per_route = 2;
};

// Client-frame downlink callback (real P2 downlink; called when a contract 939
// client_deliver arrives): session_id = target client session; gateway_id = the
// gateway id carried back by World (0 = no check; nonzero and different from
// this gateway's identity = drop without delivering); payload = full client wire
// frame (MessageHeader + body), delivered verbatim without interpretation.
// Called on the host pump thread.
using ClientDeliverFn = std::function<void(std::uint64_t session_id,
                                           std::uint32_t gateway_id,
                                           const std::vector<std::uint8_t>& payload)>;

// Route invalidation callback (cache invalidation batch, L122 slice): called
// when World replies 2001 "simulation not hosted" (session_id = the session of
// the rejected intent). The host invalidates the session route cache
// (SessionManager::clearRoute), and the next intent re-resolves via
// ensureRouteSnapshot -- stale cell/space hints are not repeatedly hit due to
// cache residue. Only route-type rejections (2001) trigger it; backpressure
// (2101) / success (0) do not. Called on the host pump thread.
using RouteInvalidateFn = std::function<void(std::uint64_t session_id)>;

class M1Egress {
public:
    virtual ~M1Egress() = default;

    // Assembly (route table load + active endpoint registration). false =
    // route table missing / bad JSON / registration failure -- egress degrades
    // (process startup is not blocked, same contract as P3-4 prescription 1);
    // no connection is established to the peer at startup, the active endpoint
    // reconnects with backoff on its own.
    virtual bool start() { return true; }
    virtual void stop() {}

    // Downlink assembly (set before start): the client delivery outlet for
    // incoming 939 frames.
    virtual void setClientDeliver(ClientDeliverFn fn) { (void)fn; }

    // Route invalidation assembly (set before start): callback for incoming
    // World 2001 "simulation not hosted" replies (see the RouteInvalidateFn
    // comment). Default empty = count only, no invalidation (legacy plane).
    virtual void setRouteInvalidate(RouteInvalidateFn fn) { (void)fn; }

    // One host pump tick: advance the link -> drain the inbox when connected
    // (translate + send) -> sweep timeouts. Unsent frames stay in the bounded
    // inbox; frames sent but unacknowledged are not automatically replayed
    // across World process generations.
    virtual void pump(std::uint64_t now_ms) { (void)now_ms; }

    // Legacy world frame forwarding (see the class comment for threading
    // discipline). false = not forwardable (not one of the five intent families /
    // malformed frame / full inbox / not assembled), message dropped.
    // Route hints (multi-cell batch, 0 = absent): space_id/cell_id from a
    // RouteSnapshot are mapped into the 932 envelope -- the World manager routes
    // simulation input to the current cell by spatial ownership, without a
    // per-frame directory proxy. Default 0 = legacy call surface (single-cell
    // batch) carries none, World falls back to the first ready cell.
    // Owning cell's M1 direct endpoint (L122 gateway->cell direct connection,
    // 0 = absent): when host is nonempty, egress creates/reuses a direct link to
    // that endpoint and delivers the intent straight to the owning cell -- no
    // physical relay through the World manager (the World forwarding plane is
    // retained as a fallback for undeclared endpoints). Endpoint is frozen at
    // admission time (freeze-on-enqueue discipline); when the link is down, the
    // frame waits in the inbox (self-driven reconnect with backoff), no drop and
    // no blocking.
    virtual bool forwardIntent(std::uint64_t session_id,
                               const std::vector<std::uint8_t>& legacy_frame,
                               std::uint64_t space_id = 0,
                               std::uint64_t cell_id = 0,
                               const std::string& cell_host = {},
                               std::uint16_t cell_port = 0) {
        (void)session_id;
        (void)legacy_frame;
        (void)space_id;
        (void)cell_id;
        (void)cell_host;
        (void)cell_port;
        return false;
    }

    // Observation plane
    virtual bool worldConnected() const { return false; }
    virtual std::uint64_t sentIntents() const { return 0; }
    virtual std::uint64_t ackedIntents() const { return 0; }        // 929 code 0
    virtual std::uint64_t failedAcks() const { return 0; }          // 929 code != 0
    virtual std::uint64_t timedOutIntents() const { return 0; }     // reclaimed by the sweep line
    virtual std::uint64_t unforwardableFrames() const { return 0; } // not five-family / malformed / inbox full
    virtual std::uint64_t droppedSends() const { return 0; }        // link rejected (backpressure)
    virtual std::uint64_t retriedIntents() const { return 0; }      // 2001 transparent retries sent
    virtual std::uint64_t redirectLimitHits() const { return 0; }   // D08 #4 limit hit (retries stopped)
    virtual std::uint64_t directCellIntents() const { return 0; }   // L122 direct sends to the owning cell
    virtual std::uint64_t deliveredClients() const { return 0; }    // 939 downlink successfully delivered
    virtual std::uint64_t undeliverableClients() const { return 0; }// 939 malformed / identity mismatch
    // pending correlation ledger (read on the host pump thread only -- outside a
    // pump tick, only the remaining surfaces have atomic counters)
    virtual std::size_t pendingAcks() const { return 0; }
};

// Seam factory: a real POSIX M1 base; Windows falls back to a no-op (the link
// TCP base is out of the M1 batch, forwardIntent is always false -- the call
// surface has no #if).
std::unique_ptr<M1Egress> makeM1Egress(M1EgressConfig config);

} // namespace gateway
