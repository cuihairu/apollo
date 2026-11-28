#pragma once

// Roster digest (order-independent FNV-1a 64 -> 16-character hex string): the single source of truth for the
// issuer and admission sides using the same algorithm and contract. Migrated out of admission_credential.cpp
// into an inline header (D11 issuer=Base batch 3) -- Base's eligibility stamping (972 -> 973/976 roster_hash)
// and the cell-side enter verification share this function; the Base target does not link apollo_squad_instance
// (a heavy game library), and the inline header lets both sides obtain the same value with no link dependency.
//
// Members are treated as a set (sorted, then folded byte by byte), so the result does not depend on queueing
// order -- any roster change changes the digest.

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace squad_instance {
namespace roster_hash_detail {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

inline const std::array<char, 16>& hex_digits() {
    static const std::array<char, 16> digits = {
        '0', '1', '2', '3', '4', '5', '6', '7',
        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
    };
    return digits;
}

inline std::string to_hex(std::uint64_t value) {
    const auto& digits = hex_digits();
    std::string out(16, '\0');
    for (std::size_t i = 16; i-- > 0;) {
        out[i] = digits[value & 0xfULL];
        value >>= 4;
    }
    return out;
}

}  // namespace roster_hash_detail

// Roster digest: a reproducible fingerprint of the accepted-snapshot members. The order of `members` does
// not affect the result.
inline std::string roster_hash_of(const std::vector<std::uint64_t>& members) {
    std::vector<std::uint64_t> sorted(members);
    std::sort(sorted.begin(), sorted.end());
    std::uint64_t hash = roster_hash_detail::kFnvOffset;
    for (const auto member : sorted) {
        for (int shift = 0; shift < 8; ++shift) {
            hash ^= static_cast<std::uint8_t>((member >> (shift * 8)) & 0xffULL);
            hash *= roster_hash_detail::kFnvPrime;
        }
    }
    return roster_hash_detail::to_hex(hash);
}

}  // namespace squad_instance
