#include "world_app/world_app.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/script/module_rollout.hpp"
#include "apollo/script/script_runtime.hpp"
#include <algorithm>
#include <chrono>
// POSIX journal fsync (batch A decision, closed out)
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <unistd.h>
#include <stdexcept>
#include <vector>
#include "world_app_detail.hpp"

namespace world_app {

namespace detail {

// Single definition of the library-surface log outlet (shared by the world_app
// split units -- declared in the detail header; the cat=world_app search key
// stays unchanged)
apollo::core::log::Logger& world_log() {
    return *apollo::core::log::global_log_manager().createLogger("world_app");
}
} // namespace detail

namespace {

// Library-surface log outlet (single definition in detail; this TU forwards --
// definition lives in world_app.cpp)
apollo::core::log::Logger& worldLog() {
    return detail::world_log();
}

class PersistentVolumeLock {
public:
    static bool acquire(const std::string& journal_path) {
        const std::string path = journal_path + ".lock";
        std::ifstream existing(path);
        if (existing) {
            std::string owner_line;
            std::getline(existing, owner_line);
            const auto sep = owner_line.find(':');
            const bool mine = owner_line.rfind(std::to_string(::getpid()) + ":", 0) == 0;
            if (sep != std::string::npos && pid_alive(owner_line.substr(0, sep))) {
                throw std::runtime_error("world journal volume is locked by live pid "
                                         + owner_line.substr(0, sep) + " at " + path);
            }
            if (sep == std::string::npos) {
                worldLog().warning(
                    "breaking malformed world journal volume lock at " + path);
            } else if (!pid_alive(owner_line.substr(0, sep))) {
                worldLog().warning(
                    "breaking stale world journal volume lock at " + path
                    + " stale_pid=" + owner_line.substr(0, sep));
            }
        }
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            throw std::runtime_error("failed to open world journal volume lock at "
                                     + path);
        }
        out << ::getpid() << ':' << started_at() << '\n';
        out.flush();
        if (!out) {
            throw std::runtime_error("failed to write world journal volume lock at "
                                     + path);
        }
        return true;
    }

private:
    static std::string started_at() {
        const auto now = std::chrono::system_clock::now();
        const auto seconds = std::chrono::system_clock::to_time_t(now);
        std::tm utc{};
        gmtime_r(&seconds, &utc);
        char buffer[32]{};
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
        return buffer;
    }

    static bool pid_alive(const std::string& pid_text) {
        char* end = nullptr;
        const long pid = std::strtol(pid_text.c_str(), &end, 10);
        return end != pid_text.c_str() && *end == '\0' && pid > 0
               && ::kill(static_cast<pid_t>(pid), 0) == 0;
    }

};
} // namespace

//==============================================================================
// WorldApp lifecycle (manager role shell: M1 transport endpoint assembly plus
// manager pump start/stop)
//==============================================================================

WorldApp::WorldApp(const WorldAppConfig& config)
    : config_(config) {
    squadCapacityView_.owner = this;
    if (config_.bootAtMs == 0) {
        config_.bootAtMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
}

WorldApp::~WorldApp() {
    stop();
}

void WorldApp::start() {
    if (isRunning()) return;
    running_ = true;

    if (!config_.worldJournalPath.empty()) {
        volumeLocked_ = PersistentVolumeLock::acquire(config_.worldJournalPath);
    }
    // Management journal load (L101 management journal slice -> batch A journal
    // v2): before the gate opens -- the acceptance face is not up and there are
    // no concurrent writers (corrupt lines explicitly refuse startup, see
    // loadWorldJournal; the B-row mint epoch is recorded before opening the
    // acceptance face -- this call precedes makeM1LinkServer assembly)
    loadWorldJournal();

    // net M1 receiving end (2b-ii; since 2b-iii the sole acceptance entry of
    // WorldApp -- the legacy RepSocket is retired): assembly of the passive
    // InterServerLink endpoint (build the object first without listening -- the
    // manager pump holds a reference to it while in place; bind/listen happens
    // after the pump starts)
    m1Link_ = makeM1LinkServer(
        M1LinkConfig{config_.host, config_.m1Port, config_.m1RouteJson,
                     config_.m1AuthorityEpoch, config_.squadValidationBasePeer},
        [this](IntentEnvelope /*intent*/) {
            // A held reply for successful forwarding comes back from the
            // registered cell; on failure / no cell, the raw callback replies
            // 2001 (this spot only carries the acceptance count, no duplicate
            // reply).
        },
        [this](const std::vector<std::uint8_t>& payload) {
            // Slice 2 intent-family forwarding (multi-cell batch): the raw 932
            // envelope is forwarded back over the registered cell connection by
            // routing hint (space_id -> authoritative space-owning cell; the
            // cell_id hint is next; no hint falls back to the first ready cell),
            // not one directory-proxy hop per message; empty target / send
            // failure = ADR-017 immediate reply (2001), never silently dropped
            // (the gateway pending-reply timeout face no longer re-sends).
            std::uint64_t hint_space = 0;
            std::uint64_t hint_cell = 0;
            decodeEnvelopeRoutingHints(payload, hint_space, hint_cell);
            const auto cell_peer = routeIntentPeer(hint_space, hint_cell);
            if (!cell_peer.empty() && m1Link_) {
                (void)m1Link_->sendCellIntentRaw(cell_peer, payload);
                return;
            }
            IntentEnvelope intent;
            if (decodeEnvelopeIntent(payload, intent) && intent.request_id != 0
                && m1Link_) {
                m1Link_->sendIntentAck(intent.request_id, kIntentAckInternal,
                                       "simulation not hosted");
            }
        },
        [this](const std::string& peer, const DebugEvalRequest& request) {
            onM1DebugEval(peer, request);
        },
        [this](const std::string& peer, const ModuleRolloutRequest& request) {
            onM1ModuleRollout(peer, request);
        },
        [this](const std::string& peer, const WorldDrainRequest& request) {
            onM1WorldDrain(peer, request);
        },
        [this](const std::string& peer, const CellRegisterRequest& request) {
            onCellRegister(peer, request);
        },
        [this](const std::string& peer, const CellRetireRequest& request) {
            onCellRetire(peer, request);
        },
        [this](const std::string& peer, const CellSpaceReport& report) {
            onCellSpaceReport(peer, report);
        },
        [this](const std::string& peer, const CellSpaceReclaimDone& done) {
            onCellSpaceReclaimDone(peer, done);
        },
        [this](const std::string& peer, const SpaceCreateRequest& request) {
            onSpaceCreate(peer, request);
        },
        [this](const std::string& peer, const CellEvalResult& result) {
            onCellEvalResult(peer, result);
        },
        [this](const std::string& peer, const CellRolloutReply& reply) {
            onCellRolloutReply(peer, reply);
        },
        [this](const std::string& peer, const CellDrainReply& reply) {
            onCellDrainReply(peer, reply);
        },
        [this](const std::string& peer, const CellIntentAck& ack) {
            onCellIntentAck(peer, ack);
        },
        [this](const std::string& peer, const SquadCapacityRequest& request) {
            onSquadCapacityRequest(peer, request);
        });
    // Link-down suspect marking wiring (L101 link-down suspect slice):
    // on_peer_down fires in the M1 pump context (manager pump thread) -- the
    // registry's single-writer context, so the table is edited directly.
    m1Link_->on_peer_down([this](const std::string& peer) { onPeerLinkDown(peer); });

    // After listening: a bind failure surfaces per the contract; roll back and rethrow
    if (!m1Link_->start()) {
        m1Link_->stop();
        m1Link_.reset();
        running_ = false;
        throw std::runtime_error("failed to start WorldApp M1 link endpoint (route table load or bind failed)");
    }

    // Manager shell pump thread: M1 transport pump + manager advancement.
    managerThread_ = std::thread([this] {
        const auto tick = std::chrono::milliseconds(10);
        while (running_) {
            const auto now_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            if (m1Link_) m1Link_->pump(now_ms);
            if (managerPreTick_) managerPreTick_(now_ms);
            driveCellRegistry();
            squadLedger_.sweep_expired(now_ms);  // D11 batch 2: whole-batch reclaim on expiry
            std::this_thread::sleep_for(tick);
        }
    });

    worldLog().info("WorldApp M1 link listening on " + config_.host + ":"
                + std::to_string(m1Link_->listenPort()));
}

void WorldApp::stop() {
    // Shutdown: stop the manager pump thread (join) -> stop the M1 endpoint
    running_ = false;
    if (managerThread_.joinable()) {
        managerThread_.join();
    }

    if (m1Link_) {
        m1Link_->stop();
        m1Link_.reset();
    }
    if (volumeLocked_ && !config_.worldJournalPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(config_.worldJournalPath + ".lock", ec);
    }
    volumeLocked_ = false;
}

} // namespace world_app
