#pragma once

// Address-string helper (P4-4 batch 5: extracted from nng_wrapper.hpp after nng
// retirement — a pure string face with no transport semantics; the addressing
// format is shared by both consumer sides).

#include <cstdint>
#include <string>

namespace apollo::protocol {

// Create an address string
inline std::string make_url(const std::string& scheme, const std::string& host, uint16_t port) {
    return scheme + "://" + host + ":" + std::to_string(port);
}

inline std::string make_tcp_url(const std::string& host, uint16_t port) {
    return make_url("tcp", host, port);
}

inline std::string make_ipc_url(const std::string& path) {
    return "ipc://" + path;
}

inline std::string make_inproc_url(const std::string& name) {
    return "inproc://" + name;
}

} // namespace apollo::protocol
