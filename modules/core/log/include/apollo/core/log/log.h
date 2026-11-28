#pragma once

/**
 * @file log.h
 * @brief Unified header for the Apollo logging system
 *
 * Features:
 * - Multiple log levels (Debug, Info, Warning, Error, Critical)
 * - Multiple appenders (console, file)
 * - Log file rotation (by size, by date)
 * - Thread safe
 * - Convenient logging macros
 *
 * Basic usage:
 * @code
 * #include "apollo/core/log/log.h"
 *
 * int main() {
 *     // Initialize the logging system
 *     apollo::core::log::LogManagerConfig config;
 *     config.consoleEnabled = true;
 *     config.fileEnabled = true;
 *     config.fileConfig.baseName = "logs/app";
 *     config.fileConfig.rotationMode = apollo::core::log::LogRotationMode::ByBoth;
 *     apollo::core::log::LogManager::instance().initialize(config);
 *
 *     // Log with macros
 *     APOLLO_LOG_INFO("Application started");
 *     APOLLO_LOG_ERROR_F("Error code: %d", errorCode);
 *
 *     // Or use a logger directly
 *     auto logger = apollo::core::log::LogManager::instance().getDefaultLogger();
 *     logger->info("Direct log message");
 *
 *     return 0;
 * }
 * @endcode
 */

#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include "apollo/core/log/appender.h"
#include "apollo/core/log/logger.h"
#include "apollo/core/log/logger.hpp"
#include "apollo/core/log/console_appender.h"
#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/log_manager.h"
