#pragma once

#include <cstdint>
#include <functional>
#include <memory>

namespace apollo {
namespace core {
namespace timer {

/**
 * @brief Timer ID type
 */
using TimerId = uint64_t;

/**
 * @brief Invalid timer ID
 */
constexpr TimerId INVALID_TIMER_ID = 0;

/**
 * @brief Timer callback function type
 *
 * @param timerId ID of the timer that fired
 * @param userData user data pointer
 */
using TimerCallback = std::function<void(TimerId timerId, void* userData)>;

/**
 * @brief Timer callback interface
 *
 * Provides an interface style similar to SSEngine ISSTimer
 */
class ITimerCallback {
public:
    virtual ~ITimerCallback() = default;

    /**
     * @brief Invoked when a timer times out
     *
     * @param timerId timer ID
     */
    virtual void onTimer(TimerId timerId) = 0;
};

/**
 * @brief Timer flags
 */
enum class TimerFlag : uint32_t {
    None        = 0,    ///< no special flag
    Once        = 1,    ///< one-shot timer, deleted automatically after firing
    Infinite    = 2,    ///< infinite repeating timer (default)
};

/**
 * @brief Timer flag operations
 */
inline TimerFlag operator|(TimerFlag a, TimerFlag b) {
    return static_cast<TimerFlag>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline bool hasFlag(TimerFlag flags, TimerFlag flag) {
    return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(flag)) != 0;
}

} // namespace timer
} // namespace core
} // namespace apollo
