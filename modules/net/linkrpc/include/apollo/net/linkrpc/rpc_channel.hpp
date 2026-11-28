#pragma once

// Link RPC correlation primitives (P4-4 batch 0: the nng migration base).
//
// modules/net/rpc and protocol::RpcClient/RepSocket are the legacy nng stack
// (stub transport; the survey batch concluded all five consumer faces are
// dead), and this layer is the minimal request/response correlation piece on
// top of link M1: contract 940/941 correlation envelopes + corr_id
// correlation + a synchronous wait bridge. The payload is opaque — body =
// the full MessageCodec frame bytes (header+body); business semantics belong
// to each process's handler (login admission, manager control plane, etc.),
// and this layer does not interpret business fields.
//
// Thread discipline: response arrival and request acceptance both call back
// on the host pump thread — handlers must not block. wait()/call() block on
// the response and must not be called on the pump thread (self-wait,
// self-deliver = deadlock). Single-threaded tests and pump-integrated hosts
// go fully deterministic via call_async + poll.
//
// Reliability semantics: both requests and responses use kReliable (queue on
// disconnect, catch-up delivery on reconnect, seq dedup); but call_async only
// accepts while the link is kUp (disconnected = immediate failure, the caller
// degrades — a queued request would only reach the wire after reconnect, by
// which point the synchronous waiter has long timed out: pure waste).
// Response sending ignores link state (kDown queues for catch-up delivery).
// A late response (the waiter already timed out and removed the entry) =
// dropped + counted.

#include "apollo/net/link/interserver_link.hpp"
#include "apollo/net/wire/contract_wire.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace apollo::net::linkrpc {

// Contract correlation envelope ids (cast from generated header enum values —
// follows contract changes automatically).
constexpr std::uint16_t kRpcRequestMsg =
    static_cast<std::uint16_t>(apollo::contract::gen::MsgId::rpc_request);
constexpr std::uint16_t kRpcResponseMsg =
    static_cast<std::uint16_t>(apollo::contract::gen::MsgId::rpc_response);

// Request handler: argument = the request body (the envelope Bytes field
// verbatim); return = the response body (echoed back verbatim, may be empty).
// Invoked on the pump thread — must not block.
using RpcHandler = std::function<std::vector<std::uint8_t>(const std::uint8_t* body,
                                                           std::size_t size)>;

// Server receive face: rpc_request → handler → rpc_response (echoed back
// with the same corr_id). install is called inside peer_listener (fan-out,
// one installation per peer, same pattern as logger serve); this object must
// outlive the peer's dispatch period.
class RpcServer {
public:
    struct Stats {
        std::uint64_t requests = 0;        // Requests accepted and answered
        std::uint64_t decode_failures = 0; // Envelope codec failures (field-level invalidity)
    };

    // Mount the rpc_request handler on the peer dispatcher (remounting the
    // same id = replacement).
    void install(apollo::net::link::InterServerLink& peer, RpcHandler handler);
    const Stats& stats() const { return stats_; }

private:
    void on_request(apollo::net::link::InterServerLink& peer, const std::uint8_t* data,
                    std::size_t size);

    RpcHandler handler_;
    Stats stats_;  // Single writer on the pump thread (inside the handler chain); same contract as kernel Stats
};

// Client correlation face: monotonically allocated corr_ids (0 reserved as
// the failure sentinel) + pending table + wait bridge. This object must
// outlive the peer's dispatch period (destruction detaches the response
// handler; orderly shutdown is the host's responsibility — stop the pump
// before destroying the client).
class RpcClient {
public:
    struct Stats {
        std::uint64_t responses = 0;       // Responses arrived (including late ones)
        std::uint64_t late_replies = 0;    // Late (no waiter/duplicate) replies dropped
        std::uint64_t decode_failures = 0; // Response envelope decode failures
    };

    explicit RpcClient(apollo::net::link::InterServerLink& peer);
    ~RpcClient();

    RpcClient(const RpcClient&) = delete;
    RpcClient& operator=(const RpcClient&) = delete;

    // Non-blocking initiation. Returns the correlation id (0 = failure: link
    // not kUp / rejected by backpressure / encoding failed).
    std::uint64_t call_async(const std::vector<std::uint8_t>& body);

    // Non-blocking poll: response arrived = take it (remove the table entry);
    // not arrived = nullopt (entry retained).
    std::optional<std::vector<std::uint8_t>> poll(std::uint64_t corr_id);

    // Blocking wait (forbidden on the pump thread): timeout = remove the table
    // entry (subsequent late responses are dropped + counted).
    std::optional<std::vector<std::uint8_t>> wait(std::uint64_t corr_id,
                                                  std::chrono::milliseconds timeout);

    // Convenience wrapper: initiate + wait (the simplest synchronous entry
    // point until coroutines arrive).
    std::optional<std::vector<std::uint8_t>> call(const std::vector<std::uint8_t>& body,
                                                  std::chrono::milliseconds timeout);

    // Pump-thread response observation. Must not block.
    void setResponseObserver(
        std::function<void(std::uint64_t,
                           const std::optional<std::vector<std::uint8_t>>&)> fn) {
        responseObserver_ = std::move(fn);
    }

    const Stats& stats() const { return stats_; }

private:
    void on_response(const std::uint8_t* data, std::size_t size);

    apollo::net::link::InterServerLink& peer_;
    std::mutex mutex_;
    std::condition_variable cv_;
    // corr → response body (nullopt = not arrived). std::map iterators stay
    // stable across insertion/removal of other entries.
    std::map<std::uint64_t, std::optional<std::vector<std::uint8_t>>> pending_;
    std::uint64_t next_corr_ = 1;  // guarded by mutex_
    Stats stats_;                  // single writer on the pump thread (inside the response chain)
    std::function<void(std::uint64_t,
                       const std::optional<std::vector<std::uint8_t>>&)> responseObserver_;
};

}  // namespace apollo::net::linkrpc
