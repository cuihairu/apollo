#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace apollo {
namespace protocol {

//==============================================================================
// Message type definitions
//==============================================================================

enum class MessageType : uint16_t {
    // Login
    LOGIN_REQUEST           = 0x0001,
    LOGIN_RESPONSE          = 0x0002,
    LOGOUT_NOTIFY           = 0x0003,

    // Gateway
    GATEWAY_ASSIGN_REQUEST  = 0x0010,
    GATEWAY_ASSIGN_RESPONSE = 0x0011,
    GATEWAY_HEARTBEAT       = 0x0012,
    GATEWAY_CLIENT_CONNECT  = 0x0013,
    GATEWAY_CLIENT_DISCONNECT = 0x0014,

    // Database
    DB_LOAD_REQUEST         = 0x0020,
    DB_LOAD_RESPONSE        = 0x0021,
    DB_SAVE_REQUEST         = 0x0022,
    DB_SAVE_RESPONSE        = 0x0023,
    DB_QUERY_REQUEST        = 0x0024,
    DB_QUERY_RESPONSE       = 0x0025,

    // WorldApp
    CELL_CREATE_ENTITY      = 0x0030,
    CELL_DESTROY_ENTITY     = 0x0031,
    CELL_ENTITY_ENTER       = 0x0032,
    CELL_ENTITY_LEAVE       = 0x0033,
    CELL_ENTITY_MOVE        = 0x0034,
    CELL_ENTITY_PROPERTY    = 0x0035,
    CELL_CROSS_BORDER       = 0x0036,

    // Combat
    COMBAT_SKILL_CAST       = 0x0040,
    COMBAT_DAMAGE           = 0x0041,
    COMBAT_HEAL             = 0x0042,
    COMBAT_DEATH            = 0x0043,

    // Chat
    CHAT_MESSAGE            = 0x0050,
    CHAT_BROADCAST          = 0x0051,

    // Player lifecycle and placement (base / baseappmgr domains)
    PLAYER_ACTIVATE_REQUEST      = 0x0060,
    PLAYER_ACTIVATE_RESPONSE     = 0x0061,
    PLAYER_BIND_SESSION_REQUEST  = 0x0062,
    PLAYER_BIND_SESSION_RESPONSE = 0x0063,
    PLAYER_ASSIGN_WORLD_REQUEST  = 0x0064,
    PLAYER_ASSIGN_WORLD_RESPONSE = 0x0065,
    PLAYER_RESOLVE_ROUTE_REQUEST = 0x0066,
    PLAYER_RESOLVE_ROUTE_RESPONSE = 0x0067,

    // Parties and squad instances (P2 real path; contract-surface ids 23-33).
    // C2S upstream: Gateway forwards according to World; S2C downstream: World goes through contract 939
    // client_deliver returns to the gateway for sessionId-based delivery. sessionId travels in the frame header.
    PARTY_CREATE_REQUEST  = 0x0070,
    PARTY_JOIN_REQUEST    = 0x0071,
    PARTY_LEAVE_REQUEST   = 0x0079,
    SQUAD_LAUNCH          = 0x0072,
    SQUAD_ENTER           = 0x0073,
    SQUAD_START           = 0x0074,
    SQUAD_KILL            = 0x0075,
    PARTY_RESULT          = 0x0076,
    SQUAD_RESULT          = 0x0077,
    SQUAD_STATE           = 0x0078,

    // System
    PING                    = 0x1000,
    PONG                    = 0x1001,
    SHUTDOWN                = 0x1002,
    ERROR                   = 0x1FFF,
};

//==============================================================================
// Entity type definitions
//==============================================================================

enum class EntityType : uint8_t {
    UNKNOWN   = 0,
    PLAYER    = 1,
    NPC       = 2,
    MONSTER   = 3,
    PET       = 4,
    ITEM      = 5,
    TELEPORTER = 6,
};

//==============================================================================
// Basic data structures
//==============================================================================

// Unique IDs
using EntityID = uint64_t;
using SpaceID = uint32_t;
using PlayerID = uint64_t;
using SessionID = uint64_t;

// Position
struct Position {
    float x;
    float y;
    float z;

    Position() : x(0), y(0), z(0) {}
    Position(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
};

// Rotation
struct Rotation {
    float x;
    float y;
    float z;
    float w;

    Rotation() : x(0), y(0), z(0), w(1) {}
};

// 3D vector
struct Vector3 {
    float x;
    float y;
    float z;

    Vector3() : x(0), y(0), z(0) {}
    Vector3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
};

//==============================================================================
// Login messages
//==============================================================================

struct LoginRequest {
    std::string username;
    std::string password;
    std::string clientVersion;
    uint64_t timestamp;

    static constexpr MessageType TYPE = MessageType::LOGIN_REQUEST;
};

struct LoginResponse {
    bool success;
    SessionID sessionId;
    PlayerID playerId;
    std::string gatewayHost;
    uint16_t gatewayPort;
    std::string loginTicket;  // Client uses this to obtain gateway admission
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::LOGIN_RESPONSE;
};

//==============================================================================
// Gateway messages
//==============================================================================

struct GatewayAssignRequest {
    PlayerID playerId;
    SessionID sessionId;
    std::string loginTicket;  // Admission validation ticket, sent to loginApp with the RPC

    static constexpr MessageType TYPE = MessageType::GATEWAY_ASSIGN_REQUEST;
};

struct GatewayAssignResponse {
    bool success;
    std::string gatewayHost;
    uint16_t gatewayPort;
    std::string token;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::GATEWAY_ASSIGN_RESPONSE;
};

struct GatewayClientConnect {
    SessionID sessionId;
    PlayerID playerId;
    std::string clientIP;

    static constexpr MessageType TYPE = MessageType::GATEWAY_CLIENT_CONNECT;
};

struct GatewayClientDisconnect {
    SessionID sessionId;
    PlayerID playerId;
    bool normalClose;  // true = clean exit, false = abnormal disconnect

    static constexpr MessageType TYPE = MessageType::GATEWAY_CLIENT_DISCONNECT;
};

//==============================================================================
// Database messages
//==============================================================================

struct DbLoadRequest {
    PlayerID playerId;
    std::string tableName;

    static constexpr MessageType TYPE = MessageType::DB_LOAD_REQUEST;
};

struct DbLoadResponse {
    bool success;
    std::string jsonData;  // Player data in JSON format
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::DB_LOAD_RESPONSE;
};

struct DbSaveRequest {
    PlayerID playerId;
    std::string tableName;
    std::string jsonData;  // Player data in JSON format
    std::uint64_t writeGen = 0;  // Writer-held write generation; 0 = writer without versioning (accepted for compatibility)

    static constexpr MessageType TYPE = MessageType::DB_SAVE_REQUEST;
};

struct DbSaveResponse {
    bool success;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::DB_SAVE_RESPONSE;
};

struct DbQueryRequest {
    PlayerID playerId;
    std::string tableName;

    static constexpr MessageType TYPE = MessageType::DB_QUERY_REQUEST;
};

struct DbQueryResponse {
    bool success;
    std::string jsonData;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::DB_QUERY_RESPONSE;
};

//==============================================================================
// Player lifecycle and placement messages (base carries the Avatar lifecycle; the baseappmgr domain carries the directory and placement)
//==============================================================================

struct PlayerActivateRequest {
    PlayerID playerId;

    static constexpr MessageType TYPE = MessageType::PLAYER_ACTIVATE_REQUEST;
};

struct PlayerActivateResponse {
    bool success;
    PlayerID playerId;
    std::string state;      // AvatarState string
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::PLAYER_ACTIVATE_RESPONSE;
};

struct PlayerBindSessionRequest {
    PlayerID playerId;
    SessionID sessionId;
    uint32_t gatewayId;
    std::string gatewayAddr;
    uint64_t sessionVersion = 0;  // Session binding generation (L116; 0 = legacy peer did not declare it)

    static constexpr MessageType TYPE = MessageType::PLAYER_BIND_SESSION_REQUEST;
};

struct PlayerBindSessionResponse {
    bool success;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::PLAYER_BIND_SESSION_RESPONSE;
};

struct PlayerAssignWorldRequest {
    PlayerID playerId;
    uint32_t worldId;
    uint64_t mapId;
    uint64_t instanceId;
    uint64_t spaceId;
    uint64_t routeVersion;
    uint64_t topologyVersion = 0;  // Topology version (L117 domain split; 0 = undeclared)
    uint64_t cellId = 0;         // Cell owning the executing process (L116; 0 = unassigned)
    uint64_t simulationEpoch = 0;  // Simulation generation (L116; 0 = undeclared)
    uint64_t writeGen = 0;       // Profile write-authority generation (L118 ownership domain; 0 = undeclared)
    // M1 listen endpoint of the owning cell (L122 direct gateway endpoint discovery surface; empty/0 = undeclared —
    // the gateway falls back to World relay rather than inventing a value).
    std::string cellHost;
    uint32_t cellPort = 0;
    // M1 listen endpoint of the owning Base (D12 per-Base settlement — login actually dials the owning Base endpoint
    // carried alongside placement; the cell settlement surface dials 958 per player using it; empty/0 = undeclared — the settlement surface
    // falls back to the single-Base configuration rather than inventing a value).
    std::string baseHost;
    uint32_t basePort = 0;

    static constexpr MessageType TYPE = MessageType::PLAYER_ASSIGN_WORLD_REQUEST;
};

struct PlayerAssignWorldResponse {
    bool success;
    uint64_t routeVersion;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::PLAYER_ASSIGN_WORLD_RESPONSE;
};

struct PlayerResolveRouteRequest {
    PlayerID playerId;      // when 0, look up by sessionId
    SessionID sessionId;

    static constexpr MessageType TYPE = MessageType::PLAYER_RESOLVE_ROUTE_REQUEST;
};

struct PlayerResolveRouteResponse {
    bool success;
    PlayerID playerId;
    SessionID sessionId;
    uint32_t gatewayId;
    std::string gatewayAddr;
    uint32_t worldId;
    uint64_t mapId;
    uint64_t instanceId;
    uint64_t spaceId;
    uint64_t routeVersion;
    uint64_t topologyVersion = 0;  // Topology version (L117 domain split; 0 = undeclared)
    uint64_t cellId = 0;           // Cell owning the executing process (L116; 0 = unassigned)
    uint64_t simulationEpoch = 0;  // Simulation generation (L116; 0 = undeclared)
    uint64_t sessionVersion = 0;   // Session binding generation (L116; 0 = legacy peer did not declare it)
    uint64_t writeGen = 0;         // Profile write-authority generation (L118 ownership domain; 0 = undeclared)
    // M1 listen endpoint of the owning cell (L122 direct gateway endpoint discovery surface; empty/0 = undeclared).
    std::string cellHost;
    uint32_t cellPort = 0;
    // M1 listen endpoint of the owning Base (D12 per-Base settlement, echoed back by the route resolution surface; empty/0 = undeclared).
    std::string baseHost;
    uint32_t basePort = 0;
    std::string errorMessage;

    static constexpr MessageType TYPE = MessageType::PLAYER_RESOLVE_ROUTE_RESPONSE;
};

//==============================================================================
// WorldApp messages
//==============================================================================

struct CellCreateEntity {
    EntityID entityId;
    EntityType entityType;
    SpaceID spaceId;
    Position position;

    static constexpr MessageType TYPE = MessageType::CELL_CREATE_ENTITY;
};

struct CellDestroyEntity {
    EntityID entityId;

    static constexpr MessageType TYPE = MessageType::CELL_DESTROY_ENTITY;
};

struct CellEntityMove {
    EntityID entityId;
    Position oldPos;
    Position newPos;

    static constexpr MessageType TYPE = MessageType::CELL_ENTITY_MOVE;
};

struct CellEntityProperty {
    EntityID entityId;
    std::string propertyName;
    std::string propertyValue;  // JSON format

    static constexpr MessageType TYPE = MessageType::CELL_ENTITY_PROPERTY;
};

struct CellCrossBorder {
    EntityID entityId;
    SpaceID fromSpace;
    SpaceID toSpace;
    Position position;

    static constexpr MessageType TYPE = MessageType::CELL_CROSS_BORDER;
};

//==============================================================================
// Combat messages
//==============================================================================

struct CombatSkillCast {
    EntityID casterId;
    EntityID targetId;
    uint32_t skillId;
    Position casterPos;
    Position targetPos;

    static constexpr MessageType TYPE = MessageType::COMBAT_SKILL_CAST;
};

struct CombatDamage {
    EntityID targetId;
    int32_t damage;
    EntityID sourceId;

    static constexpr MessageType TYPE = MessageType::COMBAT_DAMAGE;
};

struct CombatDeath {
    EntityID entityId;
    EntityID killerId;

    static constexpr MessageType TYPE = MessageType::COMBAT_DEATH;
};

//==============================================================================
// Chat messages
//==============================================================================

enum class ChatChannel : uint8_t {
    CURRENT  = 0,  // Current channel
    WORLD    = 1,  // World channel
    PRIVATE  = 2,  // Private message
    GUILD    = 3,  // Guild
    PARTY    = 4,  // Party
    SYSTEM   = 5,  // System
};

struct ChatMessage {
    SessionID sessionId;
    PlayerID playerId;
    std::string playerName;
    ChatChannel channel;
    std::string content;

    static constexpr MessageType TYPE = MessageType::CHAT_MESSAGE;
};

//==============================================================================
// Party and squad instance messages (P2 real path; binary body, same contract as CELL/COMBAT)
//==============================================================================

// Instance operation response op (squad_result / party_result share the value contract)
enum class SquadOp : int32_t {
    PARTY_CREATE = 1,
    PARTY_DISBAND = 2,
    PARTY_JOIN = 3,
    PARTY_LEAVE = 4,
    SQUAD_LAUNCH = 5,
    SQUAD_ENTER = 6,
    SQUAD_START = 7,
    SQUAD_KILL = 8,
};

struct PartyCreateRequest {
    static constexpr MessageType TYPE = MessageType::PARTY_CREATE_REQUEST;
};

struct PartyJoinRequest {
    EntityID partyId;

    static constexpr MessageType TYPE = MessageType::PARTY_JOIN_REQUEST;
};

// Leave the squad instance (op PARTY_LEAVE): removal from the instance is the
// D11 credential re-arm — the single-consumption right is restored within the
// validity period, re-entry rides the enter admission face again.
struct PartyLeaveRequest {
    EntityID partyId;

    static constexpr MessageType TYPE = MessageType::PARTY_LEAVE_REQUEST;
};

struct SquadLaunch {
    EntityID partyId;
    EntityID mapId;  // 0 = server default

    static constexpr MessageType TYPE = MessageType::SQUAD_LAUNCH;
};

struct SquadEnter {
    EntityID partyId;

    static constexpr MessageType TYPE = MessageType::SQUAD_ENTER;
};

struct SquadStart {
    EntityID partyId;

    static constexpr MessageType TYPE = MessageType::SQUAD_START;
};

struct SquadKill {
    EntityID partyId;
    EntityID monsterEntityId;

    static constexpr MessageType TYPE = MessageType::SQUAD_KILL;
};

struct PartyResult {
    int32_t op;      // SquadOp
    int32_t code;    // 0 = success; non-zero is a client error code from errors.xml
    EntityID partyId;

    static constexpr MessageType TYPE = MessageType::PARTY_RESULT;
};

struct SquadResult {
    int32_t op;      // SquadOp
    int32_t code;    // 0 = success; non-zero is a client error code from errors.xml
    EntityID partyId;
    EntityID instanceId;
    uint32_t worldId;
    EntityID sceneId;

    static constexpr MessageType TYPE = MessageType::SQUAD_RESULT;
};

// Instance state downstream (state sync surface; partyId is retained after settlement/destruction as a terminal acknowledgement)
struct SquadState {
    EntityID partyId;
    EntityID instanceId;
    int32_t phase;               // Eight Instance states 0..7 (Create..Destroyed)
    EntityID monstersDefeated;
    EntityID ticks;              // Gameplay clock
    int32_t goalSet;             // 0/1
    std::vector<EntityID> monsters;  // Entity IDs of living monsters (kill-report targets)

    static constexpr MessageType TYPE = MessageType::SQUAD_STATE;
};

//==============================================================================
// System messages
//==============================================================================

struct Ping {
    uint64_t timestamp;

    static constexpr MessageType TYPE = MessageType::PING;
};

struct Pong {
    uint64_t timestamp;

    static constexpr MessageType TYPE = MessageType::PONG;
};

struct ErrorMessage {
    uint32_t code;
    std::string message;

    static constexpr MessageType TYPE = MessageType::ERROR;
};

//==============================================================================
// Message header (network transport)
//==============================================================================

#pragma pack(push, 1)
struct MessageHeader {
    uint32_t magic;        // Magic number 0x42575452 ("BWTR")
    uint16_t version;      // Version number
    uint16_t type;         // Message type
    uint32_t length;       // Message body length
    uint64_t sequence;     // Sequence number
    SessionID sessionId;   // Session ID

    static constexpr uint32_t MAGIC = 0x42575452;
    static constexpr uint16_t CURRENT_VERSION = 1;
};
#pragma pack(pop)

//==============================================================================
// Helper functions
//==============================================================================

inline const char* toString(MessageType type) {
    switch (type) {
        case MessageType::LOGIN_REQUEST: return "LOGIN_REQUEST";
        case MessageType::LOGIN_RESPONSE: return "LOGIN_RESPONSE";
        case MessageType::DB_LOAD_REQUEST: return "DB_LOAD_REQUEST";
        case MessageType::DB_LOAD_RESPONSE: return "DB_LOAD_RESPONSE";
        case MessageType::CELL_CREATE_ENTITY: return "CELL_CREATE_ENTITY";
        case MessageType::CELL_ENTITY_MOVE: return "CELL_ENTITY_MOVE";
        case MessageType::COMBAT_SKILL_CAST: return "COMBAT_SKILL_CAST";
        case MessageType::COMBAT_DAMAGE: return "COMBAT_DAMAGE";
        case MessageType::PING: return "PING";
        case MessageType::PONG: return "PONG";
        case MessageType::PLAYER_ACTIVATE_REQUEST: return "PLAYER_ACTIVATE_REQUEST";
        case MessageType::PLAYER_ACTIVATE_RESPONSE: return "PLAYER_ACTIVATE_RESPONSE";
        case MessageType::PLAYER_BIND_SESSION_REQUEST: return "PLAYER_BIND_SESSION_REQUEST";
        case MessageType::PLAYER_BIND_SESSION_RESPONSE: return "PLAYER_BIND_SESSION_RESPONSE";
        case MessageType::PLAYER_ASSIGN_WORLD_REQUEST: return "PLAYER_ASSIGN_WORLD_REQUEST";
        case MessageType::PLAYER_ASSIGN_WORLD_RESPONSE: return "PLAYER_ASSIGN_WORLD_RESPONSE";
        case MessageType::PLAYER_RESOLVE_ROUTE_REQUEST: return "PLAYER_RESOLVE_ROUTE_REQUEST";
        case MessageType::PLAYER_RESOLVE_ROUTE_RESPONSE: return "PLAYER_RESOLVE_ROUTE_RESPONSE";
        case MessageType::PARTY_CREATE_REQUEST: return "PARTY_CREATE_REQUEST";
        case MessageType::PARTY_JOIN_REQUEST: return "PARTY_JOIN_REQUEST";
        case MessageType::PARTY_LEAVE_REQUEST: return "PARTY_LEAVE_REQUEST";
        case MessageType::SQUAD_LAUNCH: return "SQUAD_LAUNCH";
        case MessageType::SQUAD_ENTER: return "SQUAD_ENTER";
        case MessageType::SQUAD_START: return "SQUAD_START";
        case MessageType::SQUAD_KILL: return "SQUAD_KILL";
        case MessageType::PARTY_RESULT: return "PARTY_RESULT";
        case MessageType::SQUAD_RESULT: return "SQUAD_RESULT";
        case MessageType::SQUAD_STATE: return "SQUAD_STATE";
        default: return "UNKNOWN";
    }
}

inline const char* toString(EntityType type) {
    switch (type) {
        case EntityType::PLAYER: return "PLAYER";
        case EntityType::NPC: return "NPC";
        case EntityType::MONSTER: return "MONSTER";
        case EntityType::PET: return "PET";
        case EntityType::ITEM: return "ITEM";
        default: return "UNKNOWN";
    }
}

inline const char* toString(ChatChannel channel) {
    switch (channel) {
        case ChatChannel::CURRENT: return "CURRENT";
        case ChatChannel::WORLD: return "WORLD";
        case ChatChannel::PRIVATE: return "PRIVATE";
        case ChatChannel::GUILD: return "GUILD";
        case ChatChannel::PARTY: return "PARTY";
        case ChatChannel::SYSTEM: return "SYSTEM";
        default: return "UNKNOWN";
    }
}

} // namespace protocol
} // namespace apollo
