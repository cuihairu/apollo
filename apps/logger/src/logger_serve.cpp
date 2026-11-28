#include "logger/serve.hpp"

#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/link/route_table.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "logger/archive_writer.hpp"
#include "logger/bi_tap.hpp"
#include "logger/structured_line.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)

// Real implementation of the collector receive face (POSIX): zero internal
// threads -- receive and archiving both run inside a tick of the host serve
// loop (manager pump -> dispatch handler -> raw line to disk, single writer).
//
// Disconnect degradation (logging.md §5): if the collector dies, every process
// just writes locally (bounded queue buffering on the send face + redelivery
// after reconnect); if this end restarts, peers redial with backoff and
// recover automatically, and archiving resumes appending.

#ifndef APOLLO_LOGGER_CONTRACT_ROUTE_JSON
#define APOLLO_LOGGER_CONTRACT_ROUTE_JSON ""
#endif

namespace logger {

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

// Monotonic milliseconds (serve pump tick; same contract as the
// kernel-injected clock)
std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

int run_serve(const ServeOptions& options) {
    const std::string route_path =
        !options.route_json.empty() ? options.route_json : APOLLO_LOGGER_CONTRACT_ROUTE_JSON;
    link::RouteTable table;
    {
        std::ifstream in(route_path, std::ios::binary);
        std::ostringstream buffer;
        if (!in) {
            std::cerr << "logger serve: route json not found: " << route_path << std::endl;
            return 1;
        }
        buffer << in.rdbuf();
#if APOLLO_NET_LINK_HAS_JSON
        if (!link::load_route_table_json(buffer.str(), table)) {
            std::cerr << "logger serve: bad route json: " << route_path << std::endl;
            return 1;
        }
#else
        (void)table;
        std::cerr << "logger serve: link json support unavailable" << std::endl;
        return 1;
#endif
    }

    // Archiving comes before the link (a receive face that comes up but cannot
    // reach disk = assembly error made visible). Daily rotation + retention
    // cleanup (the logging.md §5 collector "disk rotation" duty landed here;
    // rotation semantics reuse the existing FileAppender ones -- close the old
    // file, open the new one under its current-day name, no rename; the
    // retention count is tunable via APOLLO_LOGGER_ARCHIVE_MAX_FILES, default
    // 30 files, <=0 disables cleanup).
    ArchiveWriter::Config archive_config;
    archive_config.directory = options.archive_dir;
    archive_config.max_files =
        max_files_from_env(std::getenv("APOLLO_LOGGER_ARCHIVE_MAX_FILES"));
    ArchiveWriter archive(archive_config);
    if (!archive.open()) {
        return 1;
    }

    link::LinkManagerConfig mc;
    mc.self_name = "logger";
    mc.route_version = link::route_version_from_hash(table.schema_hash());
        mc.compat_route_versions = link::compat_route_versions_from_env();
    link::LinkManager manager(mc);

    link::EndpointConfig ep;
    ep.name = "apps";  // this end's listen key (peers register under their own declared names)
    ep.host = options.host;
    ep.port = options.port;
    ep.role = link::EndpointRole::kPassive;
    if (!manager.add_endpoint(ep)) {
        std::cerr << "logger serve: cannot bind " << options.host << ":" << options.port
                  << std::endl;
        return 1;
    }

    // BI tap (logging.md §5 collector duty -- the BI bypass from
    // attribute-sync §8.2): assembled from env (off by default); an
    // off-budget bypass -- an open failure degrades to a warning without
    // blocking startup, a write failure closes the tap with a counter, and
    // the archive main path is unaffected.
    apollo::logger::BiTapConfig bi_config = apollo::logger::bi_tap_config_from_env();
    apollo::logger::BiTap bi_tap(bi_config);
    if (!bi_config.dir.empty() && !bi_tap.open()) {
        std::cerr << "logger serve: BI tap disabled (cannot open "
                  << bi_config.dir << "/bi.log)" << std::endl;
    }

    // Receive wiring happens as peers come online (fan-out face); the handler
    // only registers 930 -- the raw line is archived (faithful passthrough,
    // same as follow), and parsing exists purely for accounting
    // (skipped = non-structured line).
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<std::uint64_t> skipped{0};
    manager.set_peer_listener([&](link::InterServerLink& peer) {
        auto& dispatcher = peer.dispatcher();
        dispatcher.set_route_table(&table);
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(id_of(MsgId::logger_line_push),
                               [&](std::uint16_t, const std::uint8_t* data,
                                   std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(
                                           id_of(MsgId::logger_line_push), data, size,
                                           fields) ||
                                       fields.empty()) {
                                       ++rejected;
                                       return;
                                   }
                                   const std::string line = std::move(fields[0].text);
                                   StructuredLine record;
                                   const bool structured =
                                       parse_structured_line(line, &record);
                                   if (!structured) {
                                       ++skipped;
                                   }
                                   // Flush per line: durability first on the
                                   // collection face (fleet log rates are low,
                                   // so the cost is negligible) -- a hard kill
                                   // cannot swallow buffered lines, and
                                   // scan/follow see them immediately (same
                                   // contract as the §5 local-file source of
                                   // truth).
                                   archive.write_line(line);
                                   if (structured) {
                                       // BI bypass sits after the archive main
                                       // path (off-budget: no tap state can
                                       // affect archiving)
                                       bi_tap.observe(line, record.cat);
                                   }
                                   ++received;
                               });
    });

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::cout << "logger serve: listening on " << options.host << ":" << manager.endpoint_port("apps")
              << ", archive " << options.archive_dir << "/collector_<date>.log"
              << " (max_files="
              << archive_config.max_files << ")" << std::endl;
    while (g_run != 0) {
        manager.pump(now_ms());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    archive.flush();

    std::cerr << "serve: received=" << received.load() << " rejected=" << rejected.load()
              << " skipped=" << skipped.load()
              << " bi_exported=" << bi_tap.exported()
              << " bi_sampled_out=" << bi_tap.sampled_out()
              << " bi_failed=" << bi_tap.failed() << std::endl;
    return 0;
}

} // namespace logger

#else // _WIN32

#include <iostream>

namespace logger {

int run_serve(const ServeOptions& /*options*/) {
    // The link TCP base is out of this batch (POSIX only): serve is
    // unavailable on Windows; the retrieval face (scan/follow) is unaffected.
    std::cerr << "logger serve: requires the link TCP base (POSIX only)" << std::endl;
    return 1;
}

} // namespace logger

#endif // !_WIN32
