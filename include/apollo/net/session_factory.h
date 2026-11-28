#pragma once

#include "apollo/net/session.h"
#include <memory>

namespace apollo {
namespace net {

/**
 * @brief Session factory interface
 *
 * Responsible for creating session instances;
 * different server types may use different session implementations.
 */
class SessionFactory {
public:
    virtual ~SessionFactory() = default;

    /**
     * @brief Create a session instance
     * @return session pointer, or nullptr on failure
     */
    virtual SessionPtr createSession() = 0;

    /**
     * @brief Destroy a session instance
     */
    virtual void destroySession(Session* session) = 0;

    /**
     * @brief Get the session type name (for debugging)
     */
    virtual const char* getSessionTypeName() const = 0;
};

/**
 * @brief Session factory smart-pointer type
 */
using SessionFactoryPtr = std::shared_ptr<SessionFactory>;

/**
 * @brief Generic session factory template
 *
 * Simplifies implementing session factories.
 * @tparam T session type, must derive from Session
 */
template <typename T>
class TemplateSessionFactory : public SessionFactory {
public:
    SessionPtr createSession() override {
        return std::make_shared<T>();
    }

    void destroySession(Session* session) override {
        delete session;
    }

    const char* getSessionTypeName() const override {
        return typeid(T).name();
    }
};

} // namespace net
} // namespace apollo
