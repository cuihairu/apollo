#pragma once

#include "apollo/net/adapters/sdnet_sscp.h"
#include "apollo/net/adapters/sdnet_util.h"
#include "apollo/net/adapters/sdnet_connection.h"
#include "apollo/net/net.h"
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>

namespace apollo {
namespace net {
namespace adapters {

/**
 * @brief SDNet session base class
 *
 * Adapts the ISSSession interface while also providing the Apollo abstract
 * interface
 */
class SDNetSessionBase : public SSCP::ISSSession {
public:
    SDNetSessionBase()
        : apolloSession_(nullptr)
        , nativeConnection_(nullptr)
        , sessionId_(0)
        , lastHeartbeat_(0)
        , active_(false)
        , activeClose_(false) {}

    virtual ~SDNetSessionBase() = default;

    // ISSSession interface implementation (called by SDNet)
    void SetConnection(SSCP::ISSConnection* poConnection) override {
        nativeConnection_ = poConnection;
        if (apolloSession_) {
            apolloSession_->setConnection(
                poConnection ? &sdnetConnection_ : nullptr
            );
        }
    }

    void OnEstablish() override {
        active_ = true;
        lastHeartbeat_ = getCurrentTimeMs();
        sdnetConnection_.setNativeConnection(nativeConnection_);
        if (apolloSession_) {
            apolloSession_->onEstablish(&sdnetConnection_);
        }
        handleEstablish();
    }

    void OnTerminate() override {
        active_ = false;
        if (apolloSession_) {
            apolloSession_->onTerminate(
                activeClose_ ? TerminateReason::UserClose : TerminateReason::RemoteClose
            );
        }
        handleTerminate(activeClose_ ? TerminateReason::UserClose : TerminateReason::RemoteClose);
        nativeConnection_ = nullptr;
    }

    bool OnError(SSCP::INT32 nModuleErr, SSCP::INT32 nSysErr) override {
        (void)nSysErr;
        if (apolloSession_) {
            apolloSession_->onError(nModuleErr, "");
        }
        handleError(nModuleErr, "");
        return true;
    }

    void OnRecv(const char* pBuf, SSCP::UINT32 dwLen) override {
        lastHeartbeat_ = getCurrentTimeMs();
        if (apolloSession_) {
            apolloSession_->onRecv(pBuf, dwLen);
        }
        handlePacket(pBuf, dwLen);
    }

    void Release() override {
        delete this;
    }

    void ActiveClose() override { activeClose_ = true; }
    bool IsActiveClose() override { return activeClose_; }
    void SetActiveClose(bool bFlag) override { activeClose_ = bFlag; }

    // Apollo session accessors
    void setApolloSession(Session* session) {
        apolloSession_ = session;
    }

    void setSessionId(std::uint64_t id) { sessionId_ = id; }

    Session* getApolloSession() const { return apolloSession_; }

    // State queries
    bool isActive() const { return active_; }
    uint64_t getLastHeartbeat() const { return lastHeartbeat_; }
    bool isTimeout(uint64_t currentTime, uint64_t timeoutMs) const {
        if (lastHeartbeat_ == 0) return false;
        return (currentTime - lastHeartbeat_) >= timeoutMs;
    }

protected:
    /**
     * @brief Overridden by subclasses to handle concrete business logic
     */
    virtual void handleEstablish() {}
    virtual void handleTerminate(TerminateReason reason) {}
    virtual void handlePacket(const char* data, uint32_t length) {}
    virtual void handleError(int32_t errorCode, const char* errorMsg) {}

    Session* apolloSession_;
    SSCP::ISSConnection* nativeConnection_;
    uint64_t sessionId_;
    uint64_t lastHeartbeat_;
    bool active_;
    bool activeClose_;
    SDNetConnection sdnetConnection_;
};

/**
 * @brief SDNet session adapter
 *
 * Implements Apollo's Session interface, delegating internally to
 * SDNetSessionBase
 */
class SDNetSession : public Session {
public:
    explicit SDNetSession(SDNetSessionBase* nativeSession)
        : nativeSession_(nativeSession)
        , connection_(nullptr)
        , sessionId_(generateSessionId())
        , lastHeartbeat_(0)
        , active_(false) {
        if (nativeSession_) {
            nativeSession_->setApolloSession(this);
            nativeSession_->setSessionId(sessionId_);
        }
    }

    ~SDNetSession() override {
        // Lifetime is managed by SDNet
    }

    // Session interface implementation
    void onEstablish(Connection* connection) override {
        connection_ = connection;
        active_ = true;
        updateHeartbeat();
    }

    void onTerminate(TerminateReason reason) override {
        (void)reason;
        active_ = false;
        connection_ = nullptr;
    }

    uint32_t onRecv(const char* data, uint32_t length) override {
        updateHeartbeat();
        return length; // SDNet calls the native session
    }

    void onError(int32_t errorCode, const char* errorMsg) override {
        (void)errorCode;
        (void)errorMsg;
    }

    uint64_t getSessionId() const override { return sessionId_; }

    Connection* getConnection() const override { return connection_; }

    void setConnection(Connection* connection) override {
        connection_ = connection;
    }

    bool isActive() const override {
        return active_ || (nativeSession_ && nativeSession_->isActive());
    }

    void updateHeartbeat() override {
        lastHeartbeat_ = getCurrentTimeMs();
    }

    uint64_t getLastHeartbeat() const override {
        if (nativeSession_) {
            return nativeSession_->getLastHeartbeat();
        }
        return lastHeartbeat_;
    }

    bool isTimeout(uint64_t currentTime, uint64_t timeoutMs) const override {
        if (nativeSession_) {
            return nativeSession_->isTimeout(currentTime, timeoutMs);
        }
        if (lastHeartbeat_ == 0) return false;
        return (currentTime - lastHeartbeat_) >= timeoutMs;
    }

    // SDNet-specific methods
    SDNetSessionBase* getNativeSession() const { return nativeSession_; }

private:
    static uint64_t generateSessionId() {
        static std::atomic<uint64_t> counter{1};
        return counter.fetch_add(1);
    }

    SDNetSessionBase* nativeSession_;
    Connection* connection_;
    uint64_t sessionId_;
    uint64_t lastHeartbeat_;
    bool active_;
};

/**
 * @brief SDNet session factory adapter
 *
 * Adapts Apollo's SessionFactory to SDNet's ISSSessionFactory
 */
class SDNetSessionFactory : public SSCP::ISSSessionFactory {
public:
    explicit SDNetSessionFactory(SessionFactoryPtr apolloFactory)
        : apolloFactory_(std::move(apolloFactory)) {}

    ~SDNetSessionFactory() override = default;

    // ISSSessionFactory interface implementation
    SSCP::ISSSession* CreateSession(SSCP::ISSConnection* poConnection) override {
        if (!apolloFactory_) return nullptr;

        // Create the Apollo session
        SessionPtr apolloSession = apolloFactory_->createSession();
        if (!apolloSession) return nullptr;

        // Create the SDNet native session
        auto* nativeSession = createNativeSession(apolloSession);
        if (nativeSession) {
            nativeSession->SetConnection(poConnection);
            // Save the session mapping
            sessions_[poConnection] = apolloSession;
        }

        return nativeSession;
    }

    SessionPtr getApolloSession(SSCP::ISSConnection* connection) const {
        auto it = sessions_.find(connection);
        return it != sessions_.end() ? it->second : nullptr;
    }

    void removeSession(SSCP::ISSConnection* connection) {
        sessions_.erase(connection);
    }

private:
    virtual SDNetSessionBase* createNativeSession(const SessionPtr& apolloSession) = 0;

    SessionFactoryPtr apolloFactory_;
    std::unordered_map<SSCP::ISSConnection*, SessionPtr> sessions_;
};

/**
 * @brief Generic SDNet session factory template
 *
 * @tparam NativeSessionType SDNet native session type, must derive from
 * SDNetSessionBase
 */
template <typename NativeSessionType>
class TemplateSDNetSessionFactory : public SDNetSessionFactory {
public:
    explicit TemplateSDNetSessionFactory(SessionFactoryPtr apolloFactory)
        : SDNetSessionFactory(std::move(apolloFactory)) {}

private:
    SDNetSessionBase* createNativeSession(const SessionPtr& apolloSession) override {
        auto* nativeSession = new NativeSessionType();
        nativeSession->setApolloSession(apolloSession.get());
        return nativeSession;
    }
};

} // namespace adapters
} // namespace net
} // namespace apollo
