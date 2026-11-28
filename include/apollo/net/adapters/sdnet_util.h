#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

namespace apollo {
namespace net {
namespace adapters {

/**
 * @brief SDNet network backend identifier
 */
constexpr const char* SDNET_BACKEND = "sdnet";

/**
 * @brief Get the current timestamp (milliseconds)
 */
inline uint64_t getCurrentTimeMs() {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

/**
 * @brief IP address conversion utilities
 */
class IpAddressConverter {
public:
    /**
     * @brief UINT32 IP to string
     */
    static std::string ipToString(uint32_t ip) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u",
                 ip & 0xFF,
                 (ip >> 8) & 0xFF,
                 (ip >> 16) & 0xFF,
                 (ip >> 24) & 0xFF);
        return std::string(buffer);
    }

    /**
     * @brief String to UINT32 IP
     */
    static uint32_t ipFromString(const std::string& ip) {
        unsigned int a = 0, b = 0, c = 0, d = 0;
        if (sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
            return (d << 24) | (c << 16) | (b << 8) | a;
        }
        return 0;
    }
};

} // namespace adapters
} // namespace net
} // namespace apollo
