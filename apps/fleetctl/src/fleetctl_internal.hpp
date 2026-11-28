// fleetctl split shared inner face (LAY-005): aliases / constants / Options /
// ControlDial and the subcommand entry declarations. Implementation units —
// main.cpp (entry and usage parsing) / rpc_cmds
// (assign/resolve/migrate/eval) / module / drain / retire.
#pragma once

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/linkrpc/rpc_channel.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/protocol/messages.hpp"
#include "player_store/migration_wire.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>

namespace fleetctl {

// Aliases live inside the namespace — ::link is a POSIX syscall function and
// a global alias of the same name would collide (m1_base_client aliases
// within the login domain for the same reason).
namespace link = apollo::net::link;
namespace protocol = apollo::protocol;
namespace migration = player_store::migration;
namespace wire = apollo::net::wire;
using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

using namespace std::chrono_literals;
inline constexpr auto kPumpTick = 10ms;    // self-pump tick (same as m1_base_client)
inline constexpr auto kUpTimeout = 5000ms; // upper bound waiting for link kUp
inline constexpr auto kRpcTimeout = 3000ms;

using Clock = std::chrono::steady_clock;

struct Options {
    std::string command;              // assign / resolve / migrate / eval
    std::string host = "127.0.0.1";
    std::uint16_t port = 9105;        // dev fleet baseappmgr M1 control (dev_fleet layout)
    protocol::PlayerID player_id = 0;
    std::uint32_t world_id = 1;
    std::uint64_t map_id = 1;
    std::uint64_t instance_id = 0;
    std::uint64_t space_id = 0;
    std::uint64_t route_version = 1;
    // D12 per-Base settlement routing: the owning Base's M1 endpoint rides
    // along with the landing row (915/918 bearer domain; the directory only
    // carries, never adjudicates; the cell settlement face dials 958
    // per player based on it). Empty/0 = not declared.
    std::string base_host;
    std::uint16_t base_port = 0;
    // migrate face (P0-2 route-2 orchestration command; source/target zone
    // M1 addresses + landing zone)
    std::string source_host = "127.0.0.1";
    std::uint16_t source_port = 0;
    std::string target_host = "127.0.0.1";
    std::uint16_t target_port = 0;
    std::uint32_t target_zone_id = 0;
    // eval face (§7.1 attach transport; target peer self-reported name +
    // target scene + Lua source)
    std::string peer;                 // empty = per-command default (eval/module→world, rest→baseappmgr)
    std::uint64_t scene_id = 0;       // 0 = default scene
    std::string source;               // Lua source (expression first, statement fallback)
    // module face (P4 code-update only; cross-World module orchestration):
    // target set + canary subset + module source (--source inline or
    // --source-file file)
    std::vector<std::string> targets;     // H:P list (full targets)
    std::vector<std::string> canaries;    // H:P list (canary subset; empty = first target)
    std::string module_name;
    std::uint64_t module_version = 0;
    std::string module_deps;              // comma-separated dependency names
    std::string source_file;              // module source file (takes precedence over --source)
    std::uint64_t observe_ticks = 100;    // world-side canary observation window (in ticks)
    std::uint64_t fault_threshold = 0;    // fault cap within the window (over threshold fails early)
    std::uint32_t rollout_timeout_s = 60; // per-target final-state poll cap (seconds)
    // drain face (P4 drain batch): begin deadline (0 = no deadline, drain
    // naturally; final-state polling reuses --timeout)
    std::uint64_t drain_deadline_s = 0;
    // retire face (L104 scale-down management command face, world contract
    // 963/966): target cell id + --cancel walks the cancel semantics
    std::uint64_t cell_id = 0;
    bool retire_cancel = false;
};

inline std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count());
}

// One-shot dial session: assemble (route table/whitelist/client fully wired
// before kUp — the rpc_channel discipline) → self-pump → wait kUp → call →
// tear down (stop the pump first, then dismantle). The peer name is
// parameterized (shared by the baseappmgr control face and the World debug
// face); the contract raw-frame face (944/945 family) coexists with the rpc
// face — eval receipts arrive one tick later, captured by the handler and
// settled by main-thread polling.
class ControlDial {
public:
    ControlDial(const std::string& route_json, const std::string& peer_name,
                const std::string& host, std::uint16_t port)
        : peer_name_(peer_name) {
        route_table_ = std::make_unique<link::RouteTable>();
#if APOLLO_NET_LINK_HAS_JSON
        std::ifstream in(route_json, std::ios::binary);
        std::ostringstream buffer;
        if (!in || !link::load_route_table_json(
                       (buffer << in.rdbuf(), buffer.str()), *route_table_)) {
            route_table_.reset();
            return;  // assembly errors become visible: ready() false, no implicit fallback
        }
#else
        (void)route_json;
        route_table_.reset();
        return;
#endif

        link::LinkManagerConfig mc;
        mc.self_name = "fleetctl";  // the dialer joins the peer table under its self-name (fan-out naming)
        mc.route_version = link::route_version_from_hash(route_table_->schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
        manager_ = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = peer_name_;  // peer G-1 component name (handshake identity = its Link self_name)
        ep.host = host;
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager_->add_endpoint(ep)) {
            manager_.reset();
            route_table_.reset();
            return;
        }

        auto* peer = manager_->link(ep.name);
        peer->dispatcher().set_route_table(route_table_.get());
        peer->dispatcher().allow_domain("internal");  // RPC envelope family + eval raw frames through the gate
        client_ = std::make_unique<apollo::net::linkrpc::RpcClient>(*peer);

        running_ = true;
        pump_ = std::thread([this]() {
            while (running_.load(std::memory_order_acquire)) {
                manager_->pump(now_ms());
                std::this_thread::sleep_for(kPumpTick);
            }
        });
    }

    ~ControlDial() { shutdown(); }

    ControlDial(const ControlDial&) = delete;
    ControlDial& operator=(const ControlDial&) = delete;

    bool ready() const { return manager_ != nullptr; }

    bool waitUp() const {
        const auto deadline = Clock::now() + kUpTimeout;
        auto* peer = manager_ ? manager_->link(peer_name_) : nullptr;
        while (peer != nullptr && Clock::now() < deadline) {
            if (peer->state() == link::LinkState::kUp) {
                return true;
            }
            std::this_thread::sleep_for(kPumpTick);
        }
        return false;
    }

    std::optional<std::vector<std::uint8_t>> call(std::vector<std::uint8_t> frame) {
        if (client_ == nullptr) {
            return std::nullopt;
        }
        return client_->call(frame, kRpcTimeout);
    }

    // Contract raw-frame receive face (dispatched on the pump thread; wired
    // before kUp — the peer can only reply 945 after receiving our 944, so
    // wiring before sending leaves no race window).
    void set_frame_handler(
        std::uint16_t msg_id,
        std::function<void(std::uint16_t, const std::uint8_t*, std::size_t)> fn) {
        auto* peer = manager_ ? manager_->link(peer_name_) : nullptr;
        if (peer != nullptr) {
            peer->dispatcher().set_handler(msg_id, std::move(fn));
        }
    }

    // Contract raw-frame send (kReliable — a 944 request must not be lost;
    // InterServerLink::send wraps the u16 id envelope itself; pass the bare
    // payload).
    bool send_frame(std::uint16_t msg_id, const std::vector<std::uint8_t>& payload) {
        auto* peer = manager_ ? manager_->link(peer_name_) : nullptr;
        if (peer == nullptr) {
            return false;
        }
        (void)peer->send(msg_id, payload.data(), payload.size(),
                         link::SendClass::kReliable);
        return true;
    }

private:
    void shutdown() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        if (pump_.joinable()) {
            pump_.join();
        }
        client_.reset();
        manager_.reset();
        route_table_.reset();
    }

    std::string peer_name_;
    std::unique_ptr<link::RouteTable> route_table_;
    std::unique_ptr<link::LinkManager> manager_;
    std::unique_ptr<apollo::net::linkrpc::RpcClient> client_;
    std::thread pump_;
    std::atomic<bool> running_{false};
};

int runAssign(const Options& opt, ControlDial& dial);
int runResolve(const Options& opt, ControlDial& dial);
int runMigrate(const Options& opt, ControlDial& dial);
int runEval(const Options& opt, ControlDial& dial, std::uint64_t eval_id);
int runModule(const Options& opt);
int runDrain(const Options& opt);
int runRetire(const Options& opt);

} // namespace fleetctl
