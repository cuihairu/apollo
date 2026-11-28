// Machined — G-1 single-machine daemon: company directory face + discovery
// replies + supervisor face + cross-process death-event reporting
// (P3-1 batch D/E/F + G-1 close-out batch increment 1).
//
// Responsibilities: bind UDP → non-blocking receive and dispatch (member
// face ops go to DiscoveryRegistry; on the discovery face a Query gets an
// Advertise reply to Query.service_port@sender — the bootstrap path by
// which the directory is discovered, §7 UDP broadcast discovery; on the
// death face DeathSubscribe feeds the DeathNotifier subscription table) →
// periodic expire feeds the clock → death events (TTL judgements plus
// supervisor child deaths) merge and forward: log them and report via
// DeathNotify to all registered subscribers (manager-domain consumers,
// §7 "mgr registers a death listener with machined"). Single-threaded main
// loop, no internal threads — the same discipline as the discovery library's
// "caller drives on one thread" rule.
//
// Endpoint: 0.0.0.0:9600 by default (override with --port N); heartbeat
// period --interval N (milliseconds, default 1000, TTL = 3 × interval).
// Wire protocol: see modules/net/discovery.

#include "apollo/runtime/crash_capture.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/net/logpush/log_push_env.hpp"
#include "apollo/net/metricspush/metrics_push_env.hpp"
#include "apollo/net/discovery/directory_locator.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "supervisor.hpp"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace {

volatile std::sig_atomic_t g_run = 1;

void on_signal(int) {
    g_run = 0;
}

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

const char* death_kind_name(apollo::net::discovery::DeathKind kind) {
    switch (kind) {
    case apollo::net::discovery::DeathKind::TtlExpired:
        return "ttl_expired";
    case apollo::net::discovery::DeathKind::ChildDied:
        return "child_died";
    case apollo::net::discovery::DeathKind::GaveUp:
        return "gave_up";
    }
    return "unknown";
}

void log_supervisor_events(apollo::core::log::Logger& log,
                           const std::vector<machined::SupervisorEvent>& events) {
    // Message bodies no longer carry a [machined] prefix — cat=machined is rendered by console mode
    for (const auto& e : events) {
        switch (e.kind) {
        case machined::SupervisorEvent::Kind::Born:
            log.info("born " + e.name);
            break;
        case machined::SupervisorEvent::Kind::Died:
            log.info("child death " + e.name + " exit=" + std::to_string(e.exit_code));
            break;
        case machined::SupervisorEvent::Kind::Restarted:
            log.info("restart " + e.name + " (attempt " + std::to_string(e.restart_count)
                     + ")");
            break;
        case machined::SupervisorEvent::Kind::GivenUp:
            log.warning("give up " + e.name + " after " + std::to_string(e.restart_count)
                        + " restarts");
            break;
        }
    }
}

// Logging wiring (ADR-013 L1+L2): human-readable console + local structured
// file as source of truth, in parallel; push outlet = APOLLO_LOG_PUSH_ADDR
// environment wiring (logging.md §5; unset = off).
apollo::core::log::LoggerPtr initLogging() {
    auto& logs = apollo::core::log::global_log_manager();
    apollo::core::log::LogManagerConfig config;
    config.processIdentity = "machined";
    config.fileEnabled = true;
    config.fileConfig.directory = "log";
    config.fileConfig.baseName = "machined";
    config.fileConfig.structuredOutput = true;  // §5.1 structured lines (six-key fixed order)
    // L4 push outlet (logging.md §5 dual outlets): wired only when
    // APOLLO_LOG_PUSH_ADDR is non-empty (collector absent = client bounded
    // queue buffering; local file always the source of truth)
    if (auto push_client = apollo::net::logpush::make_log_push_from_env("machined")) {
        config.pushSink = [push_client](const std::string& line) {
            push_client->push(line);
        };
    }
    logs.initialize(config);
    return logs.createLogger("machined");
}

} // namespace

int main(int argc, char** argv) {
    // Before crash capture: write() lazily creates the manager with default
    // config (console only) when uninitialized; reversing the order lets the
    // default initialization override this process's file-face config
    // (initialize is idempotent and returns early)
    const auto logger = initLogging();
    // L4 metrics push outlet (logging.md §5.1 sampling stream):
    // liveness-only (an empty snapshot still preserves the proc_up liveness face)
    auto metrics_push = apollo::net::metricspush::make_metrics_push_from_env("machined");
    (void)metrics_push;
    std::uint16_t bind_port = 9600;
    std::uint32_t interval_ms = 1000;
    std::string roster_path;
    std::string run_dir;
    std::uint32_t backoff_ms = 1000;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--roster" && i + 1 < argc) {
            roster_path = argv[++i];
            continue;
        }
        if (flag == "--run-dir" && i + 1 < argc) {
            run_dir = argv[++i];
            continue;
        }
        if (i + 1 >= argc) {
            break;
        }
        const int value = std::atoi(argv[i + 1]);
        if (flag == "--port" && value > 0 && value <= 65535) {
            bind_port = static_cast<std::uint16_t>(value);
            ++i;
        } else if (flag == "--interval" && value > 0) {
            interval_ms = static_cast<std::uint32_t>(value);
            ++i;
        } else if (flag == "--backoff" && value > 0) {
            backoff_ms = static_cast<std::uint32_t>(value);
            ++i;
        }
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    namespace disco = apollo::net::discovery;

    disco::UdpFeed feed;
    if (!feed.open(bind_port, "0.0.0.0")) {
        logger->error("bind 0.0.0.0:" + std::to_string(bind_port) + " failed");
        return 1;
    }
    disco::UdpBeaconTransport reply_transport;  // Advertise reply face (unicast)
    if (!reply_transport.open()) {
        logger->error("reply transport open failed");
        return 1;
    }
    disco::DiscoveryRegistry registry(interval_ms);
    disco::DeathNotifier death_notifier(reply_transport, interval_ms);
    logger->info("listening on 0.0.0.0:" + std::to_string(feed.port())
                 + " (interval=" + std::to_string(interval_ms)
                 + "ms, ttl=" + std::to_string(registry.ttl_ms()) + "ms)");

    // Supervisor face (spawn/restart half): the roster is optional — by
    // default it is a pure directory face
    std::vector<machined::RosterEntry> roster;
    if (!roster_path.empty()) {
        if (!machined::load_roster(roster_path, roster)) {
            logger->error("roster not readable: " + roster_path);
        }
    }
    machined::Supervisor supervisor(roster, 5, backoff_ms, run_dir);
    std::vector<machined::SupervisorEvent> supervisor_events;
    supervisor.spawn_all(now_ms(), supervisor_events);
    log_supervisor_events(*logger, supervisor_events);
    supervisor_events.clear();

    std::uint64_t last_expire_ms = now_ms();
    std::size_t last_count = 0;
    while (g_run != 0) {
        const std::uint64_t now = now_ms();

        supervisor.poll(now, supervisor_events);
        log_supervisor_events(*logger, supervisor_events);
        // Death event merge (increment 1): supervisor child death →
        // DeathNotify report (entries declaring a component_id go on the
        // wire; zero = not enrolled, log only; the zone column travels in
        // the same envelope — the reverse-lookup key for §6 death-row
        // window disposition, consumed in the manager domain)
        for (const auto& e : supervisor_events) {
            if (e.component_id == 0) {
                continue;
            }
            if (e.kind == machined::SupervisorEvent::Kind::Died) {
                disco::MemberId dead;
                dead.component_id = e.component_id;
                dead.zone_id = e.zone_id;
                death_notifier.notify(dead, disco::DeathKind::ChildDied,
                                      static_cast<std::uint32_t>(e.exit_code));
            } else if (e.kind == machined::SupervisorEvent::Kind::GivenUp) {
                disco::MemberId dead;
                dead.component_id = e.component_id;
                dead.zone_id = e.zone_id;
                death_notifier.notify(dead, disco::DeathKind::GaveUp, 0);
            }
        }
        supervisor_events.clear();

        std::uint8_t buf[disco::kWireSize];
        std::string sender_host;
        std::uint16_t sender_port = 0;
        while (feed.try_receive(buf, sender_host, sender_port)) {
            disco::WirePacket p;
            if (!disco::WirePacket::decode_from(buf, p)) {
                logger->warning("dropped malformed packet");
                continue;
            }
            if (p.op == disco::Op::Query) {
                // Discovery face: Advertise reply to Query.service_port@sender
                // (reply-port semantics: see directory_locator.hpp)
                disco::WirePacket adv;
                adv.op = disco::Op::Advertise;
                adv.component_id = disco::kDirectoryComponentId;
                adv.service_port = feed.port();
                std::uint8_t abuf[disco::kWireSize];
                adv.encode_to(abuf);
                if (p.service_port != 0 &&
                    reply_transport.send_to(sender_host, p.service_port, abuf)) {
                    logger->info("advertised to " + sender_host + ":"
                                 + std::to_string(p.service_port));
                }
                continue;
            }
            if (p.op == disco::Op::DeathSubscribe) {
                // Death face: subscription registration/refresh (idempotent;
                // notifications go back to sender:service_port)
                if (death_notifier.on_subscribe(p.component_id, p.service_port,
                                                sender_host, now)) {
                    logger->info("death subscriber component="
                                 + std::to_string(p.component_id) + "@" + sender_host
                                 + ":" + std::to_string(p.service_port));
                }
                continue;
            }
            if (!registry.on_packet(buf, now)) {
                logger->warning("dropped packet (op="
                                + std::to_string(static_cast<int>(p.op)) + ")");
            }
        }

        if (now - last_expire_ms >= interval_ms) {  // Clock-feed cadence = heartbeat period
            registry.expire(now);
            death_notifier.expire(now);
            last_expire_ms = now;
        }

        for (const auto& death : registry.drain_deaths()) {
            logger->warning("death component=" + std::to_string(death.component_id)
                            + " zone=" + std::to_string(death.zone_id)
                            + " port=" + std::to_string(death.service_port));
            death_notifier.notify(death, disco::DeathKind::TtlExpired, 0);
        }
        const std::size_t count = registry.member_count();
        if (count != last_count) {
            logger->info("members=" + std::to_string(count));
            // Member identity rides along (P3-4 close-out batch: directory
            // view = real topology; company members register via FleetMember
            // heartbeat, which is how they become visible on the machined side)
            for (const auto& entry : registry.members()) {
                logger->info("  member component="
                             + std::to_string(entry.member.component_id)
                             + " zone=" + std::to_string(entry.member.zone_id)
                             + " port="
                             + std::to_string(entry.member.service_port));
            }
            last_count = count;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    logger->info("shutting down");
    supervisor.terminate_all();
    return 0;
}
