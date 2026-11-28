#include "gateway/ingress/ingress_fan_in.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace gateway {

namespace {

class IngressFanIn final : public ClientIngressServer {
public:
    IngressFanIn(std::vector<IngressFanInBinding> bindings, std::uint64_t stride)
        : bindings_(std::move(bindings)), stride_(stride) {
        if (bindings_.empty()) {
            throw std::invalid_argument("ingress fan-in needs at least one child");
        }
        // Mutually exclusive id ranges are the precondition for correct
        // send/close routing — any overlap is an assembly rejection.
        for (std::size_t i = 0; i < bindings_.size(); ++i) {
            const std::uint64_t lo = bindings_[i].connectionIdBase + 1;
            const std::uint64_t hi = bindings_[i].connectionIdBase + stride_;
            if (lo > hi) {
                throw std::invalid_argument("ingress fan-in id range overflow");
            }
            for (std::size_t j = i + 1; j < bindings_.size(); ++j) {
                const std::uint64_t other_lo = bindings_[j].connectionIdBase + 1;
                const std::uint64_t other_hi = bindings_[j].connectionIdBase + stride_;
                if (lo <= other_hi && other_lo <= hi) {
                    throw std::invalid_argument(
                        "ingress fan-in id ranges overlap (bases " +
                        std::to_string(bindings_[i].connectionIdBase) + " and " +
                        std::to_string(bindings_[j].connectionIdBase) + ")");
                }
            }
        }
    }

    void start() override {
        std::vector<std::size_t> started;
        try {
            for (std::size_t i = 0; i < bindings_.size(); ++i) {
                bindings_[i].server->start();
                started.push_back(i);
            }
        } catch (...) {
            // Cleanly stop the children already started before rethrowing
            // (leave no half-started seam).
            for (const auto i : started) {
                bindings_[i].server->stop();
            }
            throw;
        }
    }

    void stop() override {
        for (auto& binding : bindings_) {
            binding.server->stop();
        }
    }

    void pump() override {
        // Pump each child ingress before firing events: observer callbacks
        // run on the pump thread and re-entrant send/close goes into the
        // child's handoff queue (drained on the next tick).
        for (auto& binding : bindings_) {
            binding.server->pump();
        }
    }

    std::uint16_t listenPort() const override {
        // The first child ingress's listen port (assembly order is primary-ingress order).
        for (const auto& binding : bindings_) {
            const std::uint16_t port = binding.server->listenPort();
            if (port != 0) {
                return port;
            }
        }
        return 0;
    }

    std::vector<std::uint16_t> listenPorts() const override {
        std::vector<std::uint16_t> ports;
        ports.reserve(bindings_.size());
        for (const auto& binding : bindings_) {
            ports.push_back(binding.server->listenPort());
        }
        return ports;
    }

    void beginDrain() override {
        for (auto& binding : bindings_) {
            binding.server->beginDrain();
        }
    }

    std::size_t activeConnections() const override {
        std::size_t n = 0;
        for (const auto& binding : bindings_) {
            n += binding.server->activeConnections();
        }
        return n;
    }

    std::vector<ConnectionID> connectionIds() const override {
        std::vector<ConnectionID> ids;
        for (const auto& binding : bindings_) {
            const auto child_ids = binding.server->connectionIds();
            ids.insert(ids.end(), child_ids.begin(), child_ids.end());
        }
        return ids;
    }

    void send(ConnectionID connectionId, std::span<const std::uint8_t> payload) override {
        auto* child = route(connectionId);
        if (child != nullptr) {
            child->send(connectionId, payload);
        }
    }

    void close(ConnectionID connectionId, DisconnectReason reason) override {
        auto* child = route(connectionId);
        if (child != nullptr) {
            child->close(connectionId, reason);
        }
    }

    void setObserver(IClientIngressObserver* observer) override {
        // Forward uniformly on the observation surface: each child holds the same pointer (callbacks still fire on its pump thread).
        for (auto& binding : bindings_) {
            binding.server->setObserver(observer);
        }
    }

private:
    ClientIngressServer* route(ConnectionID connectionId) {
        if (connectionId == 0) {
            return nullptr;
        }
        for (auto& binding : bindings_) {
            const std::uint64_t base = binding.connectionIdBase;
            if (connectionId > base && connectionId <= base + stride_) {
                return binding.server.get();
            }
        }
        return nullptr;  // out-of-range id: tolerate late ops (drop on arrival, same as the TCP ingress)
    }

    std::vector<IngressFanInBinding> bindings_;
    std::uint64_t stride_;
};

} // namespace

std::unique_ptr<ClientIngressServer> makeIngressFanIn(
    std::vector<IngressFanInBinding> bindings, std::uint64_t stride) {
    return std::make_unique<IngressFanIn>(std::move(bindings), stride);
}

} // namespace gateway
