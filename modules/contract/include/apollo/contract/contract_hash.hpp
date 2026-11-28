/**
 * @file contract_hash.hpp
 * @brief schema_hash (sdk-contract §6): SHA-256(canonical contract content + generator version).
 *
 * The hash is computed over the canonical serialization, not raw file bytes --
 * layout-only changes leave the hash untouched, any semantic change (even one
 * that forgets to bump the manual version) must change the hash, which the
 * handshake then exposes.
 */

#pragma once

#include "apollo/contract/contract_model.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace apollo::contract {

/// Self-contained SHA-256 (no OpenSSL dependency -- the contract toolchain keeps crypto libraries out of its link graph).
class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t len);
    void update(std::string_view s) { update(s.data(), s.size()); }
    std::array<uint8_t, 32> finish();

    static std::string hex(std::string_view data);

private:
    void processBlock(const uint8_t* block);
    uint32_t state_[8];
    uint64_t totalLen_;
    uint8_t buffer_[64];
    size_t bufferLen_;
};

/// schema_hash = SHA-256(canonicalBundle(contract) + generatorVersion). Returns hex.
std::string computeSchemaHash(const Contract& c, const std::string& generatorVersion);

/// Dual-domain hash (sdk-contract §11.3 ②) = SHA-256(canonicalDomainBundle + generatorVersion).
/// Same algorithm as above, with the input filtered by domain -- an internal-only
/// change does not move client_hash (client handshake stays stable, client package
/// bytes unchanged), and a client-domain change does not move internal_hash; the
/// handshake uses client_hash, while internal_hash only serves as a server-side
/// same-batch assertion at deploy time.
std::string computeDomainHash(const Contract& c, const std::string& generatorVersion,
                              MsgDomain domain);

}  // namespace apollo::contract
