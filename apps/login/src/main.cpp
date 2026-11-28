#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/logpush/log_push_env.hpp"
#include "apollo/net/metricspush/metrics_push_env.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "login/login_server.hpp"
#include <iostream>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <memory>

using namespace login;

// Global server pointer
static LoginServer* g_server = nullptr;

// Signal handling (the signal context keeps writing straight to console -- the logger face takes locks, so signal paths do not enter it)
void signalHandler(int signal) {
    if (g_server) {
        std::cout << "\nReceived signal " << signal << ", shutting down..." << std::endl;
        g_server->stop();
    }
}

// Logging wiring (ADR-013 L1+L2): human-readable console and local structured file as source of truth in parallel;
// push outlet = APOLLO_LOG_PUSH_ADDR env wiring (logging.md §5; unset = off).
static apollo::core::log::LoggerPtr initLogging() {
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.processIdentity = "login";
    config.fileEnabled = true;
    config.fileConfig.directory = "log";
    config.fileConfig.baseName = "login";
    config.fileConfig.structuredOutput = true;  // §5.1 structured lines (six keys in fixed order)
    // L4 push outlet (logging.md §5 dual outlet): wired only when APOLLO_LOG_PUSH_ADDR is non-empty
    // (collector absent = client-side bounded queue buffering; local file is always the source of truth)
    if (auto push_client = apollo::net::logpush::make_log_push_from_env("login")) {
        config.pushSink = [push_client](const std::string& line) {
            push_client->push(line);
        };
    }
    logs.initialize(config);
    return logs.createLogger("login");
}

// Load configuration
LoginConfig loadConfig(int argc, char* argv[]) {
    LoginConfig config;
    config.directoryEnabled = true;
    config.directoryPort = 9105;
    config.directoryEpochPath = "data/login/epochs.json";
    config.worldStoreM1Port = 9104;
    config.m1Port = 9103;
    bool gatewaysConfigured = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--directory-port" && i + 1 < argc) {
            config.directoryPort = static_cast<std::uint16_t>(std::stoul(argv[++i]));
        } else if (arg == "--directory-epochs" && i + 1 < argc) {
            config.directoryEpochPath = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            config.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];

        } else if (arg == "--gateway" && i + 1 < argc) {
            if (!gatewaysConfigured) {
                config.gatewayUrls.clear();
                gatewaysConfigured = true;
            }
            config.gatewayUrls.push_back(argv[++i]);
        } else if (arg == "--m1-port" && i + 1 < argc) {
            config.m1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--service-register-port" && i + 1 < argc) {
            config.serviceRegisterPort = static_cast<uint16_t>(std::atoi(argv[++i]));
            config.serviceRegisterEnabled = true;
        } else if (arg == "--world-store-m1-port" && i + 1 < argc) {
            config.worldStoreM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--directory-client-port" && i + 1 < argc) {
            config.m1OnlineDirectoryPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--enable-test-users") {
            // Drill contract: explicitly load built-in test users (player1/pass1, player2/pass2);
            // off by default in production (LoginConfig.enableTestUsers defaults to false).
            config.enableTestUsers = true;
        } else if (arg == "--mirror-host" && i + 1 < argc) {
            config.mirrorHost = argv[++i];
        } else if (arg == "--mirror-port" && i + 1 < argc) {
            config.mirrorPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--mirror-snapshot-ms" && i + 1 < argc) {
            config.mirrorSnapshotMs = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--recovery-port" && i + 1 < argc) {
            config.recoveryPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--recovery-expected" && i + 1 < argc) {
            config.recoveryExpected = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--recovery-timeout-ms" && i + 1 < argc) {
            config.recoveryTimeoutMs = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--suspend-window-ticks" && i + 1 < argc) {
            config.suspendWindowTicks = static_cast<std::uint32_t>(std::atoi(argv[++i]));
        } else if (arg == "--gateway-component" && i + 1 < argc) {
            // Death wire carries no gateway identity: explicit component -> gateway mapping
            const std::string spec = argv[++i];
            const auto colon = spec.find(':');
            if (colon != std::string::npos) {
                const std::uint64_t cid =
                    std::strtoull(spec.substr(0, colon).c_str(), nullptr, 10);
                const std::uint32_t gid = static_cast<std::uint32_t>(
                    std::strtoul(spec.substr(colon + 1).c_str(), nullptr, 10));
                if (cid != 0 && gid != 0) {
                    config.gatewayByComponent[cid] = gid;
                }
            }
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  --directory-port <port>    Hosted directory port (default: 9105)\n"
                      << "  --directory-epochs <path>  Directory epoch storage\n"
                      << "  --port <port>              Listen port (default: 9001)\n"
                      << "  --host <host>              Listen address (default: 0.0.0.0)\n"
                      << "  --gateway <url>             Gateway URL (can be multiple)\n"
                      << "  --m1-port <port>           M1 admission listen port (0 = off, default: 0)\n"
                      << "  --service-register-port <port>  Service register face port; opt-in; 0 = kernel assigned (omit = off)\n"
                      << "  --world-store-m1-port <port>  World player data endpoint (default: 9104)\n"
                      << "  --directory-client-port <port>   OnlineDirectory M1 control dial port (0 = off, default: 0)\n"
                      << "  --enable-test-users              Load built-in test users (drill/dev only; off by default)\n"
                      << "  --mirror-host <ipv4>       Directory mirror target host (default: 127.0.0.1)\n"
                      << "  --mirror-port <port>       Directory mirror target port; 0 disables (default: 0)\n"
                      << "  --mirror-snapshot-ms <ms>  Full snapshot publish period (default: 10000)\n"
                      << "  --recovery-port <port>     Fleet recovery intake port; 0 disables (default: 0; 0-port bind = kernel assigned)\n"
                      << "  --recovery-expected <n>    Expected full-report senders (default: 0)\n"
                      << "  --recovery-timeout-ms <ms> Recovery phase timeout window (default: 5000)\n"
                      << "  --machined-host <ipv4>     Machined host for death feed (default: 127.0.0.1)\n"
                      << "  --machined-port <port>     Machined port; 0 disables death feed (default: 0)\n"
                      << "  --component-id <n>         This component's fleet id (death feed identity)\n"
                      << "  --suspend-window-ticks <n> Death-row keepalive window ticks, tick = 1s (default: 30)\n"
                      << "  --gateway-component <cid:gid>  Death component -> gateway id mapping, repeatable\n"
                      << "  --help, -h                 Show this help\n";
            std::exit(0);
        }
    }

    return config;
}

// Fleet member registration (P3-4 close-out batch): --machined-port 0 = off; service_port = client
// entry port (dial key for consumers).
struct FleetOptions {
    std::string machined_host = "127.0.0.1";
    std::uint16_t machined_port = 0;
    std::uint64_t component_id = 0;
};

static FleetOptions loadFleetOptions(int argc, char* argv[]) {
    FleetOptions opts;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--machined-host" && i + 1 < argc) {
            opts.machined_host = argv[++i];
        } else if (arg == "--machined-port" && i + 1 < argc) {
            opts.machined_port =
                static_cast<std::uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--component-id" && i + 1 < argc) {
            opts.component_id = std::strtoull(argv[++i], nullptr, 10);
        }
    }
    return opts;
}

int main(int argc, char* argv[]) {
    // Before crash capture: write() lazily creates the manager with default config (console only) when uninitialized,
    // so reversing the order would let the default initialization override this process's file-face config (initialize exits early when idempotent)
    const auto logger = initLogging();
    // L4 metrics push outlet (logging.md §5.1 sampled stream): liveness-only (SessionManager
    // has no counter accessor -- an empty snapshot keeps the proc_up liveness face)
    auto metrics_push = apollo::net::metricspush::make_metrics_push_from_env("login");
    (void)metrics_push;
    apollo::runtime::init_crash_capture(argc, argv, "login");
    std::cout << "======================================" << std::endl;
    std::cout << "       Apollo Login Server          " << std::endl;
    std::cout << "======================================" << std::endl;

    auto config = loadConfig(argc, argv);
    // Death subscription face identity (P3-1 re-home): the machined address reuses the fleet registration component-id contract
    const FleetOptions fleet = loadFleetOptions(argc, argv);
    config.machinedHost = fleet.machined_host;
    config.machinedPort = fleet.machined_port;
    config.machinedComponentId = fleet.component_id;

    logger->info("Configuration:");
    logger->info("  Listen: " + config.host + ":" + std::to_string(config.port));
    logger->info("  Gateways: " + std::to_string(config.gatewayUrls.size()));

    // Register signal handlers
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

#ifdef _WIN32
    std::signal(SIGBREAK, signalHandler);
#else
    std::signal(SIGHUP, signalHandler);
#endif

    try {
        LoginServer server(config);
        g_server = &server;

        logger->info("Starting server...");
        server.start();

        // Fleet member registration (P3-4 close-out batch): go on wire only when machined is present; heartbeat is driven
        // by the main loop's one-second tick, and the exit path deregisters gracefully (TTL backstop covers lost deregistration packets)
        apollo::net::discovery::UdpBeaconTransport fleet_transport;
        std::unique_ptr<apollo::net::discovery::FleetMember> fleet_member;
        if (fleet.machined_port != 0) {
            if (fleet.component_id == 0) {
                logger->warning(
                    "machined-port set without --component-id; fleet "
                    "registration disabled");
            } else if (fleet_transport.open()) {
                apollo::net::discovery::MemberId self;
                self.component_id = fleet.component_id;
                self.service_port = config.port;
                fleet_member =
                    std::make_unique<apollo::net::discovery::FleetMember>(
                        self, fleet.machined_host, fleet.machined_port,
                        fleet_transport);
                logger->info("fleet member: component="
                             + std::to_string(fleet.component_id)
                             + " service_port=" + std::to_string(config.port)
                             + " -> machined " + fleet.machined_host + ":"
                             + std::to_string(fleet.machined_port));
            } else {
                logger->warning(
                    "fleet transport open failed; running without fleet "
                    "registration");
            }
        }

        auto fleet_now_ms = [] {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };

        logger->info("Server is running. Press Ctrl+C to stop.");

        while (server.isRunning()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (fleet_member) {
                fleet_member->tick(fleet_now_ms());
            }
        }
        if (fleet_member) {
            fleet_member->stop();
        }

        logger->info("Server stopped.");

    } catch (const std::exception& e) {
        logger->error(std::string("Error: ") + e.what());
        return 1;
    }

    g_server = nullptr;
    return 0;
}
