#include "admin/serve.hpp"

#include "admin/alert_notifier.hpp"
#include "admin/alert_webhook.hpp"
#include "admin/metrics_hub.hpp"
#include "admin/metrics_http.hpp"

#include "apollo/net/http/rest_client.h"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)

// Real implementation of the exporter intake surface (POSIX): zero internal
// threads -- intake (link pump) and egress (HTTP pump) both run inside the
// host's serve-loop tick, single writer.
//
// Disconnect degradation (logging.md §5): if admin dies, every process's push
// surface drops ticks without crashing (kDroppable, no queue; the send surface
// is proven by testing); if this side restarts, the peer's backoff redial
// restores things naturally, and snapshots are self-contained (latest wins, no
// back-delivery); if a scrape drops, the hub has already aggregated and the
// next pull recovers.

#ifndef APOLLO_ADMIN_CONTRACT_ROUTE_JSON
#define APOLLO_ADMIN_CONTRACT_ROUTE_JSON ""
#endif

namespace apollo::admin {

namespace {

namespace link = apollo::net::link;
namespace wire = apollo::net::wire;

using apollo::contract::gen::MsgId;

constexpr std::uint16_t id_of(MsgId id) {
    return static_cast<std::uint16_t>(id);
}

volatile std::sig_atomic_t g_run = 1;

void on_signal(int) {
    g_run = 0;
}

// Monotonic milliseconds (the serve pump's beat; same contract as the
// kernel-injected clock)
std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

}  // namespace

int run_serve(const ServeOptions& options) {
    const std::string route_path = !options.route_json.empty()
                                       ? options.route_json
                                       : APOLLO_ADMIN_CONTRACT_ROUTE_JSON;
    link::RouteTable table;
    {
        std::ifstream in(route_path, std::ios::binary);
        std::ostringstream buffer;
        if (!in) {
            std::cerr << "admin serve: route json not found: " << route_path
                      << std::endl;
            return 1;
        }
        buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
        if (!link::load_route_table_json(buffer.str(), table)) {
            std::cerr << "admin serve: bad route json: " << route_path << std::endl;
            return 1;
        }
#else
        (void)table;
        std::cerr << "admin serve: link json support unavailable" << std::endl;
        return 1;
#endif
    }

    // Intake link before egress (9106 comes up but 9107 fails = an assembly
    // error made visible)
    link::LinkManagerConfig mc;
    mc.self_name = "admin";
    mc.route_version = link::route_version_from_hash(table.schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
    link::LinkManager manager(mc);

    link::EndpointConfig ep;
    ep.name = "metrics";  // Dial-target alias for each process's active
                          // endpoint
    ep.host = options.host;
    ep.port = options.port;
    ep.role = link::EndpointRole::kPassive;
    if (!manager.add_endpoint(ep)) {
        std::cerr << "admin serve: cannot bind " << options.host << ":" << options.port
                  << std::endl;
        return 1;
    }

    MetricsHubConfig hub_config;
    hub_config.stale_ms = options.stale_ms;
    MetricsHub hub(hub_config);

    MetricsHttpConfig http_config;
    http_config.host = options.http_host;
    http_config.port = options.http_port;
    MetricsHttp http(http_config, hub);
    if (!http.start()) {
        std::cerr << "admin serve: cannot bind http " << options.http_host << ":"
                  << http_config.port << std::endl;
        return 1;
    }

    // Alert notifier minimal surface (§5.2 layer B kernel): rules come from
    // the APOLLO_ALERT_RULES env (empty by default = no evaluation, zero
    // overhead); the default egress is the cat=alert structured line (local
    // evidence trail). Webhook egress surface (§5.2 (1)(4)(5)): APOLLO_WEBHOOK_URL
    // set at assembly time enables it, dual egress -- the event body still
    // lands in the local line + is enqueued for the webhook (a worker thread
    // delivers it; the serve tick never blocks on HTTP); secrets/env values
    // never reach the logs.
    AlertNotifier notifier;
    notifier.set_rules(parse_alert_rules(std::getenv("APOLLO_ALERT_RULES")
                                             ? std::getenv("APOLLO_ALERT_RULES")
                                             : ""));

    const AlertWebhookConfig webhook_config = parse_webhook_config();
    std::unique_ptr<AlertWebhook> webhook;
    if (!webhook_config.url.empty()) {
        webhook = std::make_unique<AlertWebhook>(webhook_config);
        webhook->start();
        notifier.set_sink([&webhook](const AlertEvent& event) {
            std::cerr << alert_log_line(event) << std::endl;  // Local evidence
                                                              // trail as usual
            webhook->send(event);
        });
        std::cerr << "alert webhook enabled (target host: "
                  << apollo::net::http::RestTemplate::hostOf(webhook_config.url)
                  << ")" << std::endl;  // Host only -- (4) secrets/tokens never
                                        // enter the logs
    }

    // The intake assembly follows each peer coming online (fan-in surface);
    // the handler serves only 931 -- the snapshot body enters the store
    // verbatim (proc/body kept faithful), aggregation/rendering live on the
    // egress surface
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> rejected{0};
    manager.set_peer_listener([&](link::InterServerLink& peer) {
        auto& dispatcher = peer.dispatcher();
        dispatcher.set_route_table(&table);
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(id_of(MsgId::metrics_snapshot),
                               [&](std::uint16_t, const std::uint8_t* data,
                                   std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(
                                           id_of(MsgId::metrics_snapshot), data, size,
                                           fields) ||
                                       fields.size() < 2) {
                                       ++rejected;
                                       return;
                                   }
                                   const auto t = now_ms();
                                   notifier.observe(fields[0].text, fields[1].text, t);
                                   hub.ingest(std::move(fields[0].text),
                                               std::move(fields[1].text), t);
                                   ++received;
                               });
    });

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::cout << "admin serve: metrics link on " << options.host << ":"
              << manager.endpoint_port("metrics")
              << ", http on " << options.http_host << ":" << http.port()
              << std::endl;
    while (g_run != 0) {
        const auto t = now_ms();
        manager.pump(t);
        http.pump(t);
        // Proc liveness alert (apollo_proc_up<1, L8): the up state comes from
        // the hub's egress-surface criteria (proc_up is synthesized on the
        // egress surface and is not part of the pushed body); each tick the
        // liveness state feeds the built-in rule -- silence/rate cap shared
        // with the rule surface
        for (const auto& [proc, up] : hub.proc_states(t)) {
            notifier.observe_liveness(proc, up, t);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    http.stop();

    std::cerr << "serve: received=" << received.load()
              << " rejected=" << rejected.load()
              << " procs=" << hub.procs()
              << " hub_rejected=" << hub.rejected()
              << " alerts_fired=" << notifier.fired()
              << " alerts_dropped=" << notifier.dropped()
              << " http_served=" << http.served()
              << " http_aborted=" << http.aborted() << std::endl;
    return 0;
}

}  // namespace apollo::admin

#else  // _WIN32

#include <iostream>

namespace apollo::admin {

int run_serve(const ServeOptions& /*options*/) {
    // The link TCP base is out of scope for this batch (POSIX only): serve is
    // unavailable on Windows; the aggregation/rendering surface is unaffected.
    std::cerr << "admin serve: requires the link TCP base (POSIX only)"
              << std::endl;
    return 1;
}

}  // namespace apollo::admin

#endif  // !_WIN32
