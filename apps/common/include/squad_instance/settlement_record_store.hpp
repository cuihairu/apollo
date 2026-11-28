#pragma once

// Settlement recovery record (D13 retains the unique settlement/recovery record until durable confirmation): a unique record keyed
// by the stable gameplay/settlement ID (L132 idempotency key, = Instance ID), carrying lifecycle state and per-player
// confirmation bits — the durable surface of settlement intent, separate from the dedup credential (SettlementCredentialStore,
// which only records proof of "already granted"; this record records "what should be granted / how far it got / terminal state").
//
// Lifecycle (D13 §2.1): pending → done (delete the unique record only after all required durable confirmations)
// / cancelled (failure cancellation grants no success reward; already-granted portions move to a later processing state — the record is kept,
// never silently deleted).
//
// Durable surface of "what should be granted": `intent` holds each member's **adjudicated score** (reward ruled in the settlement
// segment, independent of business-surface acceptance) — after a restart, unconfirmed members' scores are not lost, so the recovery scan can
// redrive (re-send 958 with the same settlement ID; Base's dedup loop is the backstop against double crediting). `confirmed` is the
// confirmed subset of intent (intent ⊇ confirmed). Members with unadjudicated scores have no intent — reward undecided,
// belongs to the manual repair surface and is not auto-driven.
//
// Directory = settlement_records/ under the World data domain; one settlement_<id>.rec per record,
// line format "<key> <value...>" (human-readable, zero-dependency parsing); write = atomic tmp + rename
// replacement (Windows rename-over-existing fails, so delete first). Concurrency contract matches the ledger:
// single-threaded crediting domain; serialization comes in a later item.

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace squad_instance {

enum class SettlementLifecycle : std::uint32_t {
    Pending = 0,
    Done = 1,
    Cancelled = 2,
};

// Manual repair surface (D13 still missing: members with unadjudicated scores): in pending records, admitted members whose
// score is unadjudicated (no intent) are not auto-driven (an undecided reward cannot be guessed) — this surface names them:
// which record, who awaits adjudication, and how many are confirmed. The repair side adjudicates accordingly (adjudicate),
// then hands back to the existing auto redrive (re-send with the same settlement ID; Base's dedup loop backstops double crediting).
struct SettlementRepairEntry {
    std::uint64_t settlement_id = 0;
    std::vector<std::uint64_t> awaiting;  // admitted members without intent (awaiting adjudication)
    std::size_t confirmed_count = 0;      // number of durably confirmed players (progress reference)
};

// Granted portions of a cancelled settlement (D13 reconciliation surface): a failed cancellation grants no success reward, but portions
// durably confirmed before cancellation are facts that happened — the record is kept for later processing. This surface names, for each
// cancelled record, the granted portion (who got how much before cancellation), as observation input for operations reconciliation/compensation
// decisions (compensation policy is ruled elsewhere; this surface only reconciles, never edits the ledger).
struct SettlementCancelledPartial {
    std::uint64_t settlement_id = 0;
    std::uint64_t party_id = 0;
    std::uint32_t world_id = 0;
    std::uint64_t instance_id = 0;
    std::unordered_map<std::uint64_t, std::int64_t> granted;  // granted (confirmation bit)
};

struct SettlementRecord {
    std::uint64_t settlement_id = 0;
    std::uint64_t party_id = 0;
    std::uint32_t world_id = 0;
    std::uint64_t instance_id = 0;
    SettlementLifecycle lifecycle = SettlementLifecycle::Pending;
    std::vector<std::uint64_t> members;  // admission roster (settlement intent)
    // Players with an adjudicated score → score (what should be granted): recorded as soon as the settlement segment rules, regardless of
    // business-surface acceptance — the score source for redriving (auto re-sending) unconfirmed members after a restart. intent ⊇ confirmed.
    std::unordered_map<std::uint64_t, std::int64_t> intent;
    // Durably confirmed players → score, aligned with the settlement roster (idempotent receipt, no double crediting).
    std::unordered_map<std::uint64_t, std::int64_t> confirmed;
};

class SettlementRecordStore {
public:
    explicit SettlementRecordStore(std::string dir);

    // Create/continue the unique record (pending is idempotent: an existing id is left as-is — after a restart load,
    // re-entry does not overwrite confirmation bits). false = not durably committed (directory could not be created / write failed).
    bool open(std::uint64_t settlement_id, std::uint64_t party_id,
              std::uint32_t world_id, std::uint64_t instance_id,
              std::vector<std::uint64_t> members);

    // Durable confirmation per player (idempotent: repeating the same player/value has no side effects).
    // false = not durably committed — the caller therefore leaves the ledger's credited marker in place (the ledger is authoritative).
    bool confirm(std::uint64_t settlement_id, std::uint64_t player_id,
                 std::int64_t score);

    // Record an adjudicated score per player (what should be granted; D13 pending auto redrive): recorded as soon as the settlement
    // segment rules, regardless of business-surface acceptance (idempotent: repeating the same player/value has no side effects). After a restart,
    // the recovery scan uses this to redrive unconfirmed members (intent known, confirmed missing = re-send).
    // false = no such record (open did not persist / already terminal) — the caller ignores it.
    bool set_intent(std::uint64_t settlement_id, std::uint64_t player_id,
                    std::int64_t score);

    // All required durable confirmations complete → done and delete the unique record (D13 §2.1: delete only after all required
    // durable confirmations are complete). Returns true even when no record exists (already gone).
    bool complete(std::uint64_t settlement_id);

    // Failure cancellation: set cancelled (no success reward; granted portions stay with the record for later processing
    // — never silently delete the record). Returns true even when no record exists.
    bool cancel(std::uint64_t settlement_id);

    // Load all (restart recovery scan surface): skip dirty lines and unknown extensions, keep what parses.
    [[nodiscard]] std::vector<SettlementRecord> load_all() const;

    // Manual repair surface observation: pending records that still have members with unadjudicated scores (no intent).
    // cancelled (granted portions go to later processing) and done (already reclaimed) are excluded — no adjudication for them.
    [[nodiscard]] std::vector<SettlementRepairEntry> pending_repair_entries() const;

    // Reconciliation observation: granted portions of each cancelled record (members and scores durably confirmed before cancellation);
    // pending/done are excluded (pending is not terminal, done is already reclaimed).
    [[nodiscard]] std::vector<SettlementCancelledPartial> cancelled_partials() const;

    // Manual adjudication (repair-surface write entry): supply a score for an unconfirmed member of a pending record
    // (what should be granted). Terminal records (done/cancelled), off-roster players, and already-confirmed players (the confirmation bit
    // is an authoritative fact and is never overwritten) are rejected. After success, hand back to auto redrive (maybe_redrive_pending
    // / ingest_restored_settlement_records re-sends 958 using the new intent; Base's dedup loop backstops
    // double crediting). false = no such record / terminal / off-roster / already confirmed (no side effects).
    bool adjudicate(std::uint64_t settlement_id, std::uint64_t player_id,
                    std::int64_t score);

private:
    [[nodiscard]] std::string path_for(std::uint64_t settlement_id) const;
    [[nodiscard]] bool write(const SettlementRecord& record) const;
    [[nodiscard]] static std::optional<SettlementRecord> read(
        const std::string& path);

    std::string dir_;
};

}  // namespace squad_instance
