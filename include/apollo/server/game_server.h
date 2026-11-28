#pragma once

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <map>
#include <iostream>

namespace apollo {
namespace server {

/// Server configuration
struct ServerConfig {
    std::string name;              // server name
    std::string host;              // bind address
    uint16_t port;                 // bind port
    int threadCount;               // worker thread count
    int maxConnections;            // max connection count

    // Config file path
    std::string configFile;

    // Logging configuration
    std::string logPath;
    uint32_t logMaxSize;           // max log file size (bytes)
    uint32_t logMaxFiles;          // max log file count

    ServerConfig()
        : port(0), threadCount(0), maxConnections(1000)
        , logMaxSize(100 * 1024 * 1024)
        , logMaxFiles(10) {}
};

/// Server state
enum class ServerState : uint8_t {
    Stopped = 0,
    Starting = 1,
    Running = 2,
    Stopping = 3,
    Error = 4
};

/// Startup phases
enum class StartupPhase : uint8_t {
    PreInit = 0,        // pre-initialization (config loading etc.)
    InitComponents = 1, // component initialization
    PostInit = 2,       // post-initialization (component dependency injection)
    StartNetworking = 3, // start networking
    Ready = 4           // ready
};

/// Component interface
class IServerComponent {
public:
    virtual ~IServerComponent() = default;

    /// Get the component name
    virtual std::string getName() const = 0;

    /// Initialize
    virtual bool initialize(const ServerConfig& config) = 0;

    /// Start
    virtual bool start() = 0;

    /// Stop
    virtual void stop() = 0;

    /// Get the component state
    virtual bool isRunning() const = 0;
};

/// Lifecycle listener
class IServerLifecycleListener {
public:
    virtual ~IServerLifecycleListener() = default;

    /// After config is loaded
    virtual void onConfigLoaded(const ServerConfig&) {}

    /// Initialization started
    virtual void onInitializeStart() {}

    /// Initialization complete
    virtual void onInitializeComplete(bool) {}

    /// Startup started
    virtual void onStartupStart() {}

    /// Startup complete
    virtual void onStartupComplete(bool) {}

    /// Shutdown started
    virtual void onShutdownStart() {}

    /// Shutdown complete
    virtual void onShutdownComplete() {}

    /// Phase transition
    virtual void onPhaseChanged(StartupPhase, StartupPhase) {}
};

/// Default lifecycle listener
class DefaultLifecycleListener : public IServerLifecycleListener {
public:
    void onConfigLoaded(const ServerConfig& config) override {
        std::cout << "[Server] Config loaded: " << config.name << std::endl;
    }

    void onInitializeStart() override {
        std::cout << "[Server] Initializing..." << std::endl;
    }

    void onInitializeComplete(bool success) override {
        std::cout << "[Server] Initialization "
                  << (success ? "succeeded" : "failed") << std::endl;
    }

    void onStartupStart() override {
        std::cout << "[Server] Starting..." << std::endl;
    }

    void onStartupComplete(bool success) override {
        std::cout << "[Server] Startup "
                  << (success ? "succeeded" : "failed") << std::endl;
    }

    void onShutdownStart() override {
        std::cout << "[Server] Shutting down..." << std::endl;
    }

    void onShutdownComplete() override {
        std::cout << "[Server] Shutdown complete" << std::endl;
    }

    void onPhaseChanged(StartupPhase from, StartupPhase to) override {
        const char* phaseNames[] = {
            "PreInit", "InitComponents", "PostInit", "StartNetworking", "Ready"
        };
        std::cout << "[Server] Phase: " << phaseNames[static_cast<int>(from)]
                  << " -> " << phaseNames[static_cast<int>(to)] << std::endl;
    }
};

/// Server statistics
struct ServerStats {
    uint64_t startTime;           // start time (ms timestamp)
    uint64_t uptime;              // uptime (ms)
    uint32_t currentConnections;  // current connection count
    uint32_t totalConnections;    // total connections
    uint64_t totalBytesReceived;  // total bytes received
    uint64_t totalBytesSent;      // total bytes sent
    uint32_t requestsPerSecond;   // requests per second
    double cpuUsage;              // CPU usage
    double memoryUsage;           // memory usage (MB)

    ServerStats()
        : startTime(0), uptime(0)
        , currentConnections(0), totalConnections(0)
        , totalBytesReceived(0), totalBytesSent(0)
        , requestsPerSecond(0), cpuUsage(0.0), memoryUsage(0.0) {}
};

/// Game server base class
class GameServer {
public:
    GameServer();
    virtual ~GameServer();

    /// No copy / no move
    GameServer(const GameServer&) = delete;
    GameServer& operator=(const GameServer&) = delete;

    /// Set the configuration
    void setConfig(const ServerConfig& config);

    /// Add a component
    void addComponent(std::shared_ptr<IServerComponent> component);

    /// Set the lifecycle listener
    void setLifecycleListener(IServerLifecycleListener* listener);

    /// Initialize the server
    bool initialize();

    /// Start the server
    bool start();

    /// Stop the server
    void stop();

    /// Run blocking (until the server stops)
    void run();

    /// Get the server state
    ServerState getState() const { return state_; }

    /// Get statistics
    ServerStats getStats() const;

    /// Get the configuration
    const ServerConfig& getConfig() const { return config_; }

    /// Whether running
    bool isRunning() const { return state_ == ServerState::Running; }

protected:
    /// Override in subclasses: custom initialization
    virtual bool onInitialize() { return true; }

    /// Override in subclasses: custom startup
    virtual bool onStart() { return true; }

    /// Override in subclasses: custom shutdown
    virtual void onStop() {}

    /// Override in subclasses: main loop (called every frame)
    virtual void onUpdate() {}

    /// Notify a phase transition
    void notifyPhaseChanged(StartupPhase phase);

private:
    bool initializeComponents();
    bool startComponents();
    void stopComponents();
    void updateStats();
    void mainLoop();

    ServerConfig config_;
    ServerState state_;
    StartupPhase currentPhase_;
    ServerStats stats_;

    std::vector<std::shared_ptr<IServerComponent>> components_;
    IServerLifecycleListener* lifecycleListener_;

    std::atomic<bool> running_;
    std::thread mainThread_;
    std::thread statsThread_;

    mutable std::mutex mutex_;
};

/// Server builder
class ServerBuilder {
public:
    ServerBuilder();

    /// Set the server name
    ServerBuilder& name(const std::string& name);

    /// Set the bind address
    ServerBuilder& bind(const std::string& host, uint16_t port);

    /// Set the thread count
    ServerBuilder& threads(int count);

    /// Set the max connection count
    ServerBuilder& maxConnections(int count);

    /// Set the config file
    ServerBuilder& configFile(const std::string& path);

    /// Add a component
    ServerBuilder& component(std::shared_ptr<IServerComponent> component);

    /// Set the lifecycle listener
    ServerBuilder& lifecycleListener(IServerLifecycleListener* listener);

    /// Build the server
    std::unique_ptr<GameServer> build();

private:
    ServerConfig config_;
    std::vector<std::shared_ptr<IServerComponent>> components_;
    IServerLifecycleListener* lifecycleListener_;
};

/// Convenience macros
#define SERVER_NAME(name) \
    std::string getServerName() const override { return name; }

#define CONFIG_PARAM(type, name, defaultValue) \
    type get##name() const { return config_.name; }

//==============================================================================
// Predefined components
//==============================================================================

/// Logging component
class LoggingComponent : public IServerComponent {
public:
    explicit LoggingComponent(const std::string& logPath);

    std::string getName() const override { return "Logging"; }
    bool initialize(const ServerConfig& config) override;
    bool start() override { return true; }
    void stop() override;
    bool isRunning() const override { return running_; }

private:
    std::string logPath_;
    std::atomic<bool> running_{false};
};

/// Timer component
class TimerComponent : public IServerComponent {
public:
    TimerComponent();

    std::string getName() const override { return "Timer"; }
    bool initialize(const ServerConfig& config) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

private:
    std::atomic<bool> running_{false};
};

/// Network component
class NetworkComponent : public IServerComponent {
public:
    explicit NetworkComponent(uint16_t port);

    std::string getName() const override { return "Network"; }
    bool initialize(const ServerConfig& config) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

    uint16_t getPort() const { return port_; }

private:
    uint16_t port_;
    std::atomic<bool> running_{false};
};

/// RPC component
class RpcComponent : public IServerComponent {
public:
    RpcComponent();

    std::string getName() const override { return "RPC"; }
    bool initialize(const ServerConfig& config) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

private:
    std::atomic<bool> running_{false};
};

/// Database component
class DatabaseComponent : public IServerComponent {
public:
    DatabaseComponent();

    std::string getName() const override { return "Database"; }
    bool initialize(const ServerConfig& config) override;
    bool start() override;
    void stop() override;
    bool isRunning() const override { return running_; }

private:
    std::atomic<bool> running_{false};
};

} // namespace server
} // namespace apollo
