#pragma once

// Space execution-position projection ledger (L115 position-projection first
// slice, contract 968): the loginServer directory holds World's committed
// execution-position facts (projections are only published once the journal A
// row is persisted) for directory-side address lookup (wired in by the L118
// gateway routing batch).
//
// Adjudication contract (D05 §1.2, docs/review/2026-10-30-actions/03): keyed on
// the (world_id, space_id) composite, idempotently accepted against the
// assignment_version watermark --
//   claim (cell_id != 0 and ready):
//     version > watermark  -> apply (first projection / re-claim: entry replaced,
//                             watermark advanced)
//     version == watermark -> idempotent ignore (a repeated projection does not
//                             double-account)
//     version < watermark  -> out-of-order reject (a stale projection must not
//                             overwrite a newer claim)
//   tombstone (cell_id == 0 and !ready = release):
//     version == watermark -> erase the entry (a release has no execution
//                             position to point at; nothing to erase = no-op)
//     other versions       -> out-of-order reject (below the watermark: a
//                             release must not erase a newer claim; above it:
//                             the release was never claimed -- replay divergence,
//                             refuse to guess)
// The directory does not allocate Cells itself (ruled inline at L123/L115):
// this ledger only records World's committed facts; the source of truth for
// allocation is the World management plane (962/journal). After a directory
// restart the full view is rebuilt by replaying World's kUp transitions (968
// publishing embeds the replay; idempotent at the same version).
//
// Thread discipline: same as ServiceRegistry -- apply_projection and the
// observation face are only called on the M1 service-registration face pump
// thread (adjudication is synchronous, single-writer context); the class takes
// no locks.

#include <cstdint>
#include <string>
#include <unordered_map>

namespace login {

// 968 acceptance verdict (surfaced verbatim on the observation/test face; no
// re-adjudication)
enum class ProjectionVerdict {
    kApplied = 0,        // watermark advanced: entry enters the ledger (first
                         // projection / re-claim replacement)
    kIdempotentIgnored,  // version == watermark: duplicate projection ignored
    kStaleRejected,      // out of order (stale-version claim / tombstone at a
                         // non-current version): rejected
    kTombstoned,         // tombstone hit at the current watermark: entry erased
    kInvalidRejected,    // identity absent (world_id/space_id == 0) or
                         // ready/cell_id not paired
};

// One execution-position projection (968's seven fields + acceptance-side
// backfill)
struct SpacePositionProjection {
    std::int32_t world_id = 0;             // source World id of the projection
                                           // (part of the composite key)
    std::uint64_t space_id = 0;            // projected Space
    std::uint64_t cell_id = 0;             // committed owning cell (0 = tombstone)
    std::uint64_t assignment_version = 0;  // assignment version watermark
                                           // (same source as 962)
    std::uint64_t topology_version = 0;    // layout generation (wired to the L120
                                           // topology producer, carried by 968;
                                           // 0 = undeclared -- this ledger does
                                           // not adjudicate on it; the payload
                                           // domain rides with the projection
                                           // record and passes through address
                                           // lookup)
    std::uint64_t management_epoch = 0;    // World management epoch (same source
                                           // as 962)
    bool ready = false;                    // 1 = assignment serviceable; 0 =
                                           // tombstone
    // M1 listening endpoint of the owning cell (L122 gateway direct-endpoint
    // discovery face, same source as 960 host/port): carried on a claim (empty
    // host / port 0 = the cell declares no listener; address lookup passes it
    // through without inventing a value); tombstones do not carry it. Payload
    // domain -- this ledger does not adjudicate it, it rides on the claim
    // entry.
    std::string cell_host;                 // M1 listening address (empty =
                                           // undeclared)
    std::uint32_t cell_port = 0;           // M1 listening port (0 = not
                                           // listening)
    std::uint64_t received_at_ms = 0;      // steady-clock milliseconds (last
                                           // heard semantics)
};

class PositionProjectionRegistry {
public:
    // acceptance point (M1 pump-thread context): 968 has no reply, the
    // adjudication is the landing.
    ProjectionVerdict apply_projection(const SpacePositionProjection& p,
                                       std::uint64_t now_ms) {
        const bool tombstone = p.cell_id == 0;
        if (p.world_id == 0 || p.space_id == 0 || tombstone == p.ready ||
            (!tombstone && p.assignment_version == 0)) {
            // ready and cell_id move together: claim = cell != 0 and ready;
            // tombstone = cell == 0 and !ready. Claim version 0 means the
            // "unassigned" semantics (962's first assignment version is 1) --
            // refused explicitly and never recorded. Any other combination
            // violates the decoupling contract (962 publishing discipline never
            // produces it) and is refused the same way.
            ++invalid_total_;
            return ProjectionVerdict::kInvalidRejected;
        }
        const auto key = key_of(p.world_id, p.space_id);
        const auto it = watermarks_.find(key);
        const std::uint64_t watermark =
            it == watermarks_.end() ? 0 : it->second;
        if (tombstone) {
            if (watermark != 0 && p.assignment_version == watermark) {
                entries_.erase(key);  // nothing to erase = idempotent no-op
                ++tombstoned_total_;
                return ProjectionVerdict::kTombstoned;
            }
            ++stale_total_;
            return ProjectionVerdict::kStaleRejected;
        }
        if (p.assignment_version > watermark) {
            SpacePositionProjection& entry = entries_[key];
            entry = p;
            entry.received_at_ms = now_ms;
            watermarks_[key] = p.assignment_version;
            ++applied_total_;
            return ProjectionVerdict::kApplied;
        }
        if (p.assignment_version == watermark) {
            ++idempotent_total_;
            return ProjectionVerdict::kIdempotentIgnored;
        }
        ++stale_total_;
        return ProjectionVerdict::kStaleRejected;
    }

    // address-lookup face (consumed by the L118 gateway routing batch; this
    // slice is the directory observation/test face)
    const SpacePositionProjection* find_projection(std::int32_t world_id,
                                                   std::uint64_t space_id) const {
        const auto it = entries_.find(key_of(world_id, space_id));
        return it == entries_.end() ? nullptr : &it->second;
    }

    // entry count (observation face; counted by the (world, space) composite
    // key)
    std::size_t projection_count() const { return entries_.size(); }

    // verdict counters (observation face: the fact source for e2e/ops
    // assertions; logs do not count)
    std::uint64_t applied_total() const { return applied_total_; }
    std::uint64_t idempotent_total() const { return idempotent_total_; }
    std::uint64_t stale_total() const { return stale_total_; }
    std::uint64_t tombstoned_total() const { return tombstoned_total_; }
    std::uint64_t invalid_total() const { return invalid_total_; }

private:
    static std::uint64_t key_of(std::int32_t world_id, std::uint64_t space_id) {
        // composite world/space key: the two domains have independent numeric
        // spaces (same-numbered World and Space do not collide)
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(world_id))
                << 56) |
               (space_id & ((static_cast<std::uint64_t>(1) << 56) - 1));
    }

    std::unordered_map<std::uint64_t, SpacePositionProjection> entries_;
    std::unordered_map<std::uint64_t, std::uint64_t> watermarks_;
    std::uint64_t applied_total_ = 0;
    std::uint64_t idempotent_total_ = 0;
    std::uint64_t stale_total_ = 0;
    std::uint64_t tombstoned_total_ = 0;
    std::uint64_t invalid_total_ = 0;
};

} // namespace login
