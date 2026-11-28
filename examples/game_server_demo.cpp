/**
 * @file game_server_demo.cpp
 * @brief Complete game server example
 *
 * Demonstrates how to build a simple MMORPG server architecture with the Apollo framework,
 * covering the full flow across the login server, game server, and gateway server
 */

#include <cmath>
#include <cstring>
#include <iostream>
#include <thread>
#include <chrono>
#include <memory>
#include <unordered_map>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>

namespace apollo {
namespace demo {

//==============================================================================
// Message protocol definitions
//==============================================================================

/// Message types
enum class MsgType : uint16_t {
    // Client -> login server
    CS_LOGIN_REQUEST = 1001,
    CS_LOGOUT_REQUEST = 1002,

    // Login server -> client
    SC_LOGIN_RESPONSE = 2001,
    SC_LOGOUT_RESPONSE = 2002,

    // Client -> gateway -> game server
    CS_ENTER_GAME = 1003,
    CS_MOVE_REQUEST = 1004,
    CS_CAST_SKILL = 1005,
    CS_CHAT_MESSAGE = 1006,

    // Game server -> gateway -> client
    SC_ENTER_GAME_RESPONSE = 2003,
    SC_PLAYER_INFO = 2004,
    SC_MOVE_NOTIFY = 2005,
    SC_SKILL_EFFECT = 2006,
    SC_CHAT_NOTIFY = 2007,
    SC_AOI_UPDATE = 2008,

    // Inter-server messages
    SS_REGISTER_GATEWAY = 3001,
    SS_PLAYER_LOGIN = 3002,
    SS_PLAYER_LOGOUT = 3003,
    SS_BROADCAST = 3004
};

/// Message header
struct MsgHeader {
    MsgType type;
    uint32_t length;
    uint64_t playerId;

    static constexpr size_t SIZE = 14;

    MsgHeader() : type(MsgType::CS_LOGIN_REQUEST), length(0), playerId(0) {}
    MsgHeader(MsgType t, uint64_t pid = 0) : type(t), length(0), playerId(pid) {}
};

/// Login request
struct LoginRequest {
    char account[32];
    char password[32];
    char deviceId[64];

    LoginRequest() {
        std::memset(account, 0, sizeof(account));
        std::memset(password, 0, sizeof(password));
        std::memset(deviceId, 0, sizeof(deviceId));
    }
};

/// Login response
struct LoginResponse {
    uint32_t resultCode;  // 0 = success
    uint64_t playerId;
    char token[64];
    char gatewayIp[16];
    uint16_t gatewayPort;

    LoginResponse()
        : resultCode(0), playerId(0), gatewayPort(0) {
        std::memset(token, 0, sizeof(token));
        std::memset(gatewayIp, 0, sizeof(gatewayIp));
    }
};

/// Movement request
struct MoveRequest {
    float x, y, z;
};

/// Player info
struct PlayerInfo {
    uint64_t playerId;
    char name[32];
    uint32_t level;
    uint32_t hp;
    uint32_t maxHp;
    float x, y, z;

    PlayerInfo()
        : playerId(0), level(1), hp(100), maxHp(100), x(0), y(0), z(0) {
        std::memset(name, 0, sizeof(name));
    }
};

/// AOI entity info
struct AOIEntityInfo {
    uint64_t entityId;
    uint8_t entityType;  // 0=player, 1=npc, 2=monster
    float x, y, z;

    AOIEntityInfo() : entityId(0), entityType(0), x(0), y(0), z(0) {}
};

//==============================================================================
// Player data store
//==============================================================================

class PlayerDatabase {
public:
    struct PlayerData {
        uint64_t playerId;
        std::string account;
        std::string name;
        uint32_t level;
        uint64_t exp;
        uint32_t hp;
        uint32_t maxHp;
    };

    static PlayerDatabase& instance() {
        static PlayerDatabase db;
        return db;
    }

    bool verifyAccount(const std::string& account, const std::string& password) {
        // Simulated validation
        return !account.empty() && account.length() >= 3;
    }

    PlayerData* loadByAccount(const std::string& account) {
        std::lock_guard<std::mutex> lock(mutex_);

        // Simulated: create the record if it does not exist
        auto& data = players_[account];
        if (data.playerId == 0) {
            data.playerId = nextPlayerId_++;
            data.account = account;
            data.name = "Player" + std::to_string(data.playerId);
            data.level = 1;
            data.exp = 0;
            data.hp = 100;
            data.maxHp = 100;
        }
        return &data;
    }

    PlayerData* loadById(uint64_t playerId) {
        std::lock_guard<std::mutex> lock(mutex_);

        for (auto& pair : players_) {
            if (pair.second.playerId == playerId) {
                return &pair.second;
            }
        }
        return nullptr;
    }

    void save(const PlayerData& data) {
        std::lock_guard<std::mutex> lock(mutex_);
        // Simulated save
    }

private:
    PlayerDatabase() : nextPlayerId_(1001) {}

    std::unordered_map<std::string, PlayerData> players_;
    uint64_t nextPlayerId_;
    std::mutex mutex_;
};

//==============================================================================
// Message queue (for inter-server communication)
//==============================================================================

template<typename T>
class MessageQueue {
public:
    void push(const T& msg) {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push(msg);
        cv_.notify_one();
    }

    bool pop(T& msg, int timeoutMs = 0) {
        std::unique_lock<std::mutex> lock(mutex_);

        if (timeoutMs > 0) {
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                            [this] { return !queue_.empty(); })) {
                return false;
            }
        } else {
            cv_.wait(lock, [this] { return !queue_.empty(); });
        }

        msg = queue_.front();
        queue_.pop();
        return true;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

private:
    std::queue<T> queue_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
};

//==============================================================================
// Server base class
//==============================================================================

class PlayerStore {
public:
    PlayerStore(const std::string& name, uint16_t port)
        : name_(name), port_(port), running_(false) {}

    virtual ~PlayerStore() = default;

    bool start() {
        if (running_) return false;

        std::cout << "[" << name_ << "] Starting on port " << port_ << "..." << std::endl;

        running_ = true;
        thread_ = std::thread(&PlayerStore::run, this);

        onServerStart();
        return true;
    }

    void stop() {
        if (!running_) return;

        std::cout << "[" << name_ << "] Stopping..." << std::endl;
        running_ = false;
        onServerStop();

        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool isRunning() const { return running_; }

protected:
    virtual void onServerStart() {}
    virtual void onServerStop() {}
    virtual void run() = 0;

    std::string name_;
    uint16_t port_;
    std::atomic<bool> running_;
    std::thread thread_;
};

//==============================================================================
// Login server
//==============================================================================

class LoginServer : public PlayerStore {
public:
    struct LoginEvent {
        uint64_t sessionId;
        LoginRequest request;
    };

    LoginServer(uint16_t port = 7001)
        : PlayerStore("LoginServer", port) {}

    // Handle a login request
    void handleLogin(uint64_t sessionId, const LoginRequest& req) {
        std::cout << "[" << name_ << "] Login attempt: " << req.account << std::endl;

        LoginResponse resp;

        // Verify the account
        if (!PlayerDatabase::instance().verifyAccount(req.account, req.password)) {
            resp.resultCode = 1;  // Authentication failed
            sendResponse(sessionId, MsgType::SC_LOGIN_RESPONSE, resp);
            return;
        }

        // Load player data
        auto* playerData = PlayerDatabase::instance().loadByAccount(req.account);

        resp.resultCode = 0;
        resp.playerId = playerData->playerId;
        std::snprintf(resp.token, sizeof(resp.token), "token_%llu", resp.playerId);
        std::snprintf(resp.gatewayIp, sizeof(resp.gatewayIp), "127.0.0.1");
        resp.gatewayPort = 7002;

        sendResponse(sessionId, MsgType::SC_LOGIN_RESPONSE, resp);

        std::cout << "[" << name_ << "] Player " << playerData->playerId
                  << " logged in successfully" << std::endl;
    }

    void sendResponse(uint64_t sessionId, MsgType type, const auto& data) {
        std::cout << "[" << name_ << "] Sending response to session "
                  << sessionId << std::endl;
        // A real implementation would send over the network
    }

protected:
    void run() override {
        while (running_) {
            // Simulate handling a login request
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
};

//==============================================================================
// Gateway server
//==============================================================================

class GatewayServer : public PlayerStore {
public:
    struct ClientSession {
        uint64_t sessionId;
        uint64_t playerId;
        std::string account;
        bool authenticated;
    };

    GatewayServer(uint16_t port = 7002)
        : PlayerStore("GatewayServer", port), nextSessionId_(1) {}

    // Client connection
    uint64_t onClientConnect(const std::string& addr) {
        uint64_t sessionId = nextSessionId_++;

        ClientSession session;
        session.sessionId = sessionId;
        session.playerId = 0;
        session.authenticated = false;

        sessions_[sessionId] = session;

        std::cout << "[" << name_ << "] Client connected from " << addr
                  << " (session: " << sessionId << ")" << std::endl;

        return sessionId;
    }

    // Client disconnect
    void onClientDisconnect(uint64_t sessionId) {
        auto it = sessions_.find(sessionId);
        if (it != sessions_.end()) {
            if (it->second.playerId > 0) {
                // Notify the game server that the player is offline
                notifyPlayerLogout(it->second.playerId);
            }
            sessions_.erase(it);
            std::cout << "[" << name_ << "] Session " << sessionId << " closed" << std::endl;
        }
    }

    // Forward the message to the game server
    void forwardToGameServer(uint64_t sessionId, MsgType type,
                            const void* data, size_t length) {
        auto it = sessions_.find(sessionId);
        if (it == sessions_.end() || !it->second.authenticated) {
            return;
        }

        std::cout << "[" << name_ << "] Forwarding msg type " << static_cast<int>(type)
                  << " from player " << it->second.playerId << " to game server" << std::endl;

        // A real implementation would send over the network
    }

    // Forward messages from the game server to the client
    void forwardToClient(uint64_t playerId, MsgType type,
                        const void* data, size_t length) {
        // Look up the player session
        for (auto& pair : sessions_) {
            if (pair.second.playerId == playerId) {
                std::cout << "[" << name_ << "] Forwarding msg type "
                          << static_cast<int>(type) << " to player " << playerId << std::endl;
                return;
            }
        }
    }

    // Authentication succeeded
    void onAuthenticated(uint64_t sessionId, uint64_t playerId) {
        auto it = sessions_.find(sessionId);
        if (it != sessions_.end()) {
            it->second.playerId = playerId;
            it->second.authenticated = true;

            // Notify the game server that the player logged in
            notifyPlayerLogin(playerId);
        }
    }

    void notifyPlayerLogin(uint64_t playerId) {
        std::cout << "[" << name_ << "] Notify game server: player "
                  << playerId << " logged in" << std::endl;
    }

    void notifyPlayerLogout(uint64_t playerId) {
        std::cout << "[" << name_ << "] Notify game server: player "
                  << playerId << " logged out" << std::endl;
    }

protected:
    void run() override {
        while (running_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

private:
    std::unordered_map<uint64_t, ClientSession> sessions_;
    uint64_t nextSessionId_;
};

//==============================================================================
// Game server
//==============================================================================

class GameServer : public PlayerStore {
public:
    struct OnlinePlayer {
        uint64_t playerId;
        std::string name;
        uint32_t level;
        float x, y, z;
        uint64_t sessionId;

        // AOI-related
        std::vector<uint64_t> visibleEntities;
    };

    GameServer(uint16_t port = 7003)
        : PlayerStore("GameServer", port) {}

    // Player enters the game
    void onPlayerEnter(uint64_t playerId) {
        auto* playerData = PlayerDatabase::instance().loadById(playerId);
        if (!playerData) {
            std::cout << "[" << name_ << "] Player " << playerId << " not found" << std::endl;
            return;
        }

        OnlinePlayer player;
        player.playerId = playerId;
        player.name = playerData->name;
        player.level = playerData->level;
        player.x = 100.0f;
        player.y = 0.0f;
        player.z = 100.0f;

        players_[playerId] = player;

        std::cout << "[" << name_ << "] Player " << player.name
                  << " (ID:" << playerId << ") entered game at ("
                  << player.x << ", " << player.z << ")" << std::endl;

        // Send player info
        sendPlayerInfo(playerId, player);

        // Send nearby entities (AOI)
        updateAOI(playerId);
    }

    // Player leaves
    void onPlayerLeave(uint64_t playerId) {
        auto it = players_.find(playerId);
        if (it != players_.end()) {
            std::cout << "[" << name_ << "] Player " << it->second.name
                      << " (ID:" << playerId << ") left game" << std::endl;

            // Notify nearby players that playerId has left their view
            for (uint64_t otherId : it->second.visibleEntities) {
                notifyEntityLeave(otherId, playerId);
            }

            players_.erase(it);
        }
    }

    // Handle movement
    void onMoveRequest(uint64_t playerId, const MoveRequest& req) {
        auto it = players_.find(playerId);
        if (it == players_.end()) return;

        auto& player = it->second;

        // Simple distance check
        float dx = req.x - player.x;
        float dz = req.z - player.z;
        float dist = std::sqrt(dx * dx + dz * dz);

        if (dist > 10.0f) {
            // Movement distance is too large; possible cheating
            std::cout << "[" << name_ << "] Player " << player.name
                      << " tried to move too far!" << std::endl;
            return;
        }

        player.x = req.x;
        player.y = req.y;
        player.z = req.z;

        // Broadcast movement
        broadcastMove(playerId, player);

        // Update AOI
        updateAOI(playerId);
    }

    // Handle chat messages
    void onChatMessage(uint64_t playerId, const std::string& msg) {
        auto it = players_.find(playerId);
        if (it == players_.end()) return;

        std::cout << "[" << name_ << "] Chat - " << it->second.name
                  << ": " << msg << std::endl;

        // Broadcast to nearby players
        broadcastChat(playerId, it->second.name, msg);
    }

protected:
    void run() override {
        std::cout << "[" << name_ << "] Game loop started" << std::endl;

        while (running_) {
            // Game loop tick
            gameTick();

            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // 20 FPS
        }
    }

private:
    void gameTick() {
        // Handle timed events, AI, combat, etc.
        static int tickCount = 0;
        if (++tickCount % 100 == 0) {  // Every 5 seconds
            std::cout << "[" << name_ << "] Online players: "
                      << players_.size() << std::endl;
        }
    }

    void sendPlayerInfo(uint64_t playerId, const OnlinePlayer& player) {
        std::cout << "[" << name_ << "] Sending player info to "
                  << playerId << ": " << player.name
                  << " Lv." << player.level << std::endl;
    }

    void updateAOI(uint64_t playerId) {
        auto& player = players_[playerId];
        std::vector<uint64_t> newVisible;

        // Find nearby players
        for (const auto& pair : players_) {
            if (pair.first == playerId) continue;

            float dx = pair.second.x - player.x;
            float dz = pair.second.z - player.z;
            float dist = std::sqrt(dx * dx + dz * dz);

            if (dist < 50.0f) {  // 50-meter view range
                newVisible.push_back(pair.first);
            }
        }

        // Check for changes
        auto& oldVisible = player.visibleEntities;

        // Entities that entered the view
        for (uint64_t id : newVisible) {
            if (std::find(oldVisible.begin(), oldVisible.end(), id) == oldVisible.end()) {
                notifyEntityEnter(playerId, id);
            }
        }

        // Entities that left the view
        for (uint64_t id : oldVisible) {
            if (std::find(newVisible.begin(), newVisible.end(), id) == newVisible.end()) {
                notifyEntityLeave(playerId, id);
            }
        }

        player.visibleEntities = newVisible;
    }

    void notifyEntityEnter(uint64_t playerId, uint64_t entityId) {
        auto it = players_.find(entityId);
        if (it != players_.end()) {
            std::cout << "[" << name_ << "] Entity " << it->second.name
                      << " entered " << playerId << "'s AOI" << std::endl;
        }
    }

    void notifyEntityLeave(uint64_t playerId, uint64_t entityId) {
        std::cout << "[" << name_ << "] Entity " << entityId
                  << " left " << playerId << "'s AOI" << std::endl;
    }

    void broadcastMove(uint64_t playerId, const OnlinePlayer& player) {
        // A real implementation would broadcast to nearby players
    }

    void broadcastChat(uint64_t playerId, const std::string& name,
                      const std::string& msg) {
        // A real implementation would broadcast to nearby players
    }

    std::unordered_map<uint64_t, OnlinePlayer> players_;
};

//==============================================================================
// Server cluster management
//==============================================================================

class ServerCluster {
public:
    static ServerCluster& instance() {
        static ServerCluster cluster;
        return cluster;
    }

    void initialize() {
        std::cout << "=== Initializing Server Cluster ===" << std::endl;

        // Create servers
        loginServer_ = std::make_unique<LoginServer>(7001);
        gatewayServer_ = std::make_unique<GatewayServer>(7002);
        gameServer_ = std::make_unique<GameServer>(7003);

        // Start servers
        loginServer_->start();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        gatewayServer_->start();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        gameServer_->start();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        std::cout << "=== Server Cluster Ready ===" << std::endl;
    }

    void shutdown() {
        std::cout << "=== Shutting Down Server Cluster ===" << std::endl;

        if (gameServer_) gameServer_->stop();
        if (gatewayServer_) gatewayServer_->stop();
        if (loginServer_) loginServer_->stop();

        std::cout << "=== Server Cluster Stopped ===" << std::endl;
    }

    LoginServer* getLoginServer() { return loginServer_.get(); }
    GatewayServer* getGatewayServer() { return gatewayServer_.get(); }
    GameServer* getGameServer() { return gameServer_.get(); }

private:
    ServerCluster() = default;

    std::unique_ptr<LoginServer> loginServer_;
    std::unique_ptr<GatewayServer> gatewayServer_;
    std::unique_ptr<GameServer> gameServer_;
};

//==============================================================================
// Simulated client
//==============================================================================

class MockClient {
public:
    MockClient(const std::string& account)
        : account_(account), playerId_(0), sessionId_(0) {}

    void connect() {
        std::cout << "[Client] Connecting to gateway..." << std::endl;
        sessionId_ = cluster_.getGatewayServer()->onClientConnect("127.0.0.1");
    }

    void login(const std::string& password) {
        std::cout << "[Client] Sending login request..." << std::endl;

        LoginRequest req;
        std::snprintf(req.account, sizeof(req.account), "%s", account_.c_str());
        std::snprintf(req.password, sizeof(req.password), "%s", password.c_str());
        std::snprintf(req.deviceId, sizeof(req.deviceId), "device_001");

        cluster_.getLoginServer()->handleLogin(sessionId_, req);

        // Simulated response
        playerId_ = 1001;  // Simplified handling

        // Notify the gateway of successful authentication
        cluster_.getGatewayServer()->onAuthenticated(sessionId_, playerId_);

        // Enter the game
        enterGame();
    }

    void enterGame() {
        std::cout << "[Client] Entering game..." << std::endl;
        cluster_.getGameServer()->onPlayerEnter(playerId_);
    }

    void move(float x, float y, float z) {
        std::cout << "[Client] Requesting move to (" << x << ", " << y << ", " << z << ")" << std::endl;

        MoveRequest req{x, y, z};
        cluster_.getGameServer()->onMoveRequest(playerId_, req);
    }

    void chat(const std::string& msg) {
        std::cout << "[Client] Sending chat: " << msg << std::endl;
        cluster_.getGameServer()->onChatMessage(playerId_, msg);
    }

    void disconnect() {
        std::cout << "[Client] Disconnecting..." << std::endl;
        if (sessionId_ > 0) {
            cluster_.getGatewayServer()->onClientDisconnect(sessionId_);
        }
    }

private:
    std::string account_;
    uint64_t playerId_;
    uint64_t sessionId_;
    ServerCluster& cluster_ = ServerCluster::instance();
};

//==============================================================================
// Example scenarios
//==============================================================================

void scenario1_SinglePlayerLogin() {
    std::cout << "\n=== Scenario 1: Single Player Login ===" << std::endl;

    MockClient client("player001");

    client.connect();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    client.login("password123");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    client.move(105.0f, 0.0f, 105.0f);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    client.chat("Hello everyone!");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    client.disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void scenario2_Multiplayer() {
    std::cout << "\n=== Scenario 2: Multiple Players ===" << std::endl;

    std::vector<std::unique_ptr<MockClient>> clients;

    // Create multiple players
    for (int i = 0; i < 5; ++i) {
        std::string account = "player00" + std::to_string(i + 1);
        auto client = std::make_unique<MockClient>(account);

        client->connect();
        client->login("password123");
        client->move(100.0f + i * 5, 0.0f, 100.0f + i * 5);

        clients.push_back(std::move(client));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // Player chat
    clients[0]->chat("Let's form a team!");
    clients[1]->chat("Count me in!");

    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Disconnect
    for (auto& client : clients) {
        client->disconnect();
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

void scenario3_AoiDemo() {
    std::cout << "\n=== Scenario 3: AOI Demonstration ===" << std::endl;

    std::vector<std::unique_ptr<MockClient>> clients;

    // Create the central player
    auto centerPlayer = std::make_unique<MockClient>("center");
    centerPlayer->connect();
    centerPlayer->login("password123");
    centerPlayer->move(100.0f, 0.0f, 100.0f);

    // Create nearby players (within view)
    for (int i = 0; i < 3; ++i) {
        auto client = std::make_unique<MockClient>("near_" + std::to_string(i));
        client->connect();
        client->login("password123");
        client->move(110.0f + i * 5, 0.0f, 110.0f + i * 5);
        clients.push_back(std::move(client));
    }

    // Create distant players (out of view)
    for (int i = 0; i < 2; ++i) {
        auto client = std::make_unique<MockClient>("far_" + std::to_string(i));
        client->connect();
        client->login("password123");
        client->move(200.0f + i * 10, 0.0f, 200.0f + i * 10);
        clients.push_back(std::move(client));
    }

    std::cout << "\n[Center player moving to check AOI changes...]" << std::endl;

    // The central player moves
    centerPlayer->move(120.0f, 0.0f, 120.0f);
    centerPlayer->move(200.0f, 0.0f, 200.0f);  // Distant players should now be visible

    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    // Cleanup
    centerPlayer->disconnect();
    for (auto& client : clients) {
        client->disconnect();
    }
}

//==============================================================================
// Main program
//==============================================================================

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "=== Apollo Game Server Demo ===" << std::endl;
    std::cout << "========================================" << std::endl;

    // Initialize the server cluster
    ServerCluster::instance().initialize();

    // Run the scenarios
    scenario1_SinglePlayerLogin();
    scenario2_Multiplayer();
    scenario3_AoiDemo();

    // Shut down the server cluster
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    ServerCluster::instance().shutdown();

    std::cout << "\n=== Demo Complete ===" << std::endl;

    return 0;
}

} // namespace demo
} // namespace apollo

int main() {
    return apollo::demo::main();
}
