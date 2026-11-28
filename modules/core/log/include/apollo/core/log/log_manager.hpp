#pragma once

// .hpp alternate-spelling entry point (the only remaining spelling after the
// P0-6 dual-tree convergence): directly forwards to the live implementation;
// no local type declarations remain (the ODR violation from duplicate class
// definitions was eliminated along with the deletion of the legacy in-memory
// log_manager.hpp/.cpp).
#include "apollo/core/log/log_manager.h"

// Re-export convenience macros
#define APOLLO_LOG() apollo::core::log::LogManager::instance().getDefaultLogger()
#define APOLLO_LOG_GET(name) apollo::core::log::LogManager::instance().getLogger(name)
