#include "base/squad_validation_service.hpp"

#include "squad_instance/roster_hash.hpp"

#include <chrono>

namespace base {

namespace {

constexpr std::int32_t kCodeAllEligible = 0;
constexpr std::int32_t kCodeMemberMissing = 1;
constexpr std::int32_t kCodeMemberFrozen = 2;
constexpr std::int32_t kCodeBadRoster = 3;

// Roster snapshot parsing (comma-separated player_id): empty string / empty
// segment / non-digit → invalid (nullopt).
bool parse_members(const std::string& text,
                   std::vector<std::uint64_t>& out) {
    out.clear();
    if (text.empty()) {
        return false;
    }
    std::size_t i = 0;
    while (i <= text.size()) {
        const std::size_t comma = text.find(',', i);
        const std::size_t end = (comma == std::string::npos) ? text.size() : comma;
        if (end == i) {
            return false;  // empty segment (",100" / "100," / "100,,200")
        }
        std::uint64_t value = 0;
        for (std::size_t j = i; j < end; ++j) {
            const char c = text[j];
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + static_cast<std::uint64_t>(c - '0');
        }
        out.push_back(value);
        if (comma == std::string::npos) {
            break;
        }
        i = comma + 1;
    }
    return !out.empty();
}

// Rejection-reason member list (comma-separated player_id, the contract
// 973.failed_members contract).
std::string join_ids(const std::vector<std::uint64_t>& ids) {
    std::string out;
    for (const auto id : ids) {
        if (!out.empty()) {
            out.push_back(',');
        }
        out += std::to_string(id);
    }
    return out;
}

}  // namespace

SquadValidationService::SquadValidationService(
    WorldSquadClient& link, const SquadEligibilityView& view,
    SquadValidationServiceConfig config,
    std::function<std::uint64_t()> clock)
    : link_(link), view_(view), config_(config) {
    if (clock) {
        clock_ = std::move(clock);
    } else {
        clock_ = []() -> std::uint64_t {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };
    }
    link_.set_validation_handler(
        [this](const SquadValidationRequest& request) {
            on_validation(request);
        });
    link_.set_grant_handler(
        [this](const SquadCapacityGrant& grant) { on_grant(grant); });
}

SquadValidationCounters SquadValidationService::counters() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return counters_;
}

std::size_t SquadValidationService::pending_capacity() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return pending_.size();
}

void SquadValidationService::bump(std::uint64_t SquadValidationCounters::*field) {
    std::lock_guard<std::mutex> guard(mutex_);
    ++(counters_.*field);
}

void SquadValidationService::on_validation(
    const SquadValidationRequest& request) {
    bump(&SquadValidationCounters::validations_in);

    std::vector<std::uint64_t> members;
    if (!parse_members(request.members, members)) {
        bump(&SquadValidationCounters::bad_rosters);
        if (!link_.send_validation_reply(request.request_id, false, "", "",
                                         kCodeBadRoster)) {
            bump(&SquadValidationCounters::send_failures);
            return;
        }
        bump(&SquadValidationCounters::rejections_out);
        return;
    }

    // Stamp eligibility per member (profile exists + not frozen): when
    // missing profiles and frozen members coexist, report the missing code;
    // failed_members carries every rejected member.
    std::vector<std::uint64_t> missing;
    std::vector<std::uint64_t> frozen;
    for (const auto member : members) {
        if (!view_.member_exists(member)) {
            missing.push_back(member);
        } else if (view_.member_frozen(member)) {
            frozen.push_back(member);
        }
    }

    if (!missing.empty() || !frozen.empty()) {
        const std::int32_t code =
            !missing.empty() ? kCodeMemberMissing : kCodeMemberFrozen;
        if (!link_.send_validation_reply(request.request_id, false, "",
                                         join_ids(missing.empty() ? frozen
                                                                  : missing),
                                         code)) {
            bump(&SquadValidationCounters::send_failures);
            return;
        }
        bump(&SquadValidationCounters::rejections_out);
        return;
    }

    // Everyone eligible: order-independent FNV-1a stamp (same algorithm and
    // same contract as the cell-side enter verification); after replying 973,
    // immediately send the 974 capacity-reservation request (slots = member
    // count).
    const std::string roster_hash =
        squad_instance::roster_hash_of(members);
    if (!link_.send_validation_reply(request.request_id, true, roster_hash,
                                     "", kCodeAllEligible)) {
        bump(&SquadValidationCounters::send_failures);
        return;
    }
    bump(&SquadValidationCounters::accepted_out);

    const auto capacity_request_id = next_request_id_++;
    if (!link_.send_capacity_request(capacity_request_id, request.party_id,
                                     request.instance_id, request.cell_id,
                                     roster_hash,
                                     static_cast<std::int32_t>(members.size()))) {
        bump(&SquadValidationCounters::send_failures);
        return;  // never sent = never registered (975 will not come; the dumb pipe does not retry)
    }
    bump(&SquadValidationCounters::capacity_requests_out);

    PendingCapacity pending;
    pending.party_id = request.party_id;
    pending.instance_id = request.instance_id;
    pending.cell_id = request.cell_id;
    pending.roster_hash = roster_hash;
    pending.members = members;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        pending_.emplace(capacity_request_id, std::move(pending));
    }
}

void SquadValidationService::on_grant(const SquadCapacityGrant& grant) {
    bump(&SquadValidationCounters::grants_in);

    if (!grant.granted) {
        bump(&SquadValidationCounters::grants_rejected);
        std::lock_guard<std::mutex> guard(mutex_);
        pending_.erase(grant.request_id);  // a rejection closes the ledger (no credentials released for the batch)
        return;
    }

    // Reservation window already past at issue time = treat as a rejection
    // (04 §4.3 reservation lifecycle; no credentials released;
    // expires_at=0 = no window set).
    const std::uint64_t now = clock_();
    if (grant.expires_at != 0 && now >= grant.expires_at) {
        bump(&SquadValidationCounters::grants_expired);
        std::lock_guard<std::mutex> guard(mutex_);
        pending_.erase(grant.request_id);
        return;
    }

    PendingCapacity pending;
    {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto it = pending_.find(grant.request_id);
        if (it == pending_.end()) {
            ++counters_.grants_unknown;
            return;
        }
        pending = it->second;
        pending_.erase(it);  // one-shot verdict: replaying the same id never re-issues
    }

    // Issue 976 per member (967: one frame per entry): expires_at carries the
    // reservation window's original value (credential validity = the
    // reservation window; enter must consume within it), issuer=base:<id>.
    const std::string issuer =
        "base:" + std::to_string(config_.base_id);
    for (const auto member : pending.members) {
        const auto credential_id = next_credential_id_++;
        const auto issued_at = clock_();
        if (!link_.send_credential_bundle(
                grant.request_id, grant.reservation_id, credential_id, member,
                pending.party_id, pending.instance_id, pending.cell_id,
                pending.roster_hash, issued_at, grant.expires_at, issuer)) {
            bump(&SquadValidationCounters::send_failures);
            return;  // link down: remaining members not issued (the dumb pipe does not retry; counters make it visible)
        }
        bump(&SquadValidationCounters::credentials_out);
    }
}

}  // namespace base
