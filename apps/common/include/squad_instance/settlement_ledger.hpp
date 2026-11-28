#pragma once

// Settlement idempotency ledger (P2-4 "settlements post idempotently through the existing reward/persistence
// interfaces"): the copy-side landing point for the battle settlement phase (one-way IRewardSink port) --
// per-player scores are handed to the owning Base anchor's long-lived state through a business request
// (BusinessSink, contracts 958/959). This domain holds no anchor pointer (todo L84: cross-domain use of a
// local Anchor pointer to modify profiles is forbidden) -- long-lived write authority stays with Base;
// settlement only accepts entries, it never decides ownership.
//
// Idempotency contract: one account per (instance, player) -- after applied, repeated apply / retry / recovery
// replay is always rejected, no double posting; while the business side cannot accept (offline / migrating /
// transport unreachable) the entry stays pending and unposted, retries only refill unposted entries; restore
// lets the host backfill posted markers from persisted traces after a restart (guarding against replay double
// posting).
//
// Credential contract (real reward persistence): with a CredentialSink configured, every posting first
// durably commits its credential and only then submits the business request -- no posting without a committed
// credential (a retry re-submits along the same path; credential commits must be idempotent). Replays in the
// window where the credential was committed but acceptance was never confirmed are always rejected: at most
// once, never twice (same contract as "unconfirmed sent requests are not automatically replayed across
// generations").

#include "apollo/game/battle/battle_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace squad_instance {

class SettlementLedger : public apollo::game::battle::IRewardSink {
public:
    enum class ApplyError : std::uint32_t {
        Ok = 0,
        UnknownPlayer,     // not a member of the settlement roster
        AlreadyApplied,    // already posted (idempotent rejection)
        AvatarUnavailable, // business side temporarily cannot accept (pending, awaiting retry)
    };

    struct Snapshot {
        std::size_t roster_size = 0;
        std::size_t applied = 0;
        std::size_t pending = 0;  // attempted but not posted (pending refill)
        bool complete = false;
    };

    // Open the ledger: settlement roster = accepted snapshot members (total order guaranteed by the caller =
    // roster order).
    // settlement_id = stable gameplay/settlement ID (L132 settlement idempotency key: unchanged across retries
    // and receipt-loss replays for the same instance and player, passed to the business acceptance side on
    // every apply/retry); 0 = disabled (legacy contract does not gate on replay, kept for test stubs).
    void begin(std::vector<std::uint64_t> roster, std::uint64_t settlement_id = 0);

    // Credential outlet (real reward persistence): before posting, durably commit the (player, score)
    // credential here; false = not durably committed (pending refill) -- never post without a credential.
    // Retries re-submit along the same path; the committer must be idempotent. Must be set after begin and
    // before the settlement flow; unset (test-stub compatibility) = no credential side, posting proceeds as
    // before.
    using CredentialSink = std::function<bool(std::uint64_t player_id,
                                              std::int64_t score)>;
    void set_credential_sink(CredentialSink sink);

    // Business acceptance outlet (P1 settlement migration; returns the business request surface): long-lived
    // write authority stays with Base; the only posting path is the score entering Base anchor long-lived state
    // over the 958/959 acceptance wire (no local anchor resolution here -- todo L84 cross-domain discipline).
    // Unconfigured = no business side, everything stays pending. Ok = accepted (applied closed out); any other
    // value = pending refill (score retained, retry re-submits along the same path). settlement_id = this
    // ledger's stable gameplay/settlement ID (idempotency key, unchanged across retries) and must be set after
    // begin and before the settlement flow.
    using BusinessSink = std::function<ApplyError(std::uint64_t player_id,
                                                  std::int64_t score,
                                                  std::uint64_t settlement_id)>;
    void set_business_sink(BusinessSink sink);

    // Posting confirmation outlet (D13 recovery record: per-player persisted-confirmation observer): invoked
    // synchronously after each apply closes out (business side accepted) -- the caller writes that player's
    // confirmation bit into a persistent recovery record (the sole record is deleted only when all
    // confirmations are complete, per D13 §2.1). Must be set after begin and before the settlement flow;
    // unset (test-stub compatibility) = no confirmation side.
    using ConfirmationSink = std::function<void(std::uint64_t player_id,
                                               std::int64_t score)>;
    void set_confirmation_sink(ConfirmationSink sink);

    // Intent outlet (D13 automatic pending re-drive: decided-score observer): invoked synchronously at the
    // start of every apply (score just decided, regardless of business acceptance) -- the caller writes that
    // player's decided score into the persistent recovery record (after a restart, unconfirmed members are
    // re-driven from it). Must be set after begin and before the settlement flow; unset (test-stub
    // compatibility) = no intent side.
    using IntentSink = std::function<void(std::uint64_t player_id,
                                          std::int64_t score)>;
    void set_intent_sink(IntentSink sink);

    // Single posting: roster check -> credential commit -> business acceptance (958/959) -> mark posted.
    // Repeated calls after applied return AlreadyApplied (the core of idempotency).
    ApplyError apply(std::uint64_t player_id, std::int64_t score);

    // Refill: retry pending entries (posting attempted but not accepted by the business side); returns the
    // number of players refilled this time; already-posted and never-attempted entries are left untouched.
    std::size_t retry();

    // Recovery surface: the host backfills posted markers from persisted traces; all subsequent replays are
    // rejected idempotently.
    void restore(const std::vector<std::uint64_t>& applied_players);

    [[nodiscard]] bool settled(std::uint64_t player_id) const noexcept;
    [[nodiscard]] Snapshot snapshot() const noexcept;

    // IRewardSink: per-player callback from the battle settlement phase (rewards are one-way, no write-back
    // to battle).
    void on_reward(std::uint64_t player_id, std::int64_t score) override;

private:
    struct Entry {
        std::int64_t score = 0;  // pending score (posted once the business side can accept)
        bool attempted = false;  // acceptance attempted (including failed pending posts)
        bool applied = false;
    };
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::vector<std::uint64_t> roster_;
    std::uint64_t settlement_id_ = 0;  // stable gameplay/settlement ID (set by begin, unchanged on retry)
    CredentialSink credential_sink_;
    BusinessSink business_sink_;
    ConfirmationSink confirmation_sink_;
    IntentSink intent_sink_;
};

} // namespace squad_instance
