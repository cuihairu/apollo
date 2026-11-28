#pragma once

// contract_route.json loader (net M1 core · increment 2).
//
// Single contract source discipline: parsing happens only here (golden
// artifact → RouteTable IR). Every route consumer (dispatcher/link/tests)
// holds a RouteTable; there is no second parser implementation.
// On builds without nlohmann_json the whole file compiles empty (guarded by
// the APOLLO_NET_LINK_HAS_JSON gate).

#include "apollo/net/link/route_table.hpp"

#include <string>

#if APOLLO_NET_LINK_HAS_JSON

namespace apollo::net::link {

// Parse the full contract_route.json text → route table (including the three
// header hash metadata fields). Structural mismatch / routes not an array /
// an entry missing a field → false (the whole table is rejected, half a table
// is never loaded).
bool load_route_table_json(const std::string& text, RouteTable& out);

}  // namespace apollo::net::link

#endif  // APOLLO_NET_LINK_HAS_JSON