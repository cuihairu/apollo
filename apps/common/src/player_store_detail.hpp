#pragma once

#include "apollo/core/log/log_manager.h"

namespace player_store::store_detail {

// Shared log outlet for the player_store split units (cat=base_server; single definition
// in player_store.cpp - each split TU forwards via an anonymous namespace so call sites
// stay unchanged)
apollo::core::log::Logger& blog();

} // namespace player_store::store_detail
