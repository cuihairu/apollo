#pragma once

// Contract route table (net M1 core · increment 2; sdk-contract §10.6
// subsection contract_route artifact + §11.3 domain segmentation: client
// 1-899 / internal 900+).
//
// The route table is the single query surface for dispatch by id, outbound
// whitelisting, and domain filtering — single source = the generator artifact
// contract_route.json (golden checked in). This table is not a data plane for
// a second contract parser implementation (parsing lives only in the
// route_json loader, whose IR is this table).

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace apollo::net::link {

struct RouteEntry {
    std::uint16_t id = 0;
    std::string name;
    std::string dir;      // C2S / S2C / P2P
    std::string channel;  // movement / attributes / events / control
    std::string domain;   // client / internal (sdk-contract §11.3)
    std::string binding;  // native / reflect
};

class RouteTable {
public:
    // Duplicate id → false (contract invariant: ids are unique, caught at
    // build time).
    bool add(RouteEntry entry);
    const RouteEntry* find(std::uint16_t id) const;
    std::size_t size() const { return entries_.size(); }

    // Metadata (contract_route.json header; filled by the loader, empty by
    // default).
    const std::string& schema_hash() const { return schema_hash_; }
    const std::string& client_hash() const { return client_hash_; }
    const std::string& internal_hash() const { return internal_hash_; }
    void set_meta(std::string schema_hash, std::string client_hash, std::string internal_hash);

private:
    std::unordered_map<std::uint16_t, RouteEntry> entries_;
    std::string schema_hash_;
    std::string client_hash_;
    std::string internal_hash_;
};

// schema_hash hex string → handshake route_version (first 8 bytes, big-endian
// u64). The handshake comparison only needs to detect a mismatch, it carries
// no integrity guarantee (integrity = mutual hash check of golden vs bin,
// one of the three load-time checks in sdk-contract §10.6, not at link layer).
std::uint64_t route_version_from_hash(const std::string& hash_hex);

// Compatibility window assembly text → set of handshake route_versions
// (sdk-contract §6 N/N-1 release window): comma/whitespace-separated list of
// older-generation schema_hash values, converted one by one using the
// route_version_from_hash contract. Empty segments are skipped, zero results
// are skipped (empty/all-invalid text = no window); a bad hash yields a window
// for an empty generation, surfaced at handshake time (old-generation peers
// are still rejected, never silently relaxed).
std::vector<std::uint64_t> compat_route_versions_from_text(const std::string& text);

// APOLLO_ROUTE_COMPAT environment variable → compatibility window set (read
// in one shot at process assembly time; unset/empty = no window). Rolling
// deployment ops surface has the same standing as existing environment
// assembly conventions (APOLLO_WEBHOOK_URL / APOLLO_ALERT_RULES /
// APOLLO_LOGGER_*).
std::vector<std::uint64_t> compat_route_versions_from_env();

}  // namespace apollo::net::link