#pragma once
//
// Collector receive face (L4: the logging.md §5 collector form -- the
// receiving end of the push channel). net dependencies are isolated in this
// unit: the logger shell (scan/follow retrieval face) keeps zero link
// dependencies, and the serve subcommand enters the M1 face through here.
//

#include <cstdint>
#include <string>

namespace logger {

struct ServeOptions {
    std::string host = "0.0.0.0";
    std::uint16_t port = 9102;    // M1 passive listen port (fleet contract: 9102)
    std::string archive_dir = "log/pushed";  // archive dir (scan/follow can read directly)
    std::string route_json;       // empty = build-time default (CMake-injected generated path)
};

// Blocking receive: the M1 passive endpoint takes 930 structured lines and
// archives the raw line at <archive_dir>/collector_<date>.log (daily rotation +
// retention cleanup, ArchiveWriter -- the §5 collector "disk rotation" duty;
// faithful passthrough, same as follow; the in-line proc= key identifies the
// process itself; the retrieval face reads *.log in directory order, which is
// chronological order). SIGINT/SIGTERM exits, with the receive summary on
// stderr. Returns the process exit code.
int run_serve(const ServeOptions& options);

} // namespace logger
