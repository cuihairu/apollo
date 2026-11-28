#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/logpush/log_push_env.hpp"
#include "apollo/net/metricspush/metrics_push_env.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "gateway/gateway_server.hpp"
#include "gateway/config.hpp"
#include "world_app/dashboard.hpp"
#include "gateway_dashboard_page.hpp"
#include <iostream>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <memory>

using namespace gateway;

// Global server pointer
static GatewayServer* g_server = nullptr;

// Signal handling (the signal context keeps writing straight to the console —
// the logger face is lock-bearing, so the signal path must not enter it)
void signalHandler(int signal) {
    if (g_server) {
        std::cout << "\nReceived signal " << signal << ", shutting down..." << std::endl;
        g_server->stop();
    }
}

// Logging wiring (ADR-013 L1+L2): human-readable console and the local
// structured file (source of truth) run in parallel;
// push outlet = APOLLO_LOG_PUSH_ADDR environment wiring (logging.md §5; unset = off).
static apollo::core::log::LoggerPtr initLogging() {
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.processIdentity = "gateway";
    config.fileEnabled = true;
    config.fileConfig.directory = "log";
    config.fileConfig.baseName = "gateway";
    config.fileConfig.structuredOutput = true;  // §5.1 structured line (six keys, fixed order)
    // L4 push outlet (logging.md §5 dual outlets): wired only when
    // APOLLO_LOG_PUSH_ADDR is non-empty
    // (collector absent = client-side bounded queue buffering, local files stay the source of truth)
    if (auto push_client = apollo::net::logpush::make_log_push_from_env("gateway")) {
        config.pushSink = [push_client](const std::string& line) {
            push_client->push(line);
        };
    }
    logs.initialize(config);
    return logs.createLogger("gateway");
}

// Load configuration
GatewayConfig loadConfig(int argc, char* argv[]) {
    GatewayConfig config;

    // Parse command-line arguments
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--port" && i + 1 < argc) {
            config.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];
        } else if (arg == "--max-connections" && i + 1 < argc) {
            config.maxConnections = std::atoi(argv[++i]);
        } else if (arg == "--login" && i + 1 < argc) {
            config.loginAppUrl = argv[++i];

        } else if (arg == "--world" && i + 1 < argc) {
            config.worldUrl = argv[++i];
        } else if (arg == "--world-m1-host" && i + 1 < argc) {
            config.worldM1Host = argv[++i];
        } else if (arg == "--world-m1-port" && i + 1 < argc) {
            config.worldM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--login-m1-host" && i + 1 < argc) {
            config.loginM1Host = argv[++i];
        } else if (arg == "--login-m1-port" && i + 1 < argc) {
            config.loginM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--directory-m1-host" && i + 1 < argc) {
            config.directoryM1Host = argv[++i];
        } else if (arg == "--directory-m1-port" && i + 1 < argc) {
            config.directoryM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--base-m1-host" && i + 1 < argc) {
            config.baseM1Host = argv[++i];
        } else if (arg == "--base-m1-port" && i + 1 < argc) {
            config.baseM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--gateway-id" && i + 1 < argc) {
            config.gatewayId = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--control-m1-port" && i + 1 < argc) {
            config.controlM1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--session-retention-ms" && i + 1 < argc) {
            config.sessionRetentionMs = std::strtoll(argv[++i], nullptr, 10);
        } else if (arg == "--ws-port" && i + 1 < argc) {
            config.wsPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--wss-port" && i + 1 < argc) {
            config.wssPort = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--ws-path" && i + 1 < argc) {
            config.wsPath = argv[++i];
        } else if (arg == "--tls-cert" && i + 1 < argc) {
            config.tlsCertPath = argv[++i];
        } else if (arg == "--tls-key" && i + 1 < argc) {
            config.tlsKeyPath = argv[++i];
        } else if (arg == "--dashboard-host" && i + 1 < argc) {
            config.dashboardHost = argv[++i];
        } else if (arg == "--dashboard-port" && i + 1 < argc) {
            char* parseEnd = nullptr;
            const long port = std::strtol(argv[++i], &parseEnd, 10);
            if (parseEnd == argv[i] || *parseEnd != '\0' || port < 0 ||
                port > 65535) {
                std::cerr << "gateway: --dashboard-port must be 0..65535"
                          << std::endl;
                std::exit(2);
            }
            config.dashboardPort = static_cast<std::uint16_t>(port);
        } else if (arg == "--dashboard-token" && i + 1 < argc) {
            config.dashboardToken = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  --port <port>              Listen port (default: 8888)\n"
                      << "  --host <host>              Listen address (default: 0.0.0.0)\n"
                      << "  --max-connections <num>     Max connections (default: 10000)\n"
                      << "  --ws-port <port>           WebSocket ingress port (0 = off, default: 0)\n"
                      << "  --wss-port <port>          TLS WebSocket ingress port (0 = off, default: 0)\n"
                      << "  --ws-path <path>           WebSocket upgrade path (default: /game)\n"
                      << "  --tls-cert <file>          WSS PEM cert chain (required by --wss-port)\n"
                      << "  --tls-key <file>           WSS PEM private key (required by --wss-port)\n"
                      << "  --dashboard-host <h>       Dashboard listen host (default: 127.0.0.1)\n"
                      << "  --dashboard-port <p>       Dashboard HTTP port, 0 = off (default: 0)\n"
                      << "  --dashboard-token <t>      Dashboard Bearer token (default: off)\n"
                      << "  --login <url>          LoginApp URL\n"
                      << "  --world <url>           WorldApp URL (route label)\n"
                      << "  --world-m1-host <host>      WorldApp M1 link host (default: 127.0.0.1)\n"
                      << "  --world-m1-port <port>      WorldApp M1 link port (default: 9101)\n"
                      << "  --login-m1-host <host>     Login M1 admission host (default: 127.0.0.1)\n"
                      << "  --login-m1-port <port>     Login M1 admission port (0 = stub transport, default: 0)\n"
                      << "  --directory-m1-host <host>   OnlineDirectory M1 control host (default: 127.0.0.1)\n"
                      << "  --directory-m1-port <port>   OnlineDirectory M1 control port (0 = stub transport, default: 0)\n"
                      << "  --base-m1-host <host>      Base M1 activation host (default: 127.0.0.1)\n"
                      << "  --base-m1-port <port>      Base M1 activation port (0 = off, default: 0)\n"
                      << "  --gateway-id <id>          Gateway process id for Base session binding (default: 0)\n"
                      << "  --control-m1-port <port>   Drain control face port (0 = kernel-assigned, default: 9106)\n"
                      << "  --session-retention-ms <ms> Session reconnect window after drop (0 = off, default: 30000)\n"
                      << "  --help, -h                 Show this help\n";
            std::exit(0);
        }
    }

    return config;
}

// Fleet member registration (P3-4 close-out batch): --machined-port 0 = off;
// service_port = the client ingress port (the dial key consumers use).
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
    // Before crash capture: when uninitialized, write() lazily builds a manager
    // with default config (console only); reversing the order would let the
    // default initialization override this process's file-face config
    // (initialize is idempotent and exits early).
    const auto logger = initLogging();
    // L4 metrics push outlet (logging.md §5.1 sampling stream): wired via
    // APOLLO_METRICS_PUSH_ADDR (unset = off; exporter absent = drop samples
    // without buildup, latest wins). The handle lives for the process lifetime;
    // registry snapshot rendering is pulled on the client pump thread.
    auto metrics_push = apollo::net::metricspush::make_metrics_push_from_env("gateway");
    (void)metrics_push;
    apollo::runtime::init_crash_capture(argc, argv, "gateway");
    std::cout << "======================================" << std::endl;
    std::cout << "       Apollo Gateway Server        " << std::endl;
    std::cout << "======================================" << std::endl;

    // Load configuration
    auto config = loadConfig(argc, argv);

    logger->info("Configuration:");
    logger->info("  Listen: " + config.host + ":" + std::to_string(config.port));
    if (config.wsPort != 0 || config.wssPort != 0) {
        logger->info("  WS ingress: " + std::to_string(config.wsPort)
                     + "  WSS ingress: " + std::to_string(config.wssPort)
                     + "  path: " + config.wsPath);
    }
    logger->info("  Max connections: " + std::to_string(config.maxConnections));
    logger->info("  LoginApp: " + config.loginAppUrl);
    logger->info("  WorldApp: " + config.worldUrl);

    // Register signal handlers
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

#ifdef _WIN32
    std::signal(SIGBREAK, signalHandler);
#else
    std::signal(SIGHUP, signalHandler);
#endif

    try {
        // Create the server
        GatewayServer server(config);
        g_server = &server;

        // Internal-state dashboard (gateway-dimension page): reuses the world_app
        // DashboardResponder transport face (HTML overridden), data source =
        // GatewayServer::dashboardJson (/api/state). The pump hangs off the host
        // pump hook (driven on the same beat, zero internal threads).
        std::unique_ptr<world_app::DashboardResponder> dashboard;
        if (config.dashboardPort != 0) {
            world_app::DashboardConfig dc;
            dc.host = config.dashboardHost;
            dc.port = config.dashboardPort;
            dc.token = config.dashboardToken;
            dc.html = kGatewayDashboardHtml;
            dashboard = std::make_unique<world_app::DashboardResponder>(
                std::move(dc), [&server] { return server.dashboardJson(); });
            if (!dashboard->start()) {
                logger->warning("gateway dashboard bind failed on "
                                + config.dashboardHost + ":"
                                + std::to_string(config.dashboardPort));
                dashboard.reset();
            } else {
                // Pump hook is attached only after successful assembly (not
                // attached on bind failure — avoids pump beats touching an empty shell)
                server.setPumpHook([&dashboard](std::uint64_t now_ms) {
                    dashboard->pump(now_ms);
                });
                logger->info("Dashboard listening on " + config.dashboardHost + ":"
                             + std::to_string(dashboard->port()));
            }
        }

        // Start the server
        logger->info("Starting server...");
        server.start();

        // Fleet member registration (P3-4 close-out batch): go on wire only
        // when machined is present; beats are driven by the main loop's
        // once-per-second tick, with graceful deregistration on exit (the TTL
        // backstop covers a lost deregistration packet).
        const FleetOptions fleet = loadFleetOptions(argc, argv);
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

        // Main loop
        while (server.isRunning()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (fleet_member) {
                fleet_member->tick(fleet_now_ms());
            }
        }
        if (fleet_member) {
            fleet_member->stop();
        }
        // Explicit shutdown (before dashboard destruction — the pump hook
        // references the dashboard side-face; after stop the pump thread is
        // quiesced, so no hook calls occur during the destruction window).
        server.stop();

        logger->info("Server stopped.");

    } catch (const std::exception& e) {
        logger->error(std::string("Error: ") + e.what());
        return 1;
    }

    g_server = nullptr;
    return 0;
}
