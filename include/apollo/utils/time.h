#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <ctime>
#include <iostream>
#include <functional>

namespace apollo {
namespace utils {

//==============================================================================
// Time - time utilities
//==============================================================================

/**
 * @brief Time utilities
 *
 * High-precision time measurement, time formatting, etc.
 */
class Time {
public:
    /**
     * @brief Timestamp type (milliseconds)
     */
    using Timestamp = int64_t;

    /**
     * @brief Current timestamp in milliseconds
     */
    static Timestamp now() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count();
    }

    /**
     * @brief Current timestamp in microseconds
     */
    static int64_t nowMicroseconds() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count();
    }

    /**
     * @brief Current timestamp in nanoseconds
     */
    static int64_t nowNanoseconds() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count();
    }

    /**
     * @brief System time (Unix timestamp, seconds)
     */
    static time_t unixTime() {
        return std::time(nullptr);
    }

    /**
     * @brief Format a time point
     *
     * @param timestamp Unix timestamp (seconds)
     * @param format format string
     * @return formatted time string
     */
    static std::string format(time_t timestamp, const char* format = "%Y-%m-%d %H:%M:%S") {
        std::tm tm;
#ifdef _WIN32
        localtime_s(&tm, &timestamp);
#else
        localtime_r(&timestamp, &tm);
#endif
        char buffer[64];
        std::strftime(buffer, sizeof(buffer), format, &tm);
        return std::string(buffer);
    }

    /**
     * @brief Format the current time
     */
    static std::string formatNow(const char* format = "%Y-%m-%d %H:%M:%S") {
        return Time::format(unixTime(), format);
    }

    /**
     * @brief Date string
     */
    static std::string dateStr(time_t timestamp) {
        return format(timestamp, "%Y-%m-%d");
    }

    /**
     * @brief Time-of-day string
     */
    static std::string timeStr(time_t timestamp) {
        return format(timestamp, "%H:%M:%S");
    }

    /**
     * @brief Date-time string (filename-safe)
     */
    static std::string dateTimeStr(time_t timestamp) {
        return format(timestamp, "%Y%m%d_%H%M%S");
    }

    /**
     * @brief Parse a time string
     *
     * @param str time string
     * @param format format string
     * @return Unix timestamp
     */
    static time_t parse(const std::string& str, const char* format = "%Y-%m-%d %H:%M:%S") {
        std::tm tm = {};
#ifdef _WIN32
        sscanf_s(str.c_str(), format,
            &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
            &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
        tm.tm_year -= 1900;
        tm.tm_mon -= 1;
#else
        strptime(str.c_str(), format, &tm);
#endif
        return std::mktime(&tm);
    }

    /**
     * @brief Timestamp to human-readable string
     */
    static std::string toString(Timestamp ms) {
        time_t sec = static_cast<time_t>(ms / 1000);
        int millis = static_cast<int>(ms % 1000);
        std::string base = format(sec);
        char buffer[8];
        snprintf(buffer, sizeof(buffer), ".%03d", millis);
        return base + buffer;
    }
};

//==============================================================================
// Timer - high-precision stopwatch
//==============================================================================

/**
 * @brief High-precision stopwatch
 *
 * Measures code execution time
 */
class Timer {
public:
    using Clock = std::chrono::high_resolution_clock;
    using TimePoint = std::chrono::time_point<Clock>;
    using Duration = std::chrono::duration<double>;

    /**
     * @brief Constructor; timing starts immediately
     */
    Timer() : start_(Clock::now()) {}

    /**
     * @brief Reset the stopwatch
     */
    void reset() {
        start_ = Clock::now();
    }

    /**
     * @brief Elapsed time (seconds)
     */
    double elapsed() const {
        return std::chrono::duration_cast<Duration>(Clock::now() - start_).count();
    }

    /**
     * @brief Elapsed time (milliseconds)
     */
    double elapsedMillis() const {
        return elapsed() * 1000.0;
    }

    /**
     * @brief Elapsed time (microseconds)
     */
    double elapsedMicros() const {
        return elapsed() * 1000000.0;
    }

private:
    TimePoint start_;
};

//==============================================================================
// ScopeTimer - scoped stopwatch
//==============================================================================

/**
 * @brief Scoped stopwatch
 *
 * Automatically reports elapsed time on destruction
 */
class ScopeTimer {
public:
    using Callback = std::function<void(double)>;

    /**
     * @brief Constructor
     *
     * @param name stopwatch name
     * @param output whether to print to stdout
     */
    explicit ScopeTimer(const std::string& name, bool output = true)
        : name_(name), output_(output) {}

    /**
     * @brief Constructor (custom callback)
     */
    explicit ScopeTimer(Callback callback)
        : callback_(std::move(callback)) {}

    ~ScopeTimer() {
        double elapsed = timer_.elapsedMillis();
        if (callback_) {
            callback_(elapsed);
        } else if (output_) {
            std::cout << "[" << name_ << "] " << elapsed << " ms" << std::endl;
        }
    }

private:
    std::string name_;
    bool output_;
    Callback callback_;
    Timer timer_;
};

//==============================================================================
// FpsCalculator - FPS calculator
//==============================================================================

/**
 * @brief FPS calculator
 *
 * Frame-rate computation for game rendering and similar scenarios
 */
class FpsCalculator {
public:
    /**
     * @brief Constructor
     *
     * @param updateInterval update interval (milliseconds)
     */
    explicit FpsCalculator(Time::Timestamp updateInterval = 500)
        : updateInterval_(updateInterval)
        , lastUpdateTime_(Time::now())
        , frameCount_(0)
        , fps_(0.0f) {}

    /**
     * @brief Update the frame counter
     */
    void update() {
        ++frameCount_;
        Time::Timestamp now = Time::now();

        if (now - lastUpdateTime_ >= updateInterval_) {
            double elapsed = static_cast<double>(now - lastUpdateTime_) / 1000.0;
            fps_ = static_cast<float>(frameCount_ / elapsed);
            frameCount_ = 0;
            lastUpdateTime_ = now;
        }
    }

    /**
     * @brief Current FPS
     */
    float getFps() const {
        return fps_;
    }

    /**
     * @brief Frame time (milliseconds)
     */
    float getFrameTime() const {
        return (fps_ > 0.0f) ? (1000.0f / fps_) : 0.0f;
    }

private:
    Time::Timestamp updateInterval_;
    Time::Timestamp lastUpdateTime_;
    uint32_t frameCount_;
    float fps_;
};

} // namespace utils
} // namespace apollo
