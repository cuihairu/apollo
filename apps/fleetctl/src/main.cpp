// fleetctl — company probe (P0-1 path-1 drill measurement piece: the
// "success rate of new-player logins during update" measurement artifact
// verified by backup-revive §8): sends AssignWorld / ResolveRoute / Migrate
// to the baseappmgr M1 control face, prints the result on one line and
// derives the exit code from it (the drill script assertion face).
// Client assembly = same shape as login m1_base_client: RouteTable +
// LinkManager active endpoints + RpcClient with its own pump thread —
// calls block synchronously on the main thread (the no-pump-thread rule
// is unchanged).
//
// The eval subcommand (the scripting-lua §7.1 attach-transport admin
// entry): sends a 944 debug_eval_request raw frame to the target process
// (world by default) and awaits the 945 reply — an eval result lands one
// tick later (executed at the Scene tick boundary), so it cannot ride the
// RPC synchronous face; ControlDial therefore opens a separate contract
// raw-frame handler/send face.
//
// Three-state observability (the three admission faces of the drill
// assertions):
//   exit 0 = ASSIGN_OK / RESOLVE_OK / MIGRATE_OK / EVAL_OK (gate open /
//           migration ok / eval ok)
//   exit 2 = *_REJECTED/*_FAILED/EVAL_FAILED (drain-gate closed / migration
//           rejected / eval failed)
//   exit 3 = UNREACHABLE (chain broken / timeout) (process updating:
//           bring-up window)
// exit 1 = usage/assembly errors.
#include "fleetctl_internal.hpp"
#include <atomic>
#include <cstdlib>

#if defined(_WIN32)
int main() {
    std::cerr << "fleetctl: link TCP face is POSIX-only" << std::endl;
    return 1;
}
#else
namespace fleetctl {

namespace {

void printUsage() {
    std::cout << "fleetctl - fleet probe against M1 control/debug faces\n"
              << "Usage:\n"
              << "  fleetctl assign  [--host H] [--port P] --player N [--world W] [--map M]\n"
              << "                   [--instance I] [--space S] [--route-version V]\n"
              << "                   [--base-host BH] [--base-port BP]\n"
              << "                   (D12: base endpoint stamped on 915 assignment;\n"
              << "                    empty/0 = undeclared, settlement falls back)\n"
              << "  fleetctl resolve [--host H] [--port P] --player N\n"
              << "                   (RESOLVE_OK prints base=<host>:<port> when declared)\n"
              << "  fleetctl migrate [--host H] [--port P] --player N --source-port SP\n"
              << "                   --target-port TP --target-zone Z\n"
              << "                   [--source-host SH] [--target-host TH]\n"
              << "  fleetctl eval    [--host H] --port P [--peer NAME] [--scene S] --source SRC\n"
              << "                   (default peer=world, port 9101 = WorldApp M1 link)\n"
              << "  fleetctl module  --target H:P [--target H:P ...] [--canary H:P ...]\n"
              << "                   --name NAME --version V (--source-file F | --source SRC)\n"
              << "                   [--deps A,B] [--observe-ticks T] [--fault-threshold X]\n"
              << "                   [--timeout S] [--peer NAME]\n"
              << "                   (跨 World 模块编排：canary 先行，观察窗全绿再推余下)\n"
              << "  fleetctl drain   --target H:P [--deadline S] [--timeout S] [--peer NAME]\n"
              << "                   (排空：gateway 停新连接 / world(--peer world) 停分新副本；\n"
              << "                    既有面服务至自然退出或期限强停；default peer=gateway)\n"
              << "  fleetctl retire  --target H:P --cell N [--cancel] [--peer NAME]\n"
              << "                   (缩容：向 world 置该 cell 的缩容意图——停止新认领、\n"
              << "                    名下 Space 回池，在途自然排空；--cancel 只撤意图\n"
              << "                    不取回已接管者；default peer=world)\n"
              << "Exit codes: 0 admitted/ok / 2 rejected/failed / 3 unreachable / 1 usage or setup\n";
}

bool parseArgs(int argc, char* argv[], Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> const char* {
            return (i + 1 < argc) ? argv[++i] : nullptr;
        };
        if (arg == "assign" || arg == "resolve" || arg == "migrate" || arg == "eval"
            || arg == "module" || arg == "drain" || arg == "retire") {
            opt.command = arg;
        } else if (arg == "--host") {
            if (const auto* v = next()) opt.host = v; else return false;
        } else if (arg == "--port") {
            if (const auto* v = next()) opt.port = static_cast<std::uint16_t>(std::atoi(v));
            else return false;
        } else if (arg == "--source-host") {
            if (const auto* v = next()) opt.source_host = v; else return false;
        } else if (arg == "--source-port") {
            if (const auto* v = next()) opt.source_port = static_cast<std::uint16_t>(std::atoi(v));
            else return false;
        } else if (arg == "--target-host") {
            if (const auto* v = next()) opt.target_host = v; else return false;
        } else if (arg == "--target-port") {
            if (const auto* v = next()) opt.target_port = static_cast<std::uint16_t>(std::atoi(v));
            else return false;
        } else if (arg == "--target-zone") {
            if (const auto* v = next()) opt.target_zone_id = static_cast<std::uint32_t>(std::atoi(v));
            else return false;
        } else if (arg == "--target" || arg == "--canary") {
            if (const auto* v = next()) {
                std::string item = v;
                std::string part;
                for (std::size_t i = 0; i <= item.size(); ++i) {
                    if (i == item.size() || item[i] == ',') {
                        if (!part.empty()) {
                            (arg == "--target" ? opt.targets : opt.canaries)
                                .push_back(part);
                        }
                        part.clear();
                    } else {
                        part.push_back(item[i]);
                    }
                }
            } else {
                return false;
            }
        } else if (arg == "--name") {
            if (const auto* v = next()) opt.module_name = v; else return false;
        } else if (arg == "--version") {
            if (const auto* v = next()) opt.module_version = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--deps") {
            if (const auto* v = next()) opt.module_deps = v; else return false;
        } else if (arg == "--source-file") {
            if (const auto* v = next()) opt.source_file = v; else return false;
        } else if (arg == "--observe-ticks") {
            if (const auto* v = next()) opt.observe_ticks = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--fault-threshold") {
            if (const auto* v = next()) opt.fault_threshold = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--timeout") {
            if (const auto* v = next())
                opt.rollout_timeout_s = static_cast<std::uint32_t>(std::atoi(v));
            else return false;
        } else if (arg == "--deadline") {
            if (const auto* v = next()) opt.drain_deadline_s = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--cell") {
            if (const auto* v = next()) opt.cell_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--cancel") {
            opt.retire_cancel = true;
        } else if (arg == "--player") {
            if (const auto* v = next()) opt.player_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--world") {
            if (const auto* v = next()) opt.world_id = static_cast<std::uint32_t>(std::atoi(v));
            else return false;
        } else if (arg == "--map") {
            if (const auto* v = next()) opt.map_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--instance") {
            if (const auto* v = next()) opt.instance_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--space") {
            if (const auto* v = next()) opt.space_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--route-version") {
            if (const auto* v = next()) opt.route_version = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--base-host") {
            if (const auto* v = next()) opt.base_host = v; else return false;
        } else if (arg == "--base-port") {
            if (const auto* v = next()) opt.base_port = static_cast<std::uint16_t>(std::atoi(v));
            else return false;
        } else if (arg == "--peer") {
            if (const auto* v = next()) opt.peer = v; else return false;
        } else if (arg == "--scene") {
            if (const auto* v = next()) opt.scene_id = std::strtoull(v, nullptr, 10);
            else return false;
        } else if (arg == "--source") {
            if (const auto* v = next()) opt.source = v; else return false;
        } else {
            return false;
        }
    }
    if (opt.command.empty() || opt.port == 0) {
        return false;
    }
    if (opt.peer.empty()) {
        opt.peer = (opt.command == "eval" || opt.command == "module"
                     || opt.command == "retire")
                       ? "world"
                       : (opt.command == "drain" ? "gateway" : "login");
    }
    if (opt.command == "eval") {
        return !opt.source.empty();  // Lua source must be given (0 is reserved; the correlation key is allocated monotonically by this process)
    }
    if (opt.command == "drain") {
        // Orchestration face: a target must be given (a single target H:P
        // = the control admission face; --peer selects the component —
        // gateway defaults to 954/955, world to 956/957)
        return !opt.targets.empty();
    }
    if (opt.command == "retire") {
        // Orchestration face: a target must be given (a single target H:P =
        // the World M1 admin face) + a non-zero cell id (0 = illegal, and
        // the peer rejects it too)
        return !opt.targets.empty() && opt.cell_id != 0;
    }
    if (opt.command == "module") {
        // Orchestration face: target set + module name/version + source
        // (file or inline) must be given; canary defaults to the first
        // target (the port flag is not used by this command — each target
        // carries its own H:P)
        return !opt.targets.empty() && !opt.module_name.empty()
            && opt.module_version != 0
            && !(opt.source_file.empty() && opt.source.empty());
    }
    if (opt.player_id == 0) {
        return false;
    }
    if (opt.command == "migrate") {
        return opt.source_port != 0 && opt.target_port != 0 && opt.target_zone_id != 0;
    }
    return true;
}
} // namespace
} // namespace fleetctl

using fleetctl::ControlDial;
using fleetctl::parseArgs;
using fleetctl::printUsage;
using fleetctl::Options;
using fleetctl::runAssign;
using fleetctl::runDrain;
using fleetctl::runEval;
using fleetctl::runMigrate;
using fleetctl::runModule;
using fleetctl::runResolve;
using fleetctl::runRetire;

int main(int argc, char* argv[]) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        printUsage();
        return 1;
    }

    // module / drain orchestration self-manages the dialing (one ControlDial
    // per target; a shared single dial serves only single-peer commands),
    // so they branch off first.
    if (opt.command == "module") {
        return runModule(opt);
    }
    if (opt.command == "drain") {
        return runDrain(opt);
    }
    if (opt.command == "retire") {
        return runRetire(opt);
    }

    // Contract generation is injectable (APOLLO_FLEETCTL_ROUTE_JSON): the
    // rolling-release drill dials the new-generation service face with an
    // old-generation route table (compatibility-window acceptance;
    // sdk-contract §6). The default still uses the compile-time contract
    // (same source as all endpoints).
    const char* route_override = std::getenv("APOLLO_FLEETCTL_ROUTE_JSON");
    ControlDial dial(route_override && *route_override != 0
                         ? route_override
                         : APOLLO_FLEETCTL_CONTRACT_ROUTE_JSON,
                     opt.peer, opt.host, opt.port);
    if (!dial.ready()) {
        std::cerr << "fleetctl: control face setup failed (route table missing)"
                  << std::endl;
        return 1;
    }
    if (!dial.waitUp()) {
        std::cout << "UNREACHABLE host=" << opt.host << " port=" << opt.port << std::endl;
        return 3;
    }

    if (opt.command == "assign") {
        return runAssign(opt, dial);
    }
    if (opt.command == "migrate") {
        return runMigrate(opt, dial);
    }
    if (opt.command == "eval") {
        // The correlation key is allocated monotonically by this process
        // (0 is reserved; a single-shot process using a constant 1 also
        // satisfies the peer's correlation semantics)
        static std::atomic<std::uint64_t> next_eval_id{1};
        return runEval(opt, dial, next_eval_id.fetch_add(1, std::memory_order_relaxed));
    }
    return runResolve(opt, dial);
}

#endif // !_WIN32
