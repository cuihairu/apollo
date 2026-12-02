#pragma once

// Instance admission credentials (D11 "squad eligibility and time-limited admission credentials"): when an
// instance is accepted, issue a time-limited, single-use admission credential per member of the accepted
// snapshot; cell admission checks four negative cases -- expired / wrong instance / reuse / eligibility
// changed.
//
// Distinguish from SettlementCredentialStore: settlement credentials are the "dedup posting" side (durable,
// per squad); this credential is the "admission" side (in-process single-use, per member, reclaimed at
// instance terminal state).
//
// Field contract (docs/review/2026-10-30-actions/04-login-and-routing.md §4.1):
// credential_id / player_id / squad_id / target_instance / target_cell /
// roster_hash / issued_at / expires_at / issuer.
//
// Issuer: in this slice the accepting side self-issues (cell host SquadInstanceService); Base issues after
// World reserves capacity (design contract issuer = Base), to be switched over in a later chain batch.
//
// Threading contract: same as the host service (acceptance and admission on the same host gameplay thread),
// no locks of its own.

#include "squad_instance/roster_hash.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace squad_instance {

// Admission rejection codes (four negative cases plus no credential). 0 = accepted.
enum class AdmissionReject : std::uint32_t {
    Ok = 0,
    NoCredential,     // no credential held / credential ID does not exist
    Expired,          // expired (expires_at has passed)
    NotTarget,        // wrong instance (target instance mismatch)
    AlreadyConsumed,  // reuse (already consumed by single use)
    RosterChanged,    // eligibility changed (roster_hash does not match the current roster)
};

struct AdmissionCredential {
    std::uint64_t credential_id = 0;     // unique credential ID (single use)
    std::uint64_t player_id = 0;         // bound player
    std::uint64_t squad_id = 0;          // owning squad
    std::uint64_t target_instance = 0;   // target instance (purpose binding)
    std::uint64_t target_cell = 0;       // target execution endpoint (World id under embedded)
    std::string roster_hash;             // digest of the member/eligibility snapshot
    std::uint64_t issued_at = 0;         // issuance time (ms)
    std::uint64_t expires_at = 0;        // expiry (0 = no limit)
    std::string issuer;                  // issuer identity
    bool consumed = false;               // consumed (single use)
};

// The roster digest roster_hash_of(...) has moved to roster_hash.hpp (inline, same algorithm and contract
// for issuer and admission sides; still exposed here through the include).

// In-process credential table (issue on acceptance + consume on admission). Owned and driven by the host
// (SquadInstanceService); issuance closes out with launch acceptance, consumption happens on enter admission,
// reclamation happens at instance terminal state.
class AdmissionCredentialFace {
public:
    AdmissionCredentialFace();

    // Issuer identity and validity period (ms). ttl_ms = 0 means unlimited (expires_at = 0).
    void set_issuer(std::string issuer, std::uint64_t ttl_ms);
    void set_clock(std::function<std::uint64_t()> fn);

    // On instance acceptance, issue one credential per member of the accepted snapshot; returns the list of
    // credential IDs (in the same order as `members`).
    std::vector<std::uint64_t> issue_for(std::uint64_t squad_id,
                                         std::uint64_t instance_id,
                                         std::uint64_t cell_id,
                                         const std::vector<std::uint64_t>& members);

    // Admission check (without consuming): five gates -- identity / expiry / target / single use / roster.
    // presented = 0 means "automatically pick this player's credential for this instance"; a nonzero value
    // means explicitly presented (used to test the wrong-instance / already-consumed negative cases directly).
    // current_roster = roster at admission time (eligibility-change criterion). Returns the rejection code and
    // the matched credential ID (0 if none matched); consumption must be completed by consume only after the
    // instance entry succeeds -- a check that passes but an entry that fails does not burn the credential.
    std::pair<AdmissionReject, std::uint64_t> verify(
        std::uint64_t squad_id, std::uint64_t instance_id, std::uint64_t player_id,
        const std::vector<std::uint64_t>& current_roster,
        std::uint64_t presented = 0) const;

    // Single-use consumption (the reuse criterion): call after verify passes and the instance entry succeeds.
    void consume(std::uint64_t credential_id);

    // Wire-issued credential ingest (issuer=Base chain): the credential is stored verbatim
    // (credential ID / timestamps / issuer are all assigned by the issuing side), and the
    // player index is maintained the same as self-issue. false = credential id 0 (reserved
    // sentinel) or already on the books (replay drop surface). Same-thread discipline as
    // the host service.
    bool ingest(const AdmissionCredential& credential);

    // Rearm (member-exit return window): clear that member's consumed marker for that instance -- re-entering
    // after exit still follows the existing enter admission semantics; replays within the credential's
    // validity window (exit then re-enter without actually leaving) are still rejected.
    void rearm(std::uint64_t player_id, std::uint64_t instance_id);

    [[nodiscard]] std::size_t size() const noexcept { return credentials_.size(); }
    [[nodiscard]] const AdmissionCredential* find(
        std::uint64_t credential_id) const noexcept;
    // Instance terminal reclamation (release/dismiss): clear all credentials for that instance, returning the
    // number reclaimed.
    std::size_t drop_instance(std::uint64_t instance_id);
    void clear() noexcept;

private:
    // Automatic credential pick for a player: the first credential ID under (player, target instance),
    // including consumed ones -- so a replay yields AlreadyConsumed rather than NoCredential; 0 if none.
    [[nodiscard]] std::uint64_t auto_pick(std::uint64_t player_id,
                                          std::uint64_t instance_id) const;

    std::unordered_map<std::uint64_t, AdmissionCredential> credentials_;  // id -> credential
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>>
        player_credential_ids_;  // player_id -> credential IDs (including consumed, for negative-case tracing)
    std::function<std::uint64_t()> clock_;
    std::string issuer_;
    std::uint64_t ttl_ms_ = 0;
    std::uint64_t next_credential_id_ = 1;
};

}  // namespace squad_instance
