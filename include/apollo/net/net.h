#pragma once

/**
 * @file net.h
 * @brief Apollo network abstraction layer umbrella header
 *
 * Provides network interfaces independent of any specific network library
 * implementation. Supports multiple backends: SSEngine/SDNet, Boost.Asio,
 * libuv, etc.
 *
 * Defaults to the native network implementation (Winsock2/epoll).
 */

#include "apollo/net/connection.h"
#include "apollo/net/session.h"
#include "apollo/net/session_factory.h"
#include "apollo/net/packet_parser.h"
#include "apollo/net/listener.h"
#include "apollo/net/connector.h"
#include "apollo/net/network_manager.h"

namespace apollo {
namespace net {

/**
 * @brief Create the default network manager instance
 *
 * Picks the network library implementation from the compile options:
 * - APOLLO_USE_NATIVE: native network implementation (default)
 * - APOLLO_USE_SDNET: SSEngine/SDNet
 * - APOLLO_USE_ASIO: Boost.Asio
 * - APOLLO_USE_LIBUV: libuv
 *
 * @return Network manager pointer
 */
NetworkManagerPtr createNetworkManager();

/**
 * @brief Set the default network manager type
 *
 * @param type Network library type ("native", "sdnet", "asio", "libuv")
 */
void setNetworkBackend(const std::string& type);

/**
 * @brief Get the current network backend name
 */
const std::string& getNetworkBackend();

} // namespace net
} // namespace apollo
