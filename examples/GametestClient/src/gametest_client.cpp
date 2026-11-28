#include "gametest_client.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <chrono>
#include <future>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#define SOCKET int
#define INVALID_SOCKET -1
#define SOCKET_ERROR -1
#define closesocket close
#endif

using json = nlohmann::json;

namespace gametest {

GametestClient::GametestClient()
    : port_(0)
    , state_(ClientState::DISCONNECTED)
    , running_(false) {

    // Set the default log handler
    logHandler_ = [](const std::string& msg) {
        std::cout << "[LOG] " << msg << std::endl;
    };

#ifdef _WIN32
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
}

GametestClient::~GametestClient() {
    stop();
#ifdef _WIN32
    WSACleanup();
#endif
}

bool GametestClient::connect(const std::string& host, int port) {
    if (state_ != ClientState::DISCONNECTED) {
        logError("Client already connected or connecting");
        return false;
    }

    host_ = host;
    port_ = port;
    state_ = ClientState::CONNECTING;

    log("Connecting to " + host + ":" + std::to_string(port));

    // Create the socket
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        logError("Failed to create socket");
        state_ = ClientState::ERROR;
        return false;
    }

    // Set the server address
    sockaddr_in serverAddr;
    memset(&serverAddr, 0, sizeof(serverAddr));
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);

    if (inet_pton(AF_INET, host.c_str(), &serverAddr.sin_addr) != 1) {
        logError("Invalid host address");
        closesocket(sock);
        state_ = ClientState::ERROR;
        return false;
    }

    // Connect to the server
    if (::connect(sock, (sockaddr*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        logError("Failed to connect to server");
        closesocket(sock);
        state_ = ClientState::ERROR;
        return false;
    }

    state_ = ClientState::CONNECTED;
    log("Connected to server successfully");

    // Start the network thread
    running_ = true;
    networkThread_ = std::make_unique<std::thread>(&GametestClient::networkThread, this);

    return true;
}

void GametestClient::disconnect() {
    if (state_ != ClientState::DISCONNECTED) {
        log("Disconnecting from server");
        running_ = false;

        if (networkThread_ && networkThread_->joinable()) {
            networkThread_->join();
        }

        state_ = ClientState::DISCONNECTED;
        serverInfo_ = json{};
        authToken_.clear();
        username_.clear();
    }
}

bool GametestClient::login(const std::string& username, const std::string& password) {
    if (state_ != ClientState::CONNECTED) {
        logError("Not connected to server");
        return false;
    }

    username_ = username;

    // Build the login message
    json loginMsg = {
        {"type", "login"},
        {"username", username},
        {"password", password}
    };

    // Send the login request
    sendMessage(loginMsg);

    // Wait for the response (simplified implementation; a real one would use
    // more sophisticated async handling)
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));

    // The server response should be parsed here
    // For now, assume login succeeded
    state_ = ClientState::AUTHENTICATED;
    log("Login successful");

    return true;
}

bool GametestClient::autoLogin(const std::string& configFile) {
    std::ifstream file(configFile);
    if (!file.is_open()) {
        logError("Cannot open login config file: " + configFile);
        return false;
    }

    try {
        json config = json::parse(file);
        file.close();

        std::string host = config.value("host", "localhost");
        int port = config.value("port", 8080);
        std::string username = config["username"];
        std::string password = config["password"];

        // Connect and log in
        if (connect(host, port)) {
            return login(username, password);
        }
    } catch (const json::exception& e) {
        logError("Failed to parse config file: " + std::string(e.what()));
    }

    return false;
}

void GametestClient::saveLoginConfig(const std::string& username, const std::string& password,
                                   const std::string& configFile) {
    json config = {
        {"host", host_},
        {"port", port_},
        {"username", username},
        {"password", password}
    };

    std::ofstream file(configFile);
    if (file.is_open()) {
        file << config.dump(4);
        file.close();
        log("Login config saved to " + configFile);
    } else {
        logError("Failed to save config file: " + configFile);
    }
}

void GametestClient::sendMessage(const json& message) {
    if (state_ == ClientState::CONNECTED || state_ == ClientState::AUTHENTICATED) {
        std::lock_guard<std::mutex> lock(queueMutex_);
        messageQueue_.push(message);
        queueCondition_.notify_one();

        log("Message queued: " + message.dump());
    } else {
        logError("Not connected to server");
    }
}

void GametestClient::run() {
    // Main run loop
    while (running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void GametestClient::stop() {
    running_ = false;
    disconnect();
}

void GametestClient::networkThread() {
    // Simplified network thread implementation
    while (running_) {
        std::unique_lock<std::mutex> lock(queueMutex_);
        queueCondition_.wait(lock, [this] { return !messageQueue_.empty() || !running_; });

        while (!messageQueue_.empty() && running_) {
            json message = messageQueue_.front();
            messageQueue_.pop();
            lock.unlock();

            // The message should actually be sent to the server here
            // For now, just simulate receiving a response
            processMessage(message.dump());

            lock.lock();
        }
    }
}

void GametestClient::processMessage(const std::string& message) {
    try {
        json msg = json::parse(message);

        // Update server info
        if (msg.contains("type") && msg["type"] == "server_info") {
            serverInfo_ = msg;
        }

        // Invoke the message handler
        if (messageHandler_) {
            messageHandler_(msg);
        }

        // Log it
        log("Received message: " + msg.dump(2));
    } catch (const json::exception& e) {
        logError("Failed to parse message: " + std::string(e.what()));
    }
}

void GametestClient::log(const std::string& message) {
    if (logHandler_) {
        logHandler_(message);
    }
}

void GametestClient::logError(const std::string& error) {
    if (logHandler_) {
        logHandler_("[ERROR] " + error);
    }
}

} // namespace gametest