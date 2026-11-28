#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/logpush/log_push_env.hpp"
#include "apollo/net/metricspush/metrics_push_env.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "world_app/world_app.hpp"
#include "world_app/cell_register_client.hpp"
#include "world_app/m1_projection_client.hpp"
#include "world_app/role_options.hpp"
#include "world_app/dashboard.hpp"
#include "world_app/dashboard_data.hpp"
#include "login/m1_service_register_client.hpp"
#include <iostream>
#include <csignal>
#include <cerrno>
#include <limits>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <vector>

using namespace world_app;

// Global shutdown hook (L98 dual role: both manager and cell shells wire their
// own; the signal context calls stop directly -- same semantics as the old
// g_server->stop())
static std::function<void()> g_stop_request;

// Signal handling (the signal context keeps writing directly to the console --
// the logger facade is lock-bearing, so the signal path does not go through it)
void signalHandler(int signal) {
    if (g_stop_request) {
        std::cout << "\nReceived signal " << signal << ", shutting down..." << std::endl;
        g_stop_request();
    }
}

// Logging wiring (ADR-013 L1+L2): human-readable console plus the local
// structured-file source of truth in parallel; the push outlet = wiring the
// APOLLO_LOG_PUSH_ADDR environment (logging.md §5; unset = off).
static apollo::core::log::LoggerPtr initLogging() {
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.processIdentity = "world";
    config.fileEnabled = true;
    config.fileConfig.directory = "log";
    config.fileConfig.baseName = "world";
    config.fileConfig.structuredOutput = true;  // §5.1 structured lines (six keys, fixed order)
    // L4 push outlet (logging.md §5 dual outlets): wire only when
    // APOLLO_LOG_PUSH_ADDR is non-empty (no collector = bounded client queue
    // buffering; the local file is always the source of truth)
    if (auto push_client = apollo::net::logpush::make_log_push_from_env("world")) {
        config.pushSink = [push_client](const std::string& line) {
            push_client->push(line);
        };
    }
    logs.initialize(config);
    return logs.createLogger("world");
}

// Fleet-face parameters (parsed by loadFleetOptions; this loop passes them
// through without parsing so the unknown-arg guard does not misjudge them)
bool is_fleet_arg(const std::string& arg) {
    return arg == "--machined-host" || arg == "--machined-port" ||
           arg == "--component-id" || arg == "--zone-id";
}

// Load configuration
WorldAppConfig loadConfig(int argc, char* argv[]) {
    WorldAppConfig config;

    // Role selection (L27): manager by default; anything outside cell/manager
    // or a missing value is rejected explicitly at the entry (nonzero exit),
    // never falling back silently to a default role.
    std::string role_err;
    if (!parse_world_role(argc, argv, config.role, role_err)) {
        std::cerr << "world: " << role_err << std::endl;
        std::exit(2);
    }

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];

        if (arg == "--world-id" && i + 1 < argc) {
            config.worldId = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--max-instances" && i + 1 < argc) {
            config.maxInstances = static_cast<std::size_t>(std::stoull(argv[++i]));
        } else if (arg == "--m1-port" && i + 1 < argc) {
            config.m1Port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--base-business-host" && i + 1 < argc) {
            config.baseBusinessHost = argv[++i];
        } else if (arg == "--base-business-port" && i + 1 < argc) {
            config.baseBusinessPort =
                static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--settlement-directory-host" && i + 1 < argc) {
            config.settlementDirectoryHost = argv[++i];
        } else if (arg == "--settlement-directory-port" && i + 1 < argc) {
            config.settlementDirectoryPort =
                static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--settlement-credential-dir" && i + 1 < argc) {
            config.settlementCredentialDir = argv[++i];
        } else if (arg == "--settlement-record-dir" && i + 1 < argc) {
            config.settlementRecordDir = argv[++i];
        } else if (arg == "--dashboard-host" && i + 1 < argc) {
            config.dashboardHost = argv[++i];
        } else if (arg == "--dashboard-port" && i + 1 < argc) {
            char* parseEnd = nullptr;
            const long port = std::strtol(argv[++i], &parseEnd, 10);
            if (parseEnd == argv[i] || *parseEnd != '\0' || port < 0 ||
                port > 65535) {
                std::cerr << "world: --dashboard-port must be 0..65535"
                          << std::endl;
                std::exit(2);
            }
            config.dashboardPort = static_cast<std::uint16_t>(port);
        } else if (arg == "--dashboard-token" && i + 1 < argc) {
            config.dashboardToken = argv[++i];
        } else if (arg == "--service-register-host" && i + 1 < argc) {
            config.serviceRegisterHost = argv[++i];
        } else if (arg == "--service-register-port" && i + 1 < argc) {
            config.serviceRegisterPort =
                static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (arg == "--cell-expiry-ms" && i + 1 < argc) {
            config.cellExpiryMs = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--compat-whitelist" && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (item.empty()) {
                    continue;
                }
                errno = 0;
                char* end = nullptr;
                const long long value = std::strtoll(item.c_str(), &end, 10);
                if (errno != 0 || end == item.c_str() || *end != '\0') {
                    std::cerr << "world: --compat-whitelist entries must be "
                                 "integers (decimal, no leading-zero octal, "
                                 "within long long range)"
                              << std::endl;
                    std::exit(2);
                }
                // Zero entries are ignored (undeclared/unverifiable semantics
                // unchanged; see the note in config.hpp).
                if (value != 0) {
                    config.compatWhitelist.push_back(
                        static_cast<std::int64_t>(value));
                }
            }
        } else if (arg == "--world-journal" && i + 1 < argc) {
            config.worldJournalPath = argv[++i];
        } else if (arg == "--m1-authority-epoch" && i + 1 < argc) {
            config.m1AuthorityEpoch =
                std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--assign-spaces" && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            std::string item;
            while (std::getline(ss, item, ',')) {
                if (item.empty()) {
                    continue;
                }
                // Entry format <id> or <id>:<needs> -- needs is the Space's
                // capability-bit requirement (capacity-claim adjudication;
                // decimal or 0x hexadecimal both accepted).
                const auto colon = item.find(':');
                const std::string id_text =
                    colon == std::string::npos ? item : item.substr(0, colon);
                const std::uint64_t space_id = std::strtoull(id_text.c_str(), nullptr, 10);
                if (space_id == 0) {
                    std::cerr << "world: --assign-spaces ids must be non-zero"
                              << std::endl;
                    std::exit(2);
                }
                std::int32_t needs = 0;
                if (colon != std::string::npos) {
                    const std::string caps_text = item.substr(colon + 1);
                    char* caps_end = nullptr;
                    const long caps_value =
                        std::strtol(caps_text.c_str(), &caps_end, 0);
                    if (caps_text.empty() || *caps_end != '\0' ||
                        caps_value < 0 ||
                        caps_value > std::numeric_limits<std::int32_t>::max()) {
                        std::cerr << "world: --assign-spaces needs must be a "
                                     "non-negative integer in "
                                  << item << std::endl;
                        std::exit(2);
                    }
                    needs = static_cast<std::int32_t>(caps_value);
                }
                bool duplicate = false;
                for (const auto& slot : config.assignSpaces) {
                    if (slot.space_id == space_id) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) {
                    std::cerr << "world: --assign-spaces duplicate id "
                              << std::to_string(space_id) << std::endl;
                    std::exit(2);
                }
                config.assignSpaces.push_back({space_id, needs});
            }
        } else if (arg == "--space" && i + 1 < argc) {
            config.spaceName = argv[++i];
        } else if (arg == "--add-space" && i + 1 < argc) {
            const std::string spec = argv[++i];
            const auto colon = spec.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 == spec.size()) {
                std::cerr << "world: --add-space expects <id>:<name>" << std::endl;
                std::exit(2);
            }
            const std::uint64_t space_id =
                std::strtoull(spec.substr(0, colon).c_str(), nullptr, 10);
            if (space_id == 0) {
                std::cerr << "world: --add-space id must be non-zero" << std::endl;
                std::exit(2);
            }
            for (const auto& s : config.spaces) {
                if (s.space_id == space_id) {
                    std::cerr << "world: --add-space duplicate id "
                              << std::to_string(space_id) << std::endl;
                    std::exit(2);
                }
            }
            config.spaces.push_back({space_id, spec.substr(colon + 1)});
        } else if (arg == "--size" && i + 2 < argc) {
            config.spaceWidth = static_cast<float>(std::atof(argv[++i]));
            config.spaceHeight = static_cast<float>(std::atof(argv[++i]));
        } else if (arg == "--tick-rate" && i + 1 < argc) {
            char* parseEnd = nullptr;
            const long tickRate = std::strtol(argv[++i], &parseEnd, 10);
            if (parseEnd == argv[i] || *parseEnd != '\0' || tickRate <= 0 ||
                tickRate > 10000) {
                std::cerr << "world: --tick-rate must be 1..10000 (ms)"
                          << std::endl;
                std::exit(2);
            }
            config.tickRateMs = static_cast<int>(tickRate);
        } else if (arg == "--script-boot" && i + 1 < argc) {
            config.scriptBootFile = argv[++i];
        } else if (arg == "--script-handlers" && i + 1 < argc) {
            config.scriptHandersFile = argv[++i];
        } else if (arg == "--script-contract" && i + 1 < argc) {
            config.scriptContractFile = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: " << argv[0] << " [options]\n"
                      << "Options:\n"
                      << "  --role <manager>           manager = management (default); cell runs via cellServer\n"
                      << "  --world-id <id>            World identity (default: 1)\n"
                      << "  --max-instances <n>        Squad instance capacity (default: 16)\n"
                      << "  --m1-port <port>           M1 link listen port (default: 9101)\n"
                      << "  --base-business-host <h>   Base business face host (default: 127.0.0.1)\n"
                      << "  --base-business-port <p>   Base business face port, 0 = off (default: 0)\n"
                      << "  --settlement-directory-host <h>  Directory resolve host for per-Base settlement (default: 127.0.0.1)\n"
                      << "  --settlement-directory-port <p>  Directory resolve port, 0 = single-Base fallback (default: 0)\n"
                      << "  --settlement-credential-dir <dir>  Settlement credential dir (default: off)\n"
                      << "  --dashboard-host <h>        Dashboard listen host (default: 127.0.0.1)\n"
                      << "  --dashboard-port <p>        Dashboard HTTP port, 0 = off (default: 0)\n"
                      << "  --dashboard-token <t>       Dashboard Bearer token (default: off)\n"
                      << "  --service-register-host <h>  login service register host, manager role (default: off)\n"
                      << "  --service-register-port <p>  login service register port, 0 = off (default: 0)\n"
                      << "  --cell-expiry-ms <ms>     Registry expiry window for cells without heartbeats, 0 = never (default: 30000)\n"
                      << "  (env APOLLO_REGISTER_TOKEN)  Startup credential expected from cells, empty = off (default: empty)\n"
                      << "  --compat-whitelist <ints>  Comma-separated extra accepted compat projections (default: none)\n"
                      << "  --world-journal <file>    Epoch tombstone journal for cross-restart cell isolation (default: off)\n"
                      << "  --assign-spaces <ids>      Comma-separated Space pool to assign to registered cells,\n"
                         "                             each entry <id> or <id>:<needs-bits> (default: off)\n"
                      << "  --space <name>              Space name (default: main_world)\n"
                      << "  --add-space <id>:<name>     Declare an extra Space at startup, repeatable (default: none)\n"
                      << "  --size <width> <height>     Space size (default: 1000 1000)\n"
                      << "  --tick-rate <ms>            Tick rate in ms (default: 50)\n"
                      << "  --script-boot <file>        Lua boot source file (default: none)\n"
                      << "  --script-handlers <file>    Lua contract handler module, loaded first (default: none)\n"
                      << "  --script-contract <file>    Lua contract table, loaded after handlers (default: none)\n"
                      << "  --help, -h                 Show this help\n";
            std::exit(0);
        } else if (arg == "--role" || arg.rfind("--role=", 0) == 0) {
            // The role face is handled by parse_world_role (--role <v> and
            // --role=<v>); consume the value here so the unknown-arg guard below
            // does not misjudge it
            if (arg == "--role" && i + 1 < argc) {
                ++i;
            }
        } else if (is_fleet_arg(arg)) {
            // The fleet face is handled by loadFleetOptions (this loop only
            // passes it through without parsing)
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                ++i;
            }
        } else {
            // Surface at the entry: unknown args used to be silently ignored
            // (drill scripts once passed --host / --report-to-port and other flags
            // with no parsing branch in this process, leaving whole chunks of
            // config silently broken)
            std::cerr << "world: unknown arg " << arg << " (see --help)"
                      << std::endl;
            std::exit(2);
        }
    }

    // The startup credential is injected via the environment (the declared
    // channel of the L109 auth-credential face): credentials must not reach
    // publicly readable logs or /proc/<pid>/cmdline -- a command-line
    // `--register-token` would be readable by any user on the same host via ps,
    // and a failed exec of the machined child would print the full command line
    // to stderr (supervisor.cpp:201). Instead pass it through the
    // APOLLO_REGISTER_TOKEN environment: the deployer must set it into the
    // process environment shared by World and cell (machined fork+execvp or an
    // origin-matching startup script passing it through); this process only
    // reads the World-side config and does not inject for child processes.
    if (const char* token = std::getenv("APOLLO_REGISTER_TOKEN")) {
        config.registerToken = token;
    }

    return config;
}

// Fleet member registration (P3-4 closing batch): --machined-port 0 = off (a
// standalone run does not depend on the fleet); --component-id 0 = not in the
// fleet (run the service only, register nothing). The identity's service_port
// = the M1 acceptance port (the dial key for consumers); zone_id goes into the
// fleet roster (carried by death events so the directory owner can look up
// death handling by the zone row -- not in the roster = death carries no zone).
struct FleetOptions {
    std::string machined_host = "127.0.0.1";
    std::uint16_t machined_port = 0;
    std::uint64_t component_id = 0;
    std::uint32_t zone_id = 0;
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
            opts.component_id =
                std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--zone-id" && i + 1 < argc) {
            opts.zone_id =
                static_cast<std::uint32_t>(std::atoi(argv[++i]));
        }
    }
    return opts;
}

int main(int argc, char* argv[]) {
    // Before crash capture: when uninitialized, write() lazily creates a
    // manager with default config (console only); reversing the order would let
    // default initialization override this process's file-face config
    // (initialize is idempotent, returning early)
    const auto logger = initLogging();
    // L4 metrics push outlet (logging.md §5.1 sampling stream): wired via the
    // APOLLO_METRICS_PUSH_ADDR environment (unset = off; no exporter = drop
    // ticks without backlog, latest value wins). The handle lives for the
    // process lifetime; registry snapshot rendering pulls on the client pump
    // thread itself.
    auto metrics_push = apollo::net::metricspush::make_metrics_push_from_env("world");
    (void)metrics_push;
    apollo::runtime::init_crash_capture(argc, argv, "world");
    std::cout << "======================================" << std::endl;
    std::cout << "       Apollo World           " << std::endl;
    std::cout << "======================================" << std::endl;

    auto config = loadConfig(argc, argv);

    logger->info("Configuration:");
    logger->info("  Role: " + config.role + " (world manager)");
    logger->info("  M1 link: " + config.host + ":" + std::to_string(config.m1Port));
    logger->info("  Space: " + config.spaceName + " (" + std::to_string(config.spaceWidth)
                 + "x" + std::to_string(config.spaceHeight) + ")");
    logger->info("  Tick rate: " + std::to_string(config.tickRateMs) + "ms ("
                 + std::to_string(1000 / config.tickRateMs) + " Hz)");

    // Register signal handlers
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    try {
        const FleetOptions fleet = loadFleetOptions(argc, argv);

        WorldApp server(config);
        g_stop_request = [&server] { server.stop(); };

        // Execution-position projection publisher dial (L115 first
        // position-projection slice): dials loginServer at the same address as
        // the service register; the publish face is injected before start()
        // (after the journal loads, the first tick seeds committed ownership and
        // kUp replay re-delivers it to the directory -- see
        // set_position_projection). Assembly failure degrades with a warning
        // without blocking startup (same convention as service register).
        std::unique_ptr<world_app::M1PositionProjectionClient> position_projection;
        if (config.serviceRegisterPort != 0) {
            world_app::M1PositionProjectionConfig ppc;
            ppc.login_host = config.serviceRegisterHost;
            ppc.login_port = config.serviceRegisterPort;
            ppc.world_id = static_cast<std::int32_t>(config.worldId);
            ppc.route_json = config.m1RouteJson;
            ppc.self_name = "world-proj-" + std::to_string(config.worldId);
            position_projection = world_app::makeM1PositionProjectionClient(std::move(ppc));
            if (position_projection->start()) {
                server.set_position_projection(position_projection.get());
            } else {
                position_projection.reset();
                logger->warning(
                    "position projection degraded: config or route table invalid");
            }
        }

        logger->info("Starting server...");
        server.start();

        // login service-registration dial (L123 second dial slice, manager role):
        // when a login service-register address is configured, advertise World's
        // logical identity (kind=World, id=worldId, advertised face = the
        // actually occupied M1 listen port). The pump hangs off the manager-side
        // pre-tick hook (same tick on the kernel thread, preserving single-writer
        // discipline); assembly failure degrades with a warning without blocking
        // startup (same convention as the admission/cell registration face).
        std::unique_ptr<login::M1ServiceRegisterClient> service_register;
        if (config.serviceRegisterPort != 0) {
            login::M1ServiceRegisterClientConfig src;
            src.login_host = config.serviceRegisterHost;
            src.login_port = config.serviceRegisterPort;
            src.service_kind = login::kServiceKindWorld;
            src.logical_id = config.worldId;
            src.advertise_host = config.host;
            src.advertise_port = server.m1Link().listenPort();
            src.route_json = config.m1RouteJson;
            src.self_name = "world-" + std::to_string(config.worldId);
            service_register = login::makeM1ServiceRegisterClient(std::move(src));
            if (service_register->start()) {
                server.set_manager_pre_tick(
                    [&service_register, &position_projection](std::uint64_t now_ms) {
                        service_register->pump(now_ms);
                        // Projection publish pump (L115): same tick as the
                        // registration pump (publish and pump run on the same
                        // manager pump thread -- same-thread discipline, see the
                        // client header).
                        if (position_projection) {
                            position_projection->pump(now_ms);
                        }
                    });
                logger->info("Service register: dialing "
                             + config.serviceRegisterHost + ":"
                             + std::to_string(config.serviceRegisterPort)
                             + " as world-" + std::to_string(config.worldId));
            } else {
                service_register.reset();
                logger->warning(
                    "service register degraded: config or route table invalid");
            }
        }

        // Internal-state Dashboard (DASH-1 phase 2): the data collector gathers
        // links/load (inside the manager pump's pre_tick), read by the dashboard
        // HTTP pump. Fleet reads the local fleet file face (APOLLO_FLEET_DIR).
        DashboardProcessInfo dash_info;
        dash_info.role = "world";
        dash_info.started_ms = config.bootAtMs;
        if (const char* fleet_dir = std::getenv("APOLLO_FLEET_DIR")) {
            dash_info.fleet_dir = fleet_dir;
        }
        auto dashboard_data = std::make_shared<DashboardDataCollector>(dash_info);

        std::unique_ptr<DashboardResponder> dashboard;
        if (config.dashboardPort != 0) {
            DashboardConfig dc;
            dc.host = config.dashboardHost;
            dc.port = config.dashboardPort;
            dc.token = config.dashboardToken;
            dashboard = std::make_unique<DashboardResponder>(
                std::move(dc), [dashboard_data]() {
                    return dashboard_data->render();
                });
            if (!dashboard->start()) {
                logger->error("Dashboard bind failed on " + config.dashboardHost
                              + ":" + std::to_string(config.dashboardPort));
                throw std::runtime_error("dashboard bind failed");
            }
            logger->info("Dashboard listening on " + config.dashboardHost + ":"
                         + std::to_string(dashboard->port())
                         + (config.dashboardToken.empty()
                                ? " (no token)"
                                : " (token auth)"));
        }
        // Data-source collection hangs off the manager pump's pre-tick hook
        // (shared with service_register -- compose the existing hook with
        // collection; do not override the service_register pump).
        if (dashboard_data) {
            const auto prior_pre_tick = [&server, &service_register](
                                            std::uint64_t now_ms) {
                if (service_register) {
                    service_register->pump(now_ms);
                }
            };
            server.set_manager_pre_tick(
                [&server, &dashboard_data, prior_pre_tick](
                    std::uint64_t now_ms) {
                    prior_pre_tick(now_ms);
                    if (dashboard_data) {
                        dashboard_data->collect_links(
                            server.m1Link().snapshot_links());
                        dashboard_data->collect_metrics(
                            apollo::core::metrics::MetricRegistry::instance()
                                .snapshot());
                    }
                });
        }

        // Fleet member registration (P3-4 closing batch): only go on wire when
        // machined is present; beats are driven by the main loop's one-second
        // tick, and the exit path deregisters gracefully (TTL backstop covers a
        // lost deregistration packet)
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
                self.zone_id = fleet.zone_id != 0 ? fleet.zone_id : config.worldId;
                self.service_port = config.m1Port;
                fleet_member =
                    std::make_unique<apollo::net::discovery::FleetMember>(
                        self, fleet.machined_host, fleet.machined_port,
                        fleet_transport);
                logger->info("fleet member: component="
                             + std::to_string(fleet.component_id)
                             + " zone=" + std::to_string(self.zone_id)
                             + " service_port=" + std::to_string(config.m1Port)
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
            if (dashboard) {
                dashboard->pump(fleet_now_ms());
            }
            if (fleet_member) {
                fleet_member->tick(fleet_now_ms());
            }
        }
        if (fleet_member) {
            fleet_member->stop();
        }
        if (service_register) {
            service_register->stop();
            service_register.reset();
        }
        if (position_projection) {
            position_projection->stop();
            position_projection.reset();
        }

        logger->info("Server stopped.");
        g_stop_request = nullptr;

    } catch (const std::exception& e) {
        logger->error(std::string("Error: ") + e.what());
        return 1;
    }

    return 0;
}
