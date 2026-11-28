#pragma once

#include "apollo/core/log/log_manager.h"

namespace world_app::detail {

// Shared log outlet for the world_app split units (cat=world_app; single
// definition lives in world_app.cpp -- each split TU forwards through here so
// call sites stay unchanged)
apollo::core::log::Logger& world_log();

} // namespace world_app::detail
