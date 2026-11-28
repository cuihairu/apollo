#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace apollo::core {

/// Server type enum
enum class ServerType : uint16_t {
    UNKNOWN         = 0,     // unknown type
    LOGIN_GATE      = 1,     // login gateway
    LOGIN_SERVER    = 2,     // login server
    DB_SERVER       = 3,     // database server
    GAME_GATE       = 4,     // game gateway
    NEWM_SERVER     = 5,     // auxiliary server (party/guild)
    GAME_SERVER     = 6,     // game logic server
    LOG_SERVER      = 7,     // log server
    WORLD_SERVER    = 8,     // cross-server world server
    CHAT_SERVER     = 9,     // chat server
    AGENT_SERVER    = 10,    // agent/proxy server

    // 1000+: user-defined service types
    USER_DEFINED    = 1000,
};

/// Get the server type name
inline std::string_view GetServerTypeName(ServerType type) {
    switch (type) {
        case ServerType::LOGIN_GATE:    return "LoginGate";
        case ServerType::LOGIN_SERVER:  return "LoginServer";
        case ServerType::DB_SERVER:     return "DBServer";
        case ServerType::GAME_GATE:     return "GameGate";
        case ServerType::NEWM_SERVER:   return "NewMServer";
        case ServerType::GAME_SERVER:   return "GameServer";
        case ServerType::LOG_SERVER:    return "LogServer";
        case ServerType::WORLD_SERVER:  return "WorldServer";
        case ServerType::CHAT_SERVER:   return "ChatServer";
        case ServerType::AGENT_SERVER:  return "AgentServer";
        default:                        return "Unknown";
    }
}

/// Server status enum
enum class ServerStatus : uint8_t {
    OFFLINE = 0,     // offline
    STARTING,        // starting up
    RUNNING,         // running
    STOPPING,        // stopping
    MAINTENANCE,      // under maintenance
    ERROR            // error state
};

/// Get the server status name
inline std::string_view GetServerStatusName(ServerStatus status) {
    switch (status) {
        case ServerStatus::OFFLINE:    return "Offline";
        case ServerStatus::STARTING:   return "Starting";
        case ServerStatus::RUNNING:    return "Running";
        case ServerStatus::STOPPING:   return "Stopping";
        case ServerStatus::MAINTENANCE:return "Maintenance";
        case ServerStatus::ERROR:      return "Error";
        default:                       return "Unknown";
    }
}

}  // namespace apollo::core
