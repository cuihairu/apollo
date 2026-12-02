#include "database/client.hpp"
#include "login/m1_service_register_client.hpp"
#include "base/player_store_eligibility_view.hpp"
#include "base/squad_validation_service.hpp"
#include "base/world_squad_client.hpp"
#include "player_store/player_store.hpp"
#include "apollo/game/session/fleet_recovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"

#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {
volatile std::sig_atomic_t run = 1;
void onSignal(int) { run = 0; }
std::uint16_t port(const std::string& text, bool ephemeral = false) {
    unsigned value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || (!value && !ephemeral) || value > 65535)
        throw std::runtime_error("invalid port");
    return static_cast<std::uint16_t>(value);
}
std::uint64_t positive(const std::string& text, const char* what) {
    unsigned long long value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value == 0)
        throw std::runtime_error(std::string("invalid ") + what);
    return value;
}
}

int main(int argc, char** argv) {
    try {
        player_store::PlayerStoreConfig config;
        config.host = "127.0.0.1";
        config.m1Enabled = true;
        config.m1Port = 9201;
        config.m1SelfName = "base";
        config.dataDir.clear();
        config.journalPath.clear();
        config.m1RouteJson = APOLLO_SERVICE_ROUTE_JSON;
        database::ClientConfig storage;
        storage.route_json = config.m1RouteJson;
        // Anchor full re-report face (L19 data ownership switch: migrated in
        // from WorldApp).
        // --report-port 0 = off; when on, the component id is mandatory
        // (wire rejects 0).
        std::string reportHost = "127.0.0.1";
        std::uint16_t reportPort = 0;
        std::uint64_t reportComponent = 0;
        std::uint32_t reportZone = 0;
        std::uint64_t reportIntervalMs = 0;
        // Login service-register dial (L123 dial sub-slice): port 0 = off.
        // Base has no built-in numeric identity — when registration is on,
        // the logical id must be given explicitly (--service-logical-id).
        std::string serviceRegisterHost = "127.0.0.1";
        std::uint16_t serviceRegisterPort = 0;
        std::uint64_t serviceLogicalId = 0;
        // Squad acceptance reroute (batch ④, 04 §4.3): dial the World M1
        // management face as the squad validation Base; port 0 = off.
        std::string squadLinkHost = "127.0.0.1";
        std::uint16_t squadLinkPort = 0;
        std::uint64_t squadBaseId = 0;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--help" || arg == "-h") {
                std::cout << "base [--host IP] [--port N] [--id NAME] "
                             "[--database-host IP] [--database-port N] [--database-id NAME] [--route-json PATH] "
                             "[--report-host IP] [--report-port N] [--report-component-id N] "
                             "[--report-zone-id N] [--report-interval-ms N] "
                             "[--service-register-host IP] [--service-register-port N] "
                             "[--service-logical-id N] "
                             "[--squad-link-host IP] [--squad-link-port N] [--squad-base-id N]\n";
                return 0;
            }
            if (i + 1 == argc) throw std::runtime_error("missing option value");
            const std::string value = argv[++i];
            if (arg == "--host") config.host = value;
            else if (arg == "--port") config.m1Port = port(value, true);
            else if (arg == "--id") config.m1SelfName = storage.self_name = value;
            else if (arg == "--database-host") storage.host = value;
            else if (arg == "--database-port") storage.port = port(value);
            else if (arg == "--database-id") storage.peer_name = value;
            else if (arg == "--route-json") config.m1RouteJson = storage.route_json = value;
            else if (arg == "--report-host") reportHost = value;
            else if (arg == "--report-port") reportPort = port(value, true);
            else if (arg == "--report-component-id") reportComponent = positive(value, "report component id");
            else if (arg == "--report-zone-id") reportZone = static_cast<std::uint32_t>(positive(value, "report zone id"));
            else if (arg == "--report-interval-ms") reportIntervalMs = positive(value, "report interval");
            else if (arg == "--service-register-host") serviceRegisterHost = value;
            else if (arg == "--service-register-port") serviceRegisterPort = port(value, true);
            else if (arg == "--service-logical-id") serviceLogicalId = positive(value, "service logical id");
            else if (arg == "--squad-link-host") squadLinkHost = value;
            else if (arg == "--squad-link-port") squadLinkPort = port(value, true);
            else if (arg == "--squad-base-id") squadBaseId = positive(value, "squad base id");
            else throw std::runtime_error("unknown option: " + arg);
        }
        if (reportPort != 0 && reportComponent == 0)
            throw std::runtime_error("--report-component-id required when fleet reporting enabled");
        if (serviceRegisterPort != 0 && serviceLogicalId == 0)
            throw std::runtime_error("--service-logical-id required when service register enabled");
        if (squadLinkPort != 0 && squadBaseId == 0)
            throw std::runtime_error("--squad-base-id required when squad link enabled");
        apollo::core::log::LogManagerConfig logging;
        logging.processIdentity = config.m1SelfName;
        apollo::core::log::global_log_manager().initialize(logging);
        apollo::runtime::init_crash_capture(argc, argv, "base");
        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);
        player_store::PlayerStore base(config, database::makeClient(storage));
        base.start();
        if (!base.m1_listen_port()) throw std::runtime_error("Base listener unavailable");
        std::cout << "base ready port=" << base.m1_listen_port() << std::endl;

        // Login service-register dial (L123 dial sub-slice): assembly failure
        // degrades to a warning without blocking startup (the same convention
        // as the cell register face / World management side); the pump is
        // driven inside the main loop's 20ms beat.
        std::unique_ptr<login::M1ServiceRegisterClient> serviceRegister;
        if (serviceRegisterPort != 0) {
            login::M1ServiceRegisterClientConfig src;
            src.login_host = serviceRegisterHost;
            src.login_port = serviceRegisterPort;
            src.service_kind = login::kServiceKindBase;
            src.logical_id = serviceLogicalId;
            src.advertise_host = config.host;
            src.advertise_port = base.m1_listen_port();
            src.route_json = config.m1RouteJson;
            src.self_name = "base-" + std::to_string(serviceLogicalId);
            serviceRegister = login::makeM1ServiceRegisterClient(std::move(src));
            if (serviceRegister->start()) {
                std::cout << "base service register: dialing " << serviceRegisterHost
                          << ":" << serviceRegisterPort << " as base-"
                          << serviceLogicalId << std::endl;
            } else {
                serviceRegister.reset();
                std::cerr << "base service register degraded: config or route table invalid"
                          << std::endl;
            }
        }

        // Squad acceptance reroute (batch ④): the eligibility stamp + 976
        // issuance face above the dumb-pipe link. Assembly failure degrades
        // to a warning (Windows stub / invalid route table), the pump rides
        // the main loop's 20ms beat — the same convention as the register
        // dial above. The view holds the store by reference; `base` outlives
        // both.
        base::PlayerStoreEligibilityView squadView{base};
        std::unique_ptr<base::WorldSquadClient> squadLink;
        std::unique_ptr<base::SquadValidationService> squadValidation;
        if (squadLinkPort != 0) {
            base::WorldSquadClientConfig squadConfig;
            squadConfig.world_host = squadLinkHost;
            squadConfig.world_port = squadLinkPort;
            squadConfig.base_id = squadBaseId;
            squadConfig.route_json = config.m1RouteJson;
            squadLink = base::makeWorldSquadClient(std::move(squadConfig));
            if (squadLink->start()) {
                base::SquadValidationServiceConfig svcConfig;
                svcConfig.base_id = squadBaseId;
                squadValidation = std::make_unique<base::SquadValidationService>(
                    *squadLink, squadView, svcConfig);
                std::cout << "base squad link: dialing world " << squadLinkHost
                          << ":" << squadLinkPort << " as base-squad-"
                          << squadBaseId << std::endl;
            } else {
                squadLink.reset();
                std::cerr << "base squad link degraded: config or route table invalid"
                          << std::endl;
            }
        }
        const auto steady_now_ms = [] {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };

        // Recovery-phase full re-report (P3-1 increment ③): report at startup
        // + periodic refresh (idempotent intake; interval 0 = the startup
        // report only). The bearer-domain zone is given by deployment.
        apollo::net::discovery::UdpBeaconTransport reportTransport;
        std::unique_ptr<apollo::game::session::FleetReporter> reporter;
        if (reportPort != 0) {
            if (!reportTransport.open())
                throw std::runtime_error("Base fleet report transport unavailable");
            reporter = std::make_unique<apollo::game::session::FleetReporter>(
                reportComponent, reportZone,
                [&reportTransport, &reportHost, reportPort](const std::uint8_t* data, std::size_t len) {
                    return reportTransport.send_bytes(reportHost, reportPort, data, len);
                });
            (void)reporter->report_full(
                player_store::collect_mirror_entries(base, reportZone));
            std::cout << "base fleet report: component=" << reportComponent
                      << " zone=" << reportZone << " -> " << reportHost << ":"
                      << reportPort << " (interval " << reportIntervalMs << "ms)" << std::endl;
        }
        auto lastReport = std::chrono::steady_clock::now();
        while (run) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (serviceRegister) serviceRegister->pump(steady_now_ms());
            if (squadLink) squadLink->pump(steady_now_ms());
            if (reporter && reportIntervalMs != 0) {
                const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - lastReport)
                                       .count();
                if (since >= static_cast<std::int64_t>(reportIntervalMs)) {
                    lastReport = std::chrono::steady_clock::now();
                    (void)reporter->report_full(
                        player_store::collect_mirror_entries(base, reportZone));
                }
            }
        }
        reporter.reset();
        reportTransport.close();
        squadValidation.reset();
        if (squadLink) {
            squadLink->stop();
            squadLink.reset();
        }
        if (serviceRegister) {
            serviceRegister->stop();
            serviceRegister.reset();
        }
        base.stop();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "base startup/service failure: " << error.what() << '\n';
        return 1;
    }
}
