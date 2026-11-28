#pragma once

// Recovery (P1-5; lifecycle §3 matrix + charter §20 three-tier list):
//   - recovery_manifest(): the "must-persist / recomputable / lossy" three-tier
//     list, carrying the lifecycle §3 matrix in code with a recovery action
//     annotated per item;
//   - RecoveryCoordinator: process startup sequence restore→admission→ready (any
//     missing step lands Failed and refuses service);
//   - restore_avatars: rebuilds Avatars on demand for persisted players (restored
//     state Offline — profile present, session absent; the login path
//     activatePlayer then moves to Online).
//
// The journal consumer is injected via RestoreStep (this module does not depend on
// the data stack; base-app supplies PersistJournal::replay as restore_step).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace apollo::game::base {

class AvatarManager;

enum class RecoveryTier : std::uint8_t {
    MustPersist = 0,  // must be persisted
    Recomputable,     // can be recomputed
    Lossy,            // may be lost
};

const char* to_string(RecoveryTier tier);

struct RecoveryItem {
    const char* object;  // recovery object
    RecoveryTier tier;
    const char* action;  // carrying mechanism / recovery action
};

// Three-tier list (code form of the lifecycle §3 recovery matrix)
const std::vector<RecoveryItem>& recovery_manifest();

enum class RecoveryPhase : std::uint8_t {
    Init = 0,
    Restoring,
    Admitting,
    Ready,
    Failed,
};

const char* to_string(RecoveryPhase phase);

class RecoveryCoordinator {
public:
    // One replay/restore step, returning the number of restored entries (e.g. the
    // number applied by a journal replay)
    using RestoreStep = std::function<std::size_t()>;
    // Admission check: only admits when the data/scene surface can serve
    using AdmissionCheck = std::function<bool()>;

    RecoveryCoordinator(std::string component, RestoreStep restore_step,
                        AdmissionCheck admission);

    // Full sequence: restore→admission→ready; any step failing lands Failed and
    // returns false
    bool run();

    bool restore();
    bool admit();

    RecoveryPhase phase() const noexcept { return phase_; }
    bool ready() const noexcept { return phase_ == RecoveryPhase::Ready; }
    std::size_t replayed() const noexcept { return replayed_; }
    const std::string& component() const noexcept { return component_; }

private:
    std::string component_;
    RestoreStep restore_step_;
    AdmissionCheck admission_;
    RecoveryPhase phase_ = RecoveryPhase::Init;
    std::size_t replayed_ = 0;
};

// Avatar restore: rebuilds Avatars for persisted players and puts them Offline
// (no session yet). Returns the number of Avatars restored.
std::size_t restore_avatars(AvatarManager& manager,
                            const std::vector<std::uint64_t>& player_ids);

} // namespace apollo::game::base
