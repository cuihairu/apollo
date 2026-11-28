#pragma once

// Service-directory registry (L123 directory first slice): Base/World register with loginServer their
// logical identity, process incarnation, management address, compatibility facts, and readiness state.
//
// Verdict contract matches the World-side 960 register face (world-cell-management §4.4): first registration accepted;
// same ID and same incarnation = idempotent refresh (self-reported face updated as a whole); new incarnation replaces (restart bumps incarnation); old incarnation
// rejected and cannot overwrite. Identity = logical ID + process incarnation (PID/IP are not identity).
//
// Thread discipline: register_service / sweep_expired / observation faces are only called on the M1 service-register face pump
// thread (verdicts are synchronous at the intake point -- same single-writer context as the WorldApp registry); the class takes no locks.
//
// The directory does not allocate Cells/Worlds itself (ruled inline in L123): this table only registers self-reported facts; placement
// allocation remains on the World management face (962); committed execution-position projections are landed by the 968 intake face into
// PositionProjectionRegistry (L115 position-projection first slice, assembled on the same face).
// Auth credential face is booked separately per the 960 convention (raw-frame intake).

#include <cstdint>
#include <string>
#include <unordered_map>

namespace login {

// Intake verdict codes (965 code; vocabulary of the same shape as 961 kCellRegister*)
inline constexpr std::int32_t kServiceRegisterAccepted = 1;
inline constexpr std::int32_t kServiceRegisterAcceptedIdempotent =
    2;  // Same ID and same incarnation refresh
inline constexpr std::int32_t kServiceRegisterRejectedStaleIncarnation =
    3;  // Old incarnation cannot overwrite
inline constexpr std::int32_t kServiceRegisterRejectedInvalid =
    4;  // Invalid identity/incarnation or unknown kind

// Service kinds (964 service_kind; unknown values rejected)
inline constexpr std::int32_t kServiceKindBase = 0;
inline constexpr std::int32_t kServiceKindWorld = 1;

// One service registration (self-reported face + intake-side fill-back)
struct ServiceRegistration {
    std::int32_t service_kind = 0;
    std::uint64_t logical_id = 0;    // Base = zone server number / World = world number
    std::uint64_t incarnation = 0;   // Process incarnation (increments on restart)
    std::string host;                // Management/service listen address
    std::int32_t port = 0;           // 0 = not listening, registration only
    std::int64_t compat = 0;         // Compatibility fact projection (0 = undeclared; recorded, not arbitrated)
    bool ready = false;              // A live process does not mean it can take work
    std::string peer;                // Link self-reported name (replies route by name)
    std::uint64_t registered_at_ms = 0;  // steady milliseconds (last-heard semantics)
};

struct ServiceRegisterVerdict {
    bool accepted = false;
    std::int32_t code = 0;
    std::string detail;
};

class ServiceRegistry {
public:
    // Intake point (M1 pump thread context): the reserved semantics of request_id=0 are filtered out by the transport face first,
    // so it never enters this table. verdict.accepted = registration/refresh succeeded (all intakes send a reply).
    ServiceRegisterVerdict register_service(const ServiceRegistration& reg,
                                            std::uint64_t now_ms) {
        ServiceRegisterVerdict v;
        if (reg.logical_id == 0 || reg.incarnation == 0 ||
            (reg.service_kind != kServiceKindBase &&
             reg.service_kind != kServiceKindWorld)) {
            // Explicitly reject invalid identity/incarnation -- logical ID and process incarnation are prerequisites for registration (0 means missing);
            // an unknown kind has no consumer face, so it is likewise rejected without registration
            v.code = kServiceRegisterRejectedInvalid;
            v.detail = "invalid logical_id, incarnation or service_kind";
            return v;
        }
        auto& entry = entries_[key(reg.service_kind, reg.logical_id)];
        if (entry.logical_id == 0) {
            entry = reg;
            entry.registered_at_ms = now_ms;
            v.accepted = true;
            v.code = kServiceRegisterAccepted;
            v.detail = "registered";
            return v;
        }
        if (reg.incarnation < entry.incarnation) {
            // An old incarnation cannot overwrite a newer registration (restart gets a new incarnation -- callbacks from old links are rejected)
            v.code = kServiceRegisterRejectedStaleIncarnation;
            v.detail = "stale incarnation: registered=" +
                       std::to_string(entry.incarnation);
            return v;
        }
        const bool idempotent = reg.incarnation == entry.incarnation;
        // Same-incarnation idempotent refresh / new-incarnation replacement: the self-reported face is refreshed as a whole (peer also changes --
        // reconnect = same-name or new-name link, replies route by name)
        const auto registered_at = now_ms;
        entry = reg;
        entry.registered_at_ms = registered_at;
        v.accepted = true;
        v.code = idempotent ? kServiceRegisterAcceptedIdempotent
                            : kServiceRegisterAccepted;
        v.detail = idempotent ? "re-registered (same incarnation, refreshed)"
                              : "replaced (new incarnation)";
        return v;
    }

    // Entry count (for tests/ops observation; counted by the (kind, id) composite key)
    std::size_t registered_service_count() const { return entries_.size(); }

    const ServiceRegistration* find_service(std::int32_t service_kind,
                                            std::uint64_t logical_id) const {
        const auto it = entries_.find(key(service_kind, logical_id));
        return it == entries_.end() ? nullptr : &it->second;
    }

    // Heartbeat expiry window (L123 heartbeat-expiry slice): registrations whose last-heard is older than timeout_ms are
    // removed from the directory -- the directory only registers addressable live services; once expired they are not addressable; re-registering with the same
    // incarnation/new incarnation re-enters via the first-registration path (intake verdict stays idempotent). timeout_ms=0
    // disables sweeping (registration-only usage). Call periodically in the same single-writer pump context (intake-face pump tick).
    // Returns the number swept this round; expired_total accumulates (observation face, not used in verdicts).
    std::size_t sweep_expired(std::uint64_t now_ms, std::uint64_t timeout_ms) {
        if (timeout_ms == 0) {
            return 0;
        }
        std::size_t swept = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            // Clock-face guard: a registration timestamp later than the sweep tick (same-tick intake/clock granularity) counts as age 0,
            // so unsigned subtraction cannot wrap into a huge age and trigger a false sweep.
            const auto age = now_ms > it->second.registered_at_ms
                                 ? now_ms - it->second.registered_at_ms
                                 : 0;
            if (age > timeout_ms) {
                it = entries_.erase(it);
                ++swept;
            } else {
                ++it;
            }
        }
        expired_total_ += swept;
        return swept;
    }

    std::uint64_t expired_total() const { return expired_total_; }

private:
    static std::uint64_t key(std::int32_t service_kind, std::uint64_t logical_id) {
        // Kind and logical ID composite key: the two domains have independent numeric spaces (Base 7 and World 7 coexist)
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(service_kind))
                << 56) |
               (logical_id & ((static_cast<std::uint64_t>(1) << 56) - 1));
    }

    std::unordered_map<std::uint64_t, ServiceRegistration> entries_;
    std::uint64_t expired_total_ = 0;
};

} // namespace login
