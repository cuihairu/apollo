#pragma once

// Internal exports shared by the CellApp split implementation units (LAY-001) —
// private to the implementation units, kept out of the public install header;
// the single definition lives in cell_app.cpp.
namespace apollo::core::log {
class Logger;
}

namespace world_app::cell_detail {

// Library-side log export: cat=world_app (§5.1 cat= retrieval key; the main program already wires the file sink)
apollo::core::log::Logger& world_log();

} // namespace world_app::cell_detail
