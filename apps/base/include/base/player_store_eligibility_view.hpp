#pragma once

// Production eligibility view over the original profile store (batch ④
// acceptance reroute): anchor on the books (findAvatar hit) = profile
// exists; the migration freeze marker Transferring = frozen. Same minimal
// contract as 04 §4.3 — no extra gates invented.
//
// Kept in its own header (not squad_validation_service.hpp) on purpose: the
// service translation unit must not see the concrete class, or the Release
// optimizer's speculative devirtualization inlines member_exists into
// on_validation and odr-uses PlayerStore symbols — which the zero-link unit
// test target (BaseSquadValidationServiceTests, abstract-interface only)
// cannot resolve. Assembly faces (base main, wire e2e) include this header.

#include "apollo/game/base/avatar.hpp"
#include "base/squad_validation_service.hpp"
#include "player_store/player_store.hpp"

#include <cstdint>

namespace base {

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

} // namespace base
