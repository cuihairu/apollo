#pragma once

// Base-side squad eligibility stamping and credential issuance orchestration
// (D11 issuer=Base batch ③, 04 §4.3): the host adjudication layer above
// WorldSquadClient (batch ① dumb pipe) — inbound 972 eligibility validation
// requests get per-member eligibility stamps (profile exists + not frozen,
// the minimal contract invents no extra gates) and reply 973; all members
// eligible sends 974 capacity reservation request (slots = member count);
// inbound 975 grant with the reservation window unelapsed issues 976
// credential frames per member (issuer=base:<id>, the 967
// one-frame-per-entry convention).
//
// Eligibility rule (04 §4.3 minimal eligibility contract): a member whose
// profile exists in the original Base and is not frozen (the migration
// freeze marker is on the books, i.e. the PlayerStore anchor Transferring)
// is eligible; when missing profiles and frozen members coexist, report the
// missing-profile code (1), with failed_members carrying the member list of
// the hit code category.
//
// Roster authority stays on the cell side (PartyManager); Base only stamps
// the roster snapshot it is handed, keeping no ledger and no retries (dumb
// pipe discipline — 973/974/976 send failures only count; retry semantics
// belong to a later batch).
//
// Thread contract: same seam as WorldSquadClient — callbacks fire
// synchronously inside its pump(); all state of this class belongs to that
// pump-context single thread; the counter ledger is mutex-guarded for
// cross-thread host/test reads. Inside a callback, send_* may be called
// directly (same pump context); link.pump() must never be re-entered.

#include "apollo/game/base/avatar.hpp"
#include "base/world_squad_client.hpp"
#include "player_store/player_store.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace base {

// Eligibility view seam: production adapts PlayerStore (anchor on the books
// = profile exists; Transferring = frozen), tests inject programmatically.
class SquadEligibilityView {
public:
    virtual ~SquadEligibilityView() = default;
    [[nodiscard]] virtual bool member_exists(std::uint64_t player_id) const = 0;
    [[nodiscard]] virtual bool member_frozen(std::uint64_t player_id) const = 0;
};

// Production eligibility view over the original profile store (batch ④
// acceptance reroute): anchor on the books (findAvatar hit) = profile
// exists; the migration freeze marker Transferring = frozen. Same minimal
// contract as 04 §4.3 — no extra gates invented.
class PlayerStoreEligibilityView final : public SquadEligibilityView {
public:
    explicit PlayerStoreEligibilityView(const player_store::PlayerStore& store)
        : store_(store) {}

    [[nodiscard]] bool member_exists(std::uint64_t player_id) const override {
        return store_.findAvatar(player_id) != nullptr;
    }

    [[nodiscard]] bool member_frozen(std::uint64_t player_id) const override {
        const auto avatar = store_.findAvatar(player_id);
        return avatar != nullptr &&
               avatar->state() == apollo::game::base::AvatarState::Transferring;
    }

private:
    const player_store::PlayerStore& store_;
};

// Orchestration face snapshot (written in pump context, read cross-thread by
// the host/tests — mutex-guarded). Counters are cumulative.
struct SquadValidationCounters {
    std::uint64_t validations_in = 0;      // received 972
    std::uint64_t accepted_out = 0;        // sent 973 accepted=1
    std::uint64_t rejections_out = 0;      // sent 973 accepted=0
    std::uint64_t capacity_requests_out = 0;  // sent 974
    std::uint64_t grants_in = 0;           // received 975
    std::uint64_t credentials_out = 0;     // sent 976 per-member frames
    std::uint64_t grants_rejected = 0;     // 975 granted=0 (capacity/instance/draining)
    std::uint64_t grants_expired = 0;      // 975 granted but window already past at issue time
    std::uint64_t grants_unknown = 0;      // 975 with no application on the books (replay/unknown id)
    std::uint64_t send_failures = 0;       // cumulative refusals while the link is not up
    std::uint64_t bad_rosters = 0;         // 972 roster empty/malformed (code 3)
};

// 973 code (contract semantics): 0=all eligible; 1=some member profile
// missing; 2=some member frozen; 3=roster empty/malformed; 4=Base declines
// (this service never judges ownership — that is the World routing face's
// job).
struct SquadValidationServiceConfig {
    std::uint64_t base_id = 0;  // issuer mints "base:<id>"
};

class SquadValidationService {
public:
    // Assembly takes over the link's two inbound callbacks (972/975); the
    // view's lifetime is the host's responsibility (held by reference, must
    // outlive this service). clock defaults to steady wall-clock ms
    // (tests inject).
    SquadValidationService(WorldSquadClient& link,
                           const SquadEligibilityView& view,
                           SquadValidationServiceConfig config,
                           std::function<std::uint64_t()> clock = {});

    [[nodiscard]] SquadValidationCounters counters() const;

    // Capacity reservation applications on the books (974 sent, awaiting the
    // 975 verdict; observation face).
    [[nodiscard]] std::size_t pending_capacity() const;

private:
    void on_validation(const SquadValidationRequest& request);
    void on_grant(const SquadCapacityGrant& grant);

    struct PendingCapacity {
        std::uint64_t party_id = 0;
        std::uint64_t instance_id = 0;
        std::uint64_t cell_id = 0;
        std::string roster_hash;
        std::vector<std::uint64_t> members;
    };

    void bump(std::uint64_t SquadValidationCounters::*field);

    WorldSquadClient& link_;
    const SquadEligibilityView& view_;
    SquadValidationServiceConfig config_;
    std::function<std::uint64_t()> clock_;

    mutable std::mutex mutex_;
    SquadValidationCounters counters_;
    std::unordered_map<std::uint64_t, PendingCapacity> pending_;
    std::uint64_t next_request_id_ = 1;      // 974 correlation key (0 reserved)
    std::uint64_t next_credential_id_ = 1;   // 976 credential id (issuer-assigned)
};

}  // namespace base
