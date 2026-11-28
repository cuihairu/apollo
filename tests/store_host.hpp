#pragma once

// Standalone PlayerStore host stand-in (L19 data-ownership switchover test
// surface): the store M1 surface and anchor full-re-report surface assembled
// under the same contract (aligned with apps/base/src/main.cpp), replacing the
// original WorldApp host slot. The periodic pump is driven by the test-side
// pump_until loop (same as the base main loop: report at startup + refresh
// every interval, with idempotent intake).

#include "player_store/player_store.hpp"
#include "apollo/game/session/fleet_recovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

struct StoreHost {
    std::unique_ptr<player_store::PlayerStore> store;
    apollo::net::discovery::UdpBeaconTransport transport;
    std::unique_ptr<apollo::game::session::FleetReporter> reporter;
    std::uint32_t zone_id = 0;
    std::uint64_t report_interval_ms = 0;
    std::chrono::steady_clock::time_point last_report{};

    // report_port = 0 → no reporting surface (pure store host). When enabled,
    // a component id is mandatory (FleetReporter rejects 0). Construction
    // starts and reports immediately (full re-report in the recovery phase).
    StoreHost(player_store::PlayerStoreConfig store_config,
              std::uint16_t report_port, std::uint64_t component_id,
              std::uint32_t zone, std::uint64_t interval_ms)
        : zone_id(zone), report_interval_ms(interval_ms) {
        store = std::make_unique<player_store::PlayerStore>(std::move(store_config));
        store->start();
        if (report_port != 0) {
            if (component_id == 0)
                throw std::runtime_error("StoreHost report component id required");
            if (!transport.open())
                throw std::runtime_error("StoreHost report transport did not open");
            reporter = std::make_unique<apollo::game::session::FleetReporter>(
                component_id, zone_id,
                [this, report_port](const std::uint8_t* data, std::size_t len) {
                    return transport.send_bytes("127.0.0.1", report_port, data, len);
                });
            pump();
        }
    }

    // Periodic full re-report pump: send only when >= interval has elapsed since
    // the last report (0 = report only once at startup).
    void pump() {
        if (!reporter) return;
        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - last_report)
                               .count();
        if (since < static_cast<std::int64_t>(report_interval_ms)) return;
        (void)reporter->report_full(
            player_store::collect_mirror_entries(*store, zone_id));
        last_report = std::chrono::steady_clock::now();
    }

    // Reporting surface teardown (dead-topology drill: once reporting stops,
    // intake restore-not-kick must not resurrect it).
    void stop_reports() {
        reporter.reset();
        transport.close();
    }

    ~StoreHost() {
        stop_reports();
        if (store) store->stop();
    }
};
