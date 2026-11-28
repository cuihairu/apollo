// Contract route table implementation (net M1 core, increment 2).

#include "apollo/net/link/route_table.hpp"

#include <cstdlib>

namespace apollo::net::link {

bool RouteTable::add(RouteEntry entry) {
    const auto [it, inserted] = entries_.try_emplace(entry.id, std::move(entry));
    return inserted;
}

const RouteEntry* RouteTable::find(std::uint16_t id) const {
    const auto it = entries_.find(id);
    return it == entries_.end() ? nullptr : &it->second;
}

void RouteTable::set_meta(std::string schema_hash, std::string client_hash,
                          std::string internal_hash) {
    schema_hash_ = std::move(schema_hash);
    client_hash_ = std::move(client_hash);
    internal_hash_ = std::move(internal_hash);
}

std::uint64_t route_version_from_hash(const std::string& hash_hex) {
    // First 16 hex characters → big-endian u64; short/non-hex strings are
    // parsed best-effort by prefix (a mismatch only has to be detectable).
    std::uint64_t v = 0;
    std::size_t taken = 0;
    for (char c : hash_hex) {
        if (taken >= 16) {
            break;
        }
        int d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            break;
        }
        v = (v << 4) | static_cast<std::uint64_t>(d);
        ++taken;
    }
    // With taken=0 (empty/non-hex) the shift amount would be 64 = UB (x86
    // masks it to 0 by modulo luck, ARM does not), so return 0 directly;
    // with taken≥1 the shift is ≤60 and safe.
    if (taken == 0) {
        return 0;
    }
    if (taken < 16) {
        v <<= 4 * (16 - taken);
    }
    return v;
}

std::vector<std::uint64_t> compat_route_versions_from_text(const std::string& text) {
    std::vector<std::uint64_t> out;
    std::string token;
    auto flush_token = [&] {
        if (token.empty()) {
            return;  // Skip empty segments (consecutive separators / trailing comma)
        }
        const std::uint64_t v = route_version_from_hash(token);
        token.clear();
        if (v != 0) {
            out.push_back(v);  // Skip zero values (empty/non-hex): an empty slot in the window carries no meaning
        }
    };
    for (const char c : text) {
        if (c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            flush_token();
        } else {
            token.push_back(c);
        }
    }
    flush_token();
    return out;
}

std::vector<std::uint64_t> compat_route_versions_from_env() {
    if (const char* raw = std::getenv("APOLLO_ROUTE_COMPAT")) {
        return compat_route_versions_from_text(raw);
    }
    return {};
}

}  // namespace apollo::net::link
