#include "squad_instance/settlement_ledger.hpp"

namespace squad_instance {

void SettlementLedger::begin(std::vector<std::uint64_t> roster,
                             std::uint64_t settlement_id) {
    roster_ = std::move(roster);
    settlement_id_ = settlement_id;
    entries_.clear();
    for (const auto player : roster_) entries_.emplace(player, Entry{});
}

void SettlementLedger::set_credential_sink(CredentialSink sink) {
    credential_sink_ = std::move(sink);
}

void SettlementLedger::set_business_sink(BusinessSink sink) {
    business_sink_ = std::move(sink);
}

void SettlementLedger::set_confirmation_sink(ConfirmationSink sink) {
    confirmation_sink_ = std::move(sink);
}

void SettlementLedger::set_intent_sink(IntentSink sink) {
    intent_sink_ = std::move(sink);
}

SettlementLedger::ApplyError SettlementLedger::apply(std::uint64_t player_id,
                                                     std::int64_t score) {
    auto it = entries_.find(player_id);
    if (it == entries_.end()) return ApplyError::UnknownPlayer;
    if (it->second.applied) return ApplyError::AlreadyApplied;
    it->second.attempted = true;
    // A decided score is intent (D13 automatic redrive of pending): recorded as soon
    // as the settlement stage adjudicates - regardless of whether the business face
    // accepts, unconfirmed members are redriven from it (958 resent with the same
    // settlement ID). It is kept for retry until posted, and cleared on posting close-out.
    it->second.score = score;
    if (intent_sink_) intent_sink_(player_id, score);
    // Durable credential commit precedes business crediting (real reward persistence):
    // not committed = pending top-up, never credit without a credential; retries resubmit
    // along the same path, and the committer must be idempotent.
    if (credential_sink_ && !credential_sink_(player_id, score)) {
        return ApplyError::AvatarUnavailable;
    }
    // Business acceptance exit (P1 settlement migration): anchor write authority lies in
    // Base - the only posting path is a business request returned by the accepted 958/959
    // wire; this domain does not resolve a local anchor (todo L84 cross-boundary
    // discipline). Ok = accepted and closed out; anything else = pending top-up (the score
    // is retained and retry resubmits along the same path). Business face not wired = no
    // posting path at all, also pending and unposted (score kept for later crediting).
    if (!business_sink_) {
        return ApplyError::AvatarUnavailable;
    }
    const auto rc = business_sink_(player_id, score, settlement_id_);
    if (rc != ApplyError::Ok) {
        return rc;
    }
    it->second.applied = true;
    it->second.score = 0;
    // Posting confirmation (D13 recovery record): observed synchronously on business close-out - the caller writes the durable confirmation bit.
    if (confirmation_sink_) confirmation_sink_(player_id, score);
    return ApplyError::Ok;
}

std::size_t SettlementLedger::retry() {
    std::size_t credited = 0;
    for (auto& [player_id, entry] : entries_) {
        // Top up only pending entries (attempted but unposted); never-accepted entries are left to battle settlement or explicit posting.
        if (entry.applied || !entry.attempted) continue;
        if (apply(player_id, entry.score) == ApplyError::Ok) ++credited;
    }
    return credited;
}

void SettlementLedger::restore(const std::vector<std::uint64_t>& applied_players) {
    for (const auto player : applied_players) {
        auto it = entries_.find(player);
        if (it != entries_.end()) {
            it->second.applied = true;
            it->second.score = 0;
        }
    }
}

bool SettlementLedger::settled(std::uint64_t player_id) const noexcept {
    const auto it = entries_.find(player_id);
    return it != entries_.end() && it->second.applied;
}

SettlementLedger::Snapshot SettlementLedger::snapshot() const noexcept {
    Snapshot snap;
    snap.roster_size = roster_.size();
    for (const auto& [player_id, entry] : entries_) {
        if (entry.applied) {
            ++snap.applied;
        } else if (entry.attempted) {
            ++snap.pending;
        }
    }
    snap.complete = snap.roster_size > 0 && snap.applied == snap.roster_size;
    return snap;
}

void SettlementLedger::on_reward(std::uint64_t player_id, std::int64_t score) {
    apply(player_id, score);
}

} // namespace squad_instance
