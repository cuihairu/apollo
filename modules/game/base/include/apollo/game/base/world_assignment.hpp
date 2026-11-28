#pragma once

#include <cstdint>
#include <string>

namespace apollo::game::base {

struct WorldAssignment {
    std::uint32_t world_id = 0;
    std::uint64_t map_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t space_id = 0;
    std::uint64_t route_version = 0;
    // Topology version (D07 version domains kept separate; 915/918 topology_version
    // same source): the layout generation — advances when the layout evolves,
    // in a domain disjoint from the route version (positional routing watermark);
    // the two must not be inferred from each other. 0 = undeclared.
    std::uint64_t topology_version = 0;
    // Cell number owning the executing process (L116 first slice of field typing;
    // 915/918 cell_id same source): 0 = the executing process is unassigned —
    // the placement lands first, simulation-domain wiring comes with the
    // multi-cell batch.
    std::uint64_t cell_id = 0;
    // Simulation generation (execution-domain lifecycle watermark; 915/918
    // simulation_epoch same source); 0 = undeclared. Kept in a separate domain from
    // 968 management_epoch (management generation) — a management-plane generation
    // never stands in for the simulation-domain lifecycle.
    std::uint64_t simulation_epoch = 0;
    // Profile write-authority generation (L118 ownership domain; 915/918 write_gen
    // same source): the generation Base holds on its own write authority (same
    // source as the profile writeGen). Kept in a domain disjoint from
    // simulation_epoch (simulation-domain lifecycle), not inferable from each other
    // — migrating to another Base carrier does not move the simulation generation,
    // and simulation-domain wiring never writes on behalf of the ownership
    // generation; 0 = undeclared.
    std::uint64_t write_gen = 0;
    // M1 listening endpoint of the owning cell (L122 gateway direct-connect
    // endpoint discovery surface; 915/918/968 cell_host/cell_port same source):
    // the gateway connects straight to the owning cell to deliver simulation input,
    // without physical relay through the World management end. Empty host string =
    // endpoint undeclared (cell declared no listener / not registered); the gateway
    // falls back to World relay; port 0 = no listener. Carriage domain — the
    // placement row carries it verbatim and the gateway does not adjudicate on it
    // (the adjudication source remains the assignment_version watermark).
    std::string cell_host;
    std::uint32_t cell_port = 0;

    // M1 listening endpoint of the owning Base (D12 per-Base settlement routing;
    // 915/918 base_host/base_port same source): the login path dials the owning
    // Base endpoint as the placement lands, and the cell settlement surface dials
    // 958 per player on it. Empty host string = endpoint undeclared (Base plane
    // off / directory not picked up) — the settlement surface falls back to the
    // single-Base configuration (carriage domain, no invented values).
    std::string base_host;
    std::uint32_t base_port = 0;

    [[nodiscard]] bool is_assigned() const noexcept {
        return world_id != 0 || instance_id != 0 || space_id != 0;
    }

    // Value-semantic comparison (mirrors the wire round-trip assertion; reused by
    // placement migration tests)
    [[nodiscard]] bool operator==(const WorldAssignment&) const noexcept = default;
};

} // namespace apollo::game::base
