#pragma once

#include <string>
#include <memory>
#include <functional>
#include <thread>
#include <atomic>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace gametest {

enum class ClientState {
    DISCONNECTED,
    CONNECTING,
    CONNECTED,
    AUTHENTICATED,
    ERROR
};

class GametestClient {
public:
    using MessageHandler = std::function<void(const json&)>;
    using LogHandler = std::function<void(const std::string&)>;

    GametestClient();
    ~GametestClient();

    // Connection management
    bool connect(const std::string& host, int port);
    void disconnect();
    ClientState getState() const { return state_; }

    // Authentication
    bool login(const std::string& username, const std::string& password);
    bool autoLogin(const std::string& configFile = "config/login.json");
    void saveLoginConfig(const std::string& username, const std::string& password,
                        const std::string& configFile = "config/login.json");

    // Message handling
    void sendMessage(const json& message);
    void setMessageHandler(MessageHandler handler) { messageHandler_ = handler; }
    void setLogHandler(LogHandler handler) { logHandler_ = handler; }

    // Run loop
    void run();
    void stop();

    // Get server info
    json getServerInfo() const { return serverInfo_; }

private:
    // Network thread function
    void networkThread();
    void processMessage(const std::string& message);

    // Log output
    void log(const std::string& message);
    void logError(const std::string& error);

    // Member variables
    std::string host_;
    int port_;
    ClientState state_;
    std::atomic<bool> running_;
    std::unique_ptr<std::thread> networkThread_;

    // Message queue
    std::queue<json> messageQueue_;
    std::mutex queueMutex_;
    std::condition_variable queueCondition_;

    // Handlers
    MessageHandler messageHandler_;
    LogHandler logHandler_;

    // Server info
    json serverInfo_;

    // Authentication info
    std::string authToken_;
    std::string username_;
};

} // namespace gametest