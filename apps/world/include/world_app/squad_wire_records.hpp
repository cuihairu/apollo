#pragma once

// Squad validation relay record types (04 §4.3 acceptance-reroute batch): the
// contract-973/976 mirrors shared by the cell kernel (CellApp intake) and the
// registration client (CellRegisterClient wire face). Kept in a network-free
// header so the kernel header does not drag the link stack in (cell_app.hpp
// compiles bare for tests).

#include <cstdint>
#include <functional>
#include <string>

namespace world_app {

// 973 eligibility verdict relayed back by World (Base adjudicates upstream).
// Code semantics: 0 = all members eligible; 1 = profile missing; 2 = frozen;
// 3 = roster malformed; 4 = Base declines.
struct SquadValidationReplyRecord {
    std::uint64_t request_id = 0;
    bool accepted = false;
    std::string roster_hash;
    std::string failed_members;
    std::int32_t code = 0;
};

// 976 per-member credential push-down (one frame per member; fields mirror
// contract 976 verbatim, including the issuing side's credential id/timestamps).
struct SquadCredentialRecord {
    std::uint64_t request_id = 0;
    std::uint64_t reservation_id = 0;
    std::uint64_t credential_id = 0;
    std::uint64_t player_id = 0;
    std::uint64_t squad_id = 0;
    std::uint64_t instance_id = 0;
    std::uint64_t cell_id = 0;
    std::string roster_hash;
    std::uint64_t issued_at = 0;
    std::uint64_t expires_at = 0;
    std::string issuer;
};

using SquadValidationListener = std::function<void(const SquadValidationReplyRecord&)>;
using SquadCredentialListener = std::function<void(const SquadCredentialRecord&)>;

} // namespace world_app
