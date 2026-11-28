#pragma once

#include "apollo/game/session/directory_mirror.hpp"
#include "apollo/game/session/fleet_recovery.hpp"
#include "apollo/net/discovery/discovery.hpp"
#include "apollo/net/discovery/udp_transport.hpp"
#include "apollo/protocol/messages.hpp"
#include "login/config.hpp"
#include "login/m1_admission_server.hpp"
#include "login/m1_base_client.hpp"
#include "login/m1_service_register_server.hpp"
#include "login/service_registry.hpp"
#include "online_directory/online_directory.hpp"
#include <condition_variable>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace login {

namespace protocol = apollo::protocol;

using PlayerID = uint64_t;
using SessionID = uint64_t;

// Login attempt record
struct LoginAttempt {
    int attempts;
    int64_t lastAttemptMs;
    int64_t lockoutUntilMs;
};

// User information
struct UserInfo {
    PlayerID playerId;
    std::string username;
    std::string passwordHash;  // should really be bcrypt or the like
    int64_t lastLoginMs;
    int64_t createdAtMs;
};

// Authenticator
class Authenticator {
public:
    explicit Authenticator(const LoginConfig& config);

    // Verify account and password
    bool authenticate(const std::string& username, const std::string& password,
                     PlayerID& outPlayerId, std::string& errorMessage);

    // Check whether the account is locked out
    bool isLockedOut(const std::string& username);

    // Record a login attempt
    void recordAttempt(const std::string& username, bool success);

private:
    LoginConfig config_;
    mutable std::mutex mutex_;

    // User database (simplified; should really be loaded from BaseApp)
    std::unordered_map<std::string, UserInfo> users_;

    // Login attempt records
    std::unordered_map<std::string, LoginAttempt> loginAttempts_;

    // Initialize test users
    void initTestUsers();

    int64_t getCurrentTimeMs() const;
};

// Gateway allocator
class GatewayAllocator {
public:
    explicit GatewayAllocator(const LoginConfig& config);

    // Select the optimal gateway
    std::string selectGateway();

    // Update gateway load
    void updateGatewayLoad(const std::string& gatewayUrl, int connections);

private:
    LoginConfig config_;
    mutable std::mutex mutex_;

    struct GatewayInfo {
        std::string url;
        int connections;
        int64_t lastUpdateMs;
    };
    std::vector<GatewayInfo> gateways_;

    int64_t getCurrentTimeMs() const;
};

// Session manager
class SessionManager {
public:
    explicit SessionManager(const LoginConfig& config);

    // Create a session
    SessionID createSession(PlayerID playerId, const std::string& gatewayUrl, std::string& outLoginTicket);

    // Validate a session
    bool validateSession(SessionID sessionId, const std::string& loginTicket,
                         PlayerID& outPlayerId, std::string& outGatewayUrl);

    // Cross-peer admission validation (L174): the ticket is the primary key of
    // the cross-peer credential -- the gateway session id and the login session
    // id belong to two separate id spaces and need not match. Look up the login
    // session by ticket and return the login session id for observation and
    // directory tracking.
    bool validateSessionByTicket(const std::string& loginTicket,
                                 SessionID& outSessionId,
                                 PlayerID& outPlayerId,
                                 std::string& outGatewayUrl);

    // Remove a session
    void removeSession(SessionID sessionId);

    // Clean up expired sessions
    void cleanupExpiredSessions();

private:
    LoginConfig config_;
    mutable std::mutex mutex_;

    struct SessionInfo {
        SessionID sessionId;
        PlayerID playerId;
        std::string gatewayUrl;
        std::string loginTicket;
        int64_t createdAtMs;
        int64_t lastAccessMs;
    };
    std::unordered_map<SessionID, SessionInfo> sessions_;
    std::unordered_map<std::string, SessionID> tickets_;

    std::atomic<uint64_t> nextSessionId_{1};

    int64_t getCurrentTimeMs() const;
    std::string generateLoginTicket(PlayerID playerId, SessionID sessionId) const;
};

// LoginApp server
class LoginServer {
public:
    explicit LoginServer(const LoginConfig& config);
    ~LoginServer();

    // Start the server
    void start();

    // Stop the server
    void stop();

    // Whether it is running
    bool isRunning() const { return running_; }
    online_directory::OnlineDirectory* onlineDirectory() noexcept { return directory_.get(); }
    std::uint16_t admissionPort() const { return m1Admission_ ? m1Admission_->listenPort() : 0; }
    // Service directory registry observation face (L123; acceptance happens on
    // the M1 service-registration face pump thread -- cross-thread read-only
    // counts/lookups follow the same contract as the WorldApp registry)
    ServiceRegistry* serviceRegistry() noexcept { return serviceRegistry_.get(); }
    // Position-projection ledger observation face (L115; acceptance happens on
    // the M1 service-registration face pump thread -- cross-thread read-only
    // counts/lookups follow the same contract as serviceRegistry)
    PositionProjectionRegistry* positionProjectionRegistry() noexcept {
        return positionProjectionRegistry_.get();
    }
    std::uint16_t serviceRegisterPort() const {
        return m1ServiceRegister_ ? m1ServiceRegister_->listenPort() : 0;
    }
    // Rejected-frame count pass-through (test/ops observation face; face off = 0)
    std::uint64_t serviceRegisterRejectedFrames() const {
        return m1ServiceRegister_ ? m1ServiceRegister_->rejectedFrames() : 0;
    }
    // Fleet-recovery intake actual bound port (recoveryPort = 0 binding =
    // kernel-assigned; dial key for tests/drills). Face off = 0.
    std::uint16_t recoveryListenPort() const { return recoveryFeed_.port(); }
    // Death-subscription feed actual bound port (return address for machined
    // death notifications; face off = 0)
    std::uint16_t deathFeedPort() const { return deathFeed_.port(); }
    std::vector<std::uint8_t> dispatchRequest(const std::vector<std::uint8_t>& request);

    // Gateway assignment request handling (pass-through from the M1 admission
    // face handler -- full MessageCodec frames in and out, session-validation
    // logic forks zero from the M1 face pass-through)
    std::vector<uint8_t> handleGatewayAssignRequest(const std::vector<uint8_t>& request);

    // Base activation peer-link readiness observation face (L174; for
    // orchestration/tests, must not replace business waiting -- after dialing,
    // activation is still governed by the RPC reply). Face off / not assembled
    // = false.
    bool baseActivationReady() const {
        return worldStoreClient_ && worldStoreClient_->peerUp();
    }

private:
    // Fleet-face main loop (P3-1 re-home, one-second tick): recovery intake
    // receive/convergence, periodic full snapshots, death-row window scans,
    // death-subscription refresh and feed handling. The thread starts only when
    // at least one face is enabled.
    void fleetLoop();

    // Handle a login request
    std::vector<uint8_t> handleLoginRequest(const std::vector<uint8_t>& request);

    // Handle a heartbeat
    std::vector<uint8_t> handlePing(const std::vector<uint8_t>& request);

    bool preparePlayerOnline(PlayerID playerId, SessionID sessionId,
                             const std::string& gatewayUrl, std::string& errorMessage);
    static bool parseGatewayEndpoint(const std::string& gatewayUrl,
                                     std::string& outHost, uint16_t& outPort);

    LoginConfig config_;
    std::unique_ptr<online_directory::OnlineDirectory> directory_;
    std::mutex cleanupMutex_;
    std::condition_variable cleanupWake_;
    std::unique_ptr<Authenticator> authenticator_;
    std::unique_ptr<GatewayAllocator> gatewayAllocator_;
    std::unique_ptr<SessionManager> sessionManager_;
    std::atomic<bool> running_{false};

    std::thread cleanupThread_;

    // M1 admission acceptance face (P4-4 batch item 1; m1Port = 0 = not
    // assembled)
    std::unique_ptr<M1AdmissionServer> m1Admission_;

    // Service-directory registration acceptance face (L123 first slice;
    // explicit opt-in -- assembled only when the CLI passes
    // --service-register-port, otherwise not assembled; port 0 = kernel-assigned)
    std::unique_ptr<ServiceRegistry> serviceRegistry_;
    // Space execution-position projection ledger (L115; 968 acceptance is
    // assembled along with the registration face; face absent = accounting but no
    // acceptance -- the ledger stays resident (observable even with the face off),
    // same contract as registry)
    std::unique_ptr<PositionProjectionRegistry> positionProjectionRegistry_;
    std::unique_ptr<M1ServiceRegisterServer> m1ServiceRegister_;

    // M1 base client face (P4-4 batch item 3; worldStoreM1Port = 0 = not
    // assembled, absent RPC face = degradation seam throw)
    std::unique_ptr<M1BaseClient> worldStoreClient_;

    // M1 manager client face (P4-4 batch item 4; m1OnlineDirectoryPort = 0 = not
    // assembled, same as above)
    std::unique_ptr<M1BaseClient> m1OnlineDirectoryClient_;

    // ---- Fleet faces (P3-1 re-home: with baseappmgr retired the directory
    //      owner is the Login process; the old process shell's three faces were
    //      ported here -- mirror publisher / recovery intake / death
    //      subscription) ----
    // Directory mirror owner face (increment 2): events -> Delta + periodic
    // snapshots; mirrorPort = 0 off
    apollo::net::discovery::UdpBeaconTransport mirrorTransport_;
    std::shared_ptr<apollo::game::session::DirectoryPublisher> mirrorPublisher_;

    // Recovery-phase intake face (increment 3): FullReport reception +
    // convergence adjudication; recoveryPort = 0 off. The intake callback lands
    // in directory_ (assembled by start())
    apollo::net::discovery::UdpFeed recoveryFeed_;
    std::unique_ptr<apollo::game::session::FleetRecoveryCoordinator> recovery_;

    // Death-subscription face: machined death notifications -> directory
    // death-row window handling; machinedPort = 0 off
    apollo::net::discovery::UdpFeed deathFeed_;
    apollo::net::discovery::UdpBeaconTransport deathTransport_;
    std::unique_ptr<apollo::net::discovery::DeathListener> deathListener_;

    std::thread fleetThread_;
};

} // namespace login