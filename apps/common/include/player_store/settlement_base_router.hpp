#pragma once

// D12 per-Base settlement routing (partial-success slice across multiple Bases in one zone): the cell's
// settlement side resolves each player's owning Base endpoint (the base_host/base_port returned by the 917/918
// directory resolution surface -- the actually dialed login endpoint follows the landing), then dials 958 per
// player to deliver the score. Directory not configured / resolution failed / endpoint undeclared = the
// single-Base backstop (zero regression to current semantics).
//
// Routing surface (header-only direct-compile idiom, same as store_dial.hpp):
//   - player -> endpoint cache: endpoints explicitly given by the directory enter the cache (including those
//     that equal the backstop endpoint -- an explicit directory attribution is a fact, not treated differently
//     for coincidentally being the backstop); a hit skips re-resolution. Failures clear the entry -- both
//     transport failures (no reply / malformed reply) and business-level mismatches (accepted=false, e.g. the
//     anchor has migrated away) clear it: the next re-resolution fetches a fresh endpoint (pending retries
//     self-heal). The backstop landing used when directory resolution fails or the endpoint is undeclared does
//     not enter the cache -- a missing directory side is not treated as player attribution.
//   - endpoint -> StoreDial lazy wiring: one dial per endpoint (multiple LinkManager instances in the same
//     process do not interfere); a transport failure tears the dial down along with the entry (the next call
//     dials a fresh link, no dead links left behind). The backstop endpoint reuses the host's borrowed dial
//     (config.default_dial = baseBusinessDial_, no duplicate dial to the same endpoint).
//   - waitUp before the first call (RpcClient::call_async fails unless the link is kUp -- calling right after
//     lazy wiring would produce a spurious failure; waitUp has a built-in bounded 3s timeout).
//
// Threading discipline: send is only called in the settlement phase of the kernel thread (the same exclusive
// domain as businessSeq_), with no locks.

#include "player_store/business_wire.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#if APOLLO_NET_LINK_HAS_JSON

namespace player_store {

class SettlementBaseRouter {
public:
    struct Config {
        std::string route_json;
        std::string self_name = "world";
        // Single-Base backstop endpoint (same source as the host's baseBusiness config; port 0 = surface
        // closed -- send always fails and the entry stays pending).
        std::string default_host;
        std::uint16_t default_port = 0;
        // Borrowed dial for the backstop endpoint (the host's baseBusinessDial_; null = the backstop endpoint
        // wires itself up).
        StoreDial* default_dial = nullptr;
        // Directory resolution surface (917/918; port 0 = do not resolve -- always go to the single-Base
        // backstop).
        std::string directory_host;
        std::uint16_t directory_port = 0;
    };

    explicit SettlementBaseRouter(Config config) : config_(std::move(config)) {}

    ~SettlementBaseRouter() {
        for (auto& entry : dials_) {
            entry.second->shutdown();
        }
    }

    SettlementBaseRouter(const SettlementBaseRouter&) = delete;
    SettlementBaseRouter& operator=(const SettlementBaseRouter&) = delete;

    struct Endpoint {
        std::string host;
        std::uint16_t port = 0;

        bool operator==(const Endpoint&) const noexcept = default;
        bool operator!=(const Endpoint&) const noexcept = default;
        [[nodiscard]] bool declared() const noexcept {
            return port != 0 && !host.empty();
        }
    };

    // Settlement posting: resolve the owning Base per player (918 base_host/base_port; undeclared =
    // single-Base backstop), dial 958 and deliver the score. Returns whether Base accepted (accepted) --
    // transport unreachable / malformed reply / acceptance refused = false (the caller keeps the entry
    // pending).
    bool send(std::uint64_t player_id, const business::ScoreCreditRequest& request) {
        Endpoint ep;
        if (!cached_endpoint(player_id, ep)) {
            ep = resolve_via_directory(player_id);
            if (!ep.declared()) {
                ep = default_endpoint();  // undeclared: backstop (not persisted -- directory absence is not treated as attribution)
            } else {
                remember(player_id, ep);  // explicit directory endpoint: cached (even if it equals the backstop)
            }
        }
        auto* dial = dial_for(ep);
        if (dial == nullptr) {
            forget(player_id);  // even the backstop is closed: the entry is not left poisoned
            return false;
        }
        const auto reply = dial->call(business::encodeFrame(request));
        business::ScoreCreditReply rep;
        apollo::protocol::SessionID sid = 0;
        if (!reply || !business::decodeFrame(*reply, rep, sid)) {
            // Transport-domain failure: clear cache + tear down the dial -- the refill retry re-resolves
            // (fresh endpoint after migration)
            forget(player_id);
            drop_dial(ep);
            return false;
        }
        if (!rep.accepted) {
            // Business-level mismatch (anchor migrated away / offline / migrating): clear the cache -- the
            // pending retry re-resolves (the real endpoint has already been updated with the directory row),
            // no stale endpoint kept
            forget(player_id);
            return false;
        }
        return true;
    }

    // Observers (for tests): directory resolution count / cache hit count.
    std::uint64_t resolve_count() const { return resolve_count_; }
    std::uint64_t cache_hit_count() const { return cache_hit_count_; }

private:
    Endpoint default_endpoint() const { return Endpoint{config_.default_host, config_.default_port}; }

    bool cached_endpoint(std::uint64_t player_id, Endpoint& out) {
        const auto it = endpoints_.find(player_id);
        if (it == endpoints_.end()) {
            return false;
        }
        out = it->second;
        ++cache_hit_count_;
        return true;
    }

    void remember(std::uint64_t player_id, const Endpoint& ep) {
        endpoints_[player_id] = ep;
    }

    void forget(std::uint64_t player_id) { endpoints_.erase(player_id); }

    // Directory resolution (917 query -> 918 reply carrying base_host/base_port). Directory not configured /
    // resolution failed / endpoint undeclared = return an undeclared endpoint (the caller falls back to the
    // backstop). The resolution dial is long-lived (link breaks are reconnected by the pump's self-healing);
    // waitUp before the first call (calling right after lazy wiring would produce a spurious failure --
    // call_async fails unless the link is kUp); a disconnect after the first success = fast failure
    // (self-healing on the retry/refill path, without dragging out a 3s wait window on every call).
    Endpoint resolve_via_directory(std::uint64_t player_id) {
        ++resolve_count_;
        if (config_.directory_port == 0) {
            return {};
        }
        if (directory_dial_ == nullptr) {
            directory_dial_ = std::make_unique<StoreDial>(
                config_.route_json, config_.self_name, "directory",
                config_.directory_host, config_.directory_port);
        }
        if (!directory_dial_->ready()) {
            return {};
        }
        if (!directory_up_seen_) {
            if (!directory_dial_->waitUp()) {
                return {};
            }
            directory_up_seen_ = true;
        } else if (!directory_dial_->peerUp()) {
            return {};
        }
        protocol::PlayerResolveRouteRequest req;
        req.playerId = player_id;
        const auto reply = directory_dial_->call(
            apollo::protocol::MessageCodec::encode(req));
        if (!reply) {
            return {};
        }
        const auto header = apollo::protocol::MessageCodec::parseHeader(*reply);
        if (static_cast<apollo::protocol::MessageType>(header.type) !=
            apollo::protocol::MessageType::PLAYER_RESOLVE_ROUTE_RESPONSE) {
            return {};
        }
        const std::vector<std::uint8_t> body(reply->begin() +
                                                 sizeof(apollo::protocol::MessageHeader),
                                             reply->end());
        apollo::protocol::PlayerResolveRouteResponse response;
        try {
            apollo::protocol::MessageCodec::decodeBody(body, response);
        } catch (const std::exception&) {
            return {};
        }
        if (!response.success) {
            return {};
        }
        return Endpoint{response.baseHost, static_cast<std::uint16_t>(response.basePort)};
    }

    StoreDial* dial_for(const Endpoint& ep) {
        if (!ep.declared()) {
            return nullptr;
        }
        if (ep == default_endpoint() && config_.default_dial != nullptr) {
            return config_.default_dial;
        }
        const std::string key = ep.host + ":" + std::to_string(ep.port);
        const auto it = dials_.find(key);
        if (it != dials_.end()) {
            return it->second.get();
        }
        auto dial = std::make_unique<StoreDial>(config_.route_json, config_.self_name,
                                                "base", ep.host, ep.port);
        if (!dial->ready() || !dial->waitUp()) {
            return nullptr;  // wiring/first dial failed: no half-dial left behind (wired again next time)
        }
        dials_[key] = std::move(dial);
        return dials_[key].get();
    }

    void drop_dial(const Endpoint& ep) {
        const std::string key = ep.host + ":" + std::to_string(ep.port);
        const auto it = dials_.find(key);
        if (it == dials_.end()) {
            return;  // the borrowed dial belongs to its owner, not torn down here
        }
        it->second->shutdown();
        dials_.erase(it);
    }

    Config config_;
    std::unordered_map<std::uint64_t, Endpoint> endpoints_;
    std::unordered_map<std::string, std::unique_ptr<StoreDial>> dials_;
    std::unique_ptr<StoreDial> directory_dial_;
    bool directory_up_seen_ = false;
    std::uint64_t resolve_count_ = 0;
    std::uint64_t cache_hit_count_ = 0;
};

} // namespace player_store

#endif // APOLLO_NET_LINK_HAS_JSON
