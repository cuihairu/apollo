#pragma once

#include <memory>

// Cell executor standalone entry (this slice: the minimal runnable skeleton of
// the executor process boundary + the migrated-out simulation loop). Batch
// (circled) has already extracted the simulation kernel from WorldApp into
// CellApp; this surface turns the executor runtime assembly out of the shared
// binary's inline role branch into an explicitly standalone-launchable entry,
// for reuse by the real cellapp executable process boundary.
//
// Process boundary: the cellServer binary compiles only executor-side sources
// (cell_app/m1_link_server/cell_register_client + protocol codec), and does
// not compile the WorldApp management shell -- the executor process no longer
// carries the world management/registration/topology/capacity management duty
// code. world no longer keeps the --role=cell delegation (L104 close-out slice
// one), cellServer is the sole executor entry; the executor assembly source =
// run_cell_entry_body (declared here + defined in cell_main.cpp).

namespace apollo {
namespace core {
namespace log {
class Logger;
}
} // namespace core
} // namespace apollo

namespace world_app {

// Run the cell executor and return the process exit code (cellServer standalone
// entry). Semantics: CellApp kernel + intent-only M1 acceptance surface (when
// eval/orchestration/drain callbacks are absent, dispatch checks for null and
// rejects) + optional World registration dial-out (--register-*) + optional
// machined registration (--machined-*). Self-contained logging/crash capture/
// config parsing (no dependency on the manager shell).
int run_cell_entry(int argc, char* argv[]);

// Executor assembly and main loop (excluding logging/crash capture/signal
// registration -- those are the caller's responsibility). The logger is
// injected by the caller: the cellServer standalone entry builds its own cell
// logger. Signal handling and this process's shutdown surface are assembled
// inside this function (overriding any existing caller registrations, with no
// race window -- signal registration runs single-threaded before assembly).
int run_cell_entry_body(int argc, char* argv[],
                        const std::shared_ptr<apollo::core::log::Logger>& logger);

} // namespace world_app
