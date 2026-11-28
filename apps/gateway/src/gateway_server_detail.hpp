#pragma once

#include "apollo/core/log/log_manager.h"

namespace gateway::server_detail {

// Shared log outlet for the gateway_server split units (cat=gateway_server;
// single definition in gateway_server.cpp — each split TU forwards via an
// anonymous alias so call sites stay unchanged)
apollo::core::log::Logger& glog();

} // namespace gateway::server_detail
