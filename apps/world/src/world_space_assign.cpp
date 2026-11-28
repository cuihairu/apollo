#include "world_app/world_app.hpp"
#include "world_app/m1_projection_client.hpp"
#include "world_app_detail.hpp"

namespace world_app {

namespace {

// Library-side log outlet (single definition lives in detail; this unit
// forwards - defined in world_app.cpp)
apollo::core::log::Logger& worldLog() {
    return detail::world_log();
}

// Capability-bit coverage check (capacity-declaration adjudication): a cell's
// declared capabilities must cover every bit of the needs a Space requires
// before it is eligible to claim. needs=0 = no requirement - any cell
// qualifies, including undeclared ones (capabilities=0), preserving existing
// semantics.
bool capability_fit(std::int32_t capabilities, std::int32_t needs) {
    return (capabilities & needs) == needs;
}
} // namespace

//==============================================================================
// Space assignment authority and reconciliation (962 full-pool view / claim
// adjudication / 967 self-report reconciliation)
//==============================================================================

void WorldApp::pushSpaceAssignments(const std::string& peer,
                                    const CellRegistration& reg) {
    // Assignment surface (L101 first slice + L108 reclaim slice + L104 ready/
    // drain/load adjudication slice): acceptance immediately pushes the
    // full-pool authoritative ownership view. First claim of a not-yet-known
    // Space (version 1); reclaim when owner=0 (expired release), bumping the
    // version by +1 (claim-transfer surface: an offline old owner's local view
    // is stuck at the old version and only converges once the version advances,
    // guarding against ABA replay; a same-owner rollback advances too); refresh
    // when this cell already owns it (version unchanged, idempotent); when owned
    // by another cell, push a ready=0 revoke marker (the frame receiver uses it
    // to tear down stale local routes - offline-period gaps converge via
    // re-registration, see the L108 slice). Claims are exclusive: never
    // reassign someone else's Space (rebalancing rides the L108 topology batch).
    //
    // Claim eligibility (L104 load adjudication + capacity-declaration slice):
    // a cell that is not ready, self-reports as draining, or was unilaterally
    // downsized by World (retire) claims no new Space - a live process is not
    // the same as an assignable one; existing ownership still refreshes as
    // usual (draining drops spaces but not the right to hold them); a cell
    // whose declared capabilities do not cover the Space's needs likewise does
    // not claim - lacking capacity is an explicit rejection (world-cell-
    // management §5), leaving the Space in the pool for a qualified candidate
    // rather than parking it on an unqualified cell to make do. A released
    // Space goes least-load-first: if some candidate with strictly lower load
    // is equally qualified, this cell yields (claiming again on the next
    // acceptance/refresh once the load surface converges); on equal load,
    // priority goes to whoever was accepted first (no thrashing reassignment).
    if (config_.assignSpaces.empty()) {
        return;
    }
    if (journalMissingAtBoot_) {
        if (!missingJournal_) {
            missingJournal_ = true;
            worldLog().warning(
                "world journal missing evidence: cell=" + std::to_string(reg.cell_id)
                + " has no tombstone; all assignments frozen");
        }
        for (const auto& slot : config_.assignSpaces) {
            worldLog().warning(
                "space assignment blocked by missing journal evidence: space="
                + std::to_string(slot.space_id));
        }
        return;
    }
    const bool may_claim = reg.ready && reg.drain_state == 0 && !reg.retire;
    for (const auto& slot : config_.assignSpaces) {
        const std::uint64_t space_id = slot.space_id;
        if (missingJournal_) {
            worldLog().warning(
                "space assignment blocked by missing journal evidence: space="
                + std::to_string(space_id));
            continue;
        }
        // Conflict freeze (batch B 967 adjudication surface): while frozen, push
        // no new assignment, no refresh, no revoke (design draft §4 - before the
        // divergence between self-report and the authority table is settled,
        // either side's claim could cement a wrong ownership; unfreezing is
        // booked against the manual-repair batch).
        if (conflictedSpaces_.count(space_id) > 0) {
            continue;
        }
        auto it = spaceAssignments_.find(space_id);
        if (it == spaceAssignments_.end() || it->second.cell_id == 0) {
            // Unallocated / released: not 962 when unqualified, out of capacity
            // (capabilities do not cover), or yielding (no ownership view to push)
            if (!may_claim || !capability_fit(reg.capabilities, slot.needs) ||
                lower_load_peer(reg.cell_id, reg.load, slot.needs)) {
                continue;
            }
            const bool reclaim = it != spaceAssignments_.end();  // owner=0
            if (reclaim) {
                ++it->second.version;  // reclaim transfer: version advance (ABA guard)
            } else {
                SpaceAssignment a;
                a.space_id = space_id;
                a.cell_id = reg.cell_id;
                a.version = 1;
                it = spaceAssignments_.emplace(space_id, a).first;
            }
            it->second.cell_id = reg.cell_id;
            // write-ahead (batch A journal v2): 962 is pushed only after the A
            // row is appended and flushed - the durable decision precedes the
            // external declaration. On a persistence failure, roll back the
            // in-memory claim and skip the declaration (the Space stays in the
            // pool for a retry on the next acceptance, alerting loudly; refresh
            // and revoke markers do not pass this gate - no transfer occurs,
            // and the last A row already covers that ownership + version).
            if (!appendJournalRow("A " + std::to_string(space_id) + "|"
                                  + std::to_string(reg.cell_id) + "|"
                                  + std::to_string(it->second.version), true)) {
                worldLog().warning(
                    "world journal append failed: " + config_.worldJournalPath
                    + " (space claim withheld: space=" + std::to_string(space_id)
                    + " cell=" + std::to_string(reg.cell_id) + ")");
                if (reclaim) {
                    --it->second.version;  // roll back version advance (stay released)
                } else {
                    spaceAssignments_.erase(it);
                }
                continue;
            }
            worldLog().info(reclaim
                                ? "space re-claimed: space=" + std::to_string(space_id)
                                      + " cell=" + std::to_string(reg.cell_id)
                                      + " version=" + std::to_string(it->second.version)
                                : "space assigned: space=" + std::to_string(space_id)
                                      + " cell=" + std::to_string(reg.cell_id)
                                      + " version=1");
            // Location projection publish (L115, D05 §1.1 ordering: journal A
            // row -> 962 -> 968): committed ownership facts go to the directory
            // mirror - claim/reclaim both ready=1 (version watermark is decided
            // by the directory side via idempotence / out-of-order rejection).
            // Layout generation (L120 topology-producer wiring): a claim or
            // reclaim is a committed layout change - advance the global topology
            // version and carry it with the projection.
            ++topology_version_;
            publishProjection(space_id, reg.cell_id, it->second.version,
                              topology_version_, reg.host,
                              static_cast<std::uint32_t>(reg.port < 0 ? 0 : reg.port),
                              true);
        } else if (it->second.cell_id != reg.cell_id) {
            if (m1Link_) {
                m1Link_->sendCellSpaceAssign(peer, it->second.version,
                                             config_.m1AuthorityEpoch, space_id,
                                             it->second.cell_id, false);
            }
            continue;  // owned by another cell: revoke marker (owner/version = current authority view)
        }
        if (m1Link_) {
            m1Link_->sendCellSpaceAssign(peer, it->second.version,
                                         config_.m1AuthorityEpoch, space_id,
                                         it->second.cell_id, true);
        }
    }
    // Dynamic spaces (off-pool, L134 dynamic-creation assignment path batch):
    // the pool loop covers pool members only - minted off-pool spaces must also
    // receive this cell's current authority view (962 refresh after
    // re-registration/restart: this cell owns = ready=1, owned by another =
    // ready=0 revoke marker, owner=0 released state pushes nothing - a dynamic
    // space is a temporary Instance that is destroyed on release and never
    // revived). No push during a conflict freeze (same as the pool loop §4).
    // mintedDynamicSpaces_ is loaded from D-row replay (journal off = empty;
    // in-pool ownership likewise has no restart memory, so consistent).
    for (const auto& space_id : mintedDynamicSpaces_) {
        if (conflictedSpaces_.count(space_id) > 0) {
            continue;
        }
        const auto dit = spaceAssignments_.find(space_id);
        if (dit == spaceAssignments_.end() || dit->second.cell_id == 0) {
            continue;  // no entry / released: no push (do not revive)
        }
        const bool mine = dit->second.cell_id == reg.cell_id;
        if (m1Link_) {
            m1Link_->sendCellSpaceAssign(peer, dit->second.version,
                                         config_.m1AuthorityEpoch, space_id,
                                         dit->second.cell_id, mine);
        }
    }
}

bool WorldApp::lower_load_peer(std::uint64_t cell_id, std::int32_t load,
                               std::int32_t needs) const {
    // Least-load-first (L104 load adjudication + capacity-declaration slice):
    // if any qualified candidate in the registry has strictly lower load, this
    // cell yields - qualified = ready, not draining, not retired, and its
    // declared capabilities cover the Space's needs (an unqualified lower-load
    // peer does not participate in adjudication, otherwise the qualified side
    // would hand ownership to an ineligible one and the Space would be stranded
    // permanently). No yielding on equal load (claim goes to whoever was
    // accepted first, so the ruling is stable under registration order);
    // suspect entries still participate - with the link undecided, leaving the
    // ownership unmoved beats grabbing. Retire-intent entries are excluded:
    // they never claim, so yielding to one would strand that Space permanently.
    for (const auto& entry : cellRegistrations_) {
        const auto& other = entry.second;
        if (other.cell_id != cell_id && other.ready && other.drain_state == 0 &&
            !other.retire && capability_fit(other.capabilities, needs) &&
            other.load < load) {
            return true;
        }
    }
    return false;
}

void WorldApp::releaseCellSpaces(std::uint64_t cell_id) {
    // Expired release (L108 reclaim slice, same context as driveCellRegistry):
    // owner set to 0, version unchanged - a release is not a claim, no transfer
    // occurs; the reclaiming side converges via a +1 version bump in
    // pushSpaceAssignments. The entry is retained: pool membership does not
    // disappear with a heartbeat, the Space returns to the pool for claiming.
    for (auto& entry : spaceAssignments_) {
        // Conflict freeze (batch B 967 adjudication surface): no release while
        // frozen (design draft §4: "no new assignment, no release") - the entry
        // stays on ice at its current owner, awaiting a manual-repair ruling to
        // unfreeze.
        if (conflictedSpaces_.count(entry.first) > 0) {
            continue;
        }
        if (entry.second.cell_id == cell_id) {
            entry.second.cell_id = 0;
            // R row (batch A journal v2): a release is a terminal transfer
            // (owner reset to zero, version unchanged); replay follows the last
            // A/R row per space - if absent, a restart would wrongly assume the
            // old owner still holds the right. Failure alerts are degraded
            // (batch 30 availability takes priority; load-surface reconciliation
            // ruling follows batch B).
            if (!appendJournalRow("R " + std::to_string(entry.first))) {
                worldLog().warning("world journal append failed: "
                                   + config_.worldJournalPath
                                   + " (release replays as owned: space="
                                   + std::to_string(entry.first) + ")");
            }
            worldLog().info("space released: space="
                            + std::to_string(entry.first)
                            + " cell=" + std::to_string(cell_id)
                            + " version=" + std::to_string(entry.second.version));
            // Release tombstone projection (L115): the R row is on disk (or an
            // alert was degraded) - the in-memory ownership fact (owner=0) goes
            // to the directory erasure surface; the version stays unchanged and
            // is ruled by the directory-side tombstone-hit watermark.
            // Layout generation (L120 topology-producer wiring): a release is a
            // committed layout change - advance the global topology version and
            // carry it with the tombstone (0 = undeclared, only valid before the
            // first change at first boot / after a restart).
            ++topology_version_;
            publishProjection(entry.first, 0, entry.second.version,
                              topology_version_, "", 0, false);
            // Release revoke marker pushed to the former owner (L134 two-cell
            // reclaim-confirmation batch): previously a release only returned
            // the space to the pool without notifying anyone -
            // pushSpaceAssignments takes the reclaim branch only for owner=0,
            // so a released cell never hears about it when retired or with no
            // qualified candidate (the "converges on the next reclaim" note in
            // beginCellRetire never actually converges). Here we send ready=0
            // directly so the former owner yields at once; registration already
            // removed (a journal-expired owner has no peer) = best-effort, skip.
            // The cell-side application surface lets the version gate pass via
            // the ready 1->0 transition (release keeps the version unchanged);
            // after remove_space succeeds, the 969 receipt confirms the remote
            // destroy (D14 #4).
            const auto releasing = cellRegistrations_.find(cell_id);
            if (releasing != cellRegistrations_.end() && m1Link_) {
                m1Link_->sendCellSpaceAssign(releasing->second.peer,
                                             entry.second.version,
                                             config_.m1AuthorityEpoch,
                                             entry.first, 0, false);
            }
        }
    }
}

void WorldApp::onCellSpaceReport(const std::string& peer, const CellSpaceReport& report) {
    // Reconciliation self-report acceptance (967, disconnect-reconciliation
    // batch B; the M1 pump context is the registry single-writer context, the
    // same entry as onCellRegister/onCellRetire). Check entry by entry against
    // the authoritative ownership table (design draft §4) - the ruling takes
    // effect in place, with no receipt (the 962 full-pool authority view is the
    // ruling carrier; freezes are not pushed via the protocol). request_id = 0
    // is reserved (silently dropped, same correlation-key discipline as
    // 952/960).
    if (report.request_id == 0 || report.cell_id == 0 || report.space_id == 0) {
        return;
    }
    const auto reg = cellRegistrations_.find(report.cell_id);
    if (reg == cellRegistrations_.end()) {
        // Unregistered source: no standing in adjudication (the reconciliation
        // table is registry-authoritative), drop.
        worldLog().info("space report from unregistered cell dropped: cell="
                        + std::to_string(report.cell_id)
                        + " space=" + std::to_string(report.space_id));
        return;
    }
    if (report.start_epoch != reg->second.start_epoch) {
        // Stale-incarnation report: the registry is already on a newer epoch
        // (new incarnation), so the old endpoint's view has no reconciliation
        // authority; drop it.
        worldLog().info("space report from stale incarnation dropped: cell="
                        + std::to_string(report.cell_id)
                        + " reported_epoch=" + std::to_string(report.start_epoch));
        return;
    }
    if (reg->second.suspect) {
        // Control-plane-disconnect isolation: until the 961 recheck returns,
        // self-reports from an old incarnation or old endpoint on the same
        // registration epoch but via the new/old link may not take part in
        // reconciliation, nor use 967 to prove stale ownership.
        worldLog().warning("space report from suspect cell dropped: cell="
                           + std::to_string(report.cell_id)
                           + " space=" + std::to_string(report.space_id));
        return;
    }
    ++spaceReportCount_;
    const auto entry = spaceAssignments_.find(report.space_id);
    if (!config_.worldJournalPath.empty() && entry != spaceAssignments_.end() &&
        entry->second.cell_id == report.cell_id &&
        entry->second.version == report.applied_version) {
        appendJournalRow("C " + std::to_string(report.space_id) + '|'
                         + std::to_string(report.cell_id) + '|'
                         + std::to_string(report.applied_version));
        ++reconciledSpaceCount_;
    }
    if (entry == spaceAssignments_.end()) {
        // No authority on record (§4 "no S record | C reports S" row): the
        // authoritative ownership table has no such Space (off-pool id, or an
        // in-pool id never claimed / with lost memory) - source isolation is
        // unclear, put it in the conflict set (observation surface; an off-pool
        // id has no assignment semantics to freeze, the freeze surface only
        // applies in-pool by nature).
        const bool fresh = conflictedSpaces_.insert(report.space_id).second;
        worldLog().warning("space report conflict (no authoritative record): space="
                           + std::to_string(report.space_id)
                           + " cell=" + std::to_string(report.cell_id)
                           + (fresh ? " (frozen)" : " (already frozen)"));
        return;
    }
    if (entry->second.cell_id == report.cell_id) {
        if (entry->second.version == report.applied_version) {
            // Match (§4 row 1): hold, no-op. The real-link 967 reconciliation
            // observation rows from the standalone cellServer process (does not
            // change the ruling, only makes smoke asserts possible).
            worldLog().info("space report reconciled: space="
                            + std::to_string(report.space_id)
                            + " cell=" + std::to_string(report.cell_id)
                            + " version=" + std::to_string(report.applied_version));
            return;
        }
        // Version conflict (§4 row 2): authority still assigns this Space to
        // this cell but the applied version does not match - journal is behind
        // or the application surface has drifted; freeze the Space (no claim,
        // no release, no push), awaiting reconciliation repair.
        const bool fresh = conflictedSpaces_.insert(report.space_id).second;
        worldLog().warning("space report version conflict: space="
                           + std::to_string(report.space_id)
                           + " cell=" + std::to_string(report.cell_id)
                           + " authoritative=" + std::to_string(entry->second.version)
                           + " applied=" + std::to_string(report.applied_version)
                           + (fresh ? " (frozen)" : " (already frozen)"));
        return;
    }
    // The rest (owner=0 released / owned by another): authority has advanced
    // - the 962 full-pool view is the ruling, the reporting side converges via
    // the revoke-marker / reclaim pushes (§4 row 3 existing path), convergence
    // lag does not enter the conflict set.
    worldLog().info("space report lags authority: space="
                    + std::to_string(report.space_id)
                    + " cell=" + std::to_string(report.cell_id)
                    + " authoritative_owner=" + std::to_string(entry->second.cell_id)
                    + " applied=" + std::to_string(report.applied_version));
}

const WorldApp::SpaceAssignment* WorldApp::find_space_assignment(
    std::uint64_t space_id) const {
    const auto it = spaceAssignments_.find(space_id);
    return it != spaceAssignments_.end() ? &it->second : nullptr;
}

void WorldApp::onCellSpaceReclaimDone(const std::string& peer,
                                      const CellSpaceReclaimDone& done) {
    // Remote-destroy receipt acceptance (969, L134 two-cell reclaim
    // confirmation batch; the M1 pump context is the registry single-writer
    // context, same entry as onCellSpaceReport). Bookkeeping is the
    // confirmation surface - this is how World learns "the remote reclaim has
    // taken effect" (D14 assertion #4). Source validation as with 967: drop
    // request_id=0 (reserved), drop unregistered sources without adjudication
    // standing, drop stale incarnations (start_epoch mismatch), drop during the
    // suspect period. Bookkeeping does not adjudicate ownership (the 962
    // full-pool authority view is the ruling carrier, same convention as 967);
    // a confirmation record is not the current state - a reclaim after release
    // does not affect existing confirmations.
    if (done.request_id == 0 || done.cell_id == 0 || done.space_id == 0) {
        return;
    }
    const auto reg = cellRegistrations_.find(done.cell_id);
    if (reg == cellRegistrations_.end()) {
        worldLog().info("space reclaim done from unregistered cell dropped: cell="
                        + std::to_string(done.cell_id)
                        + " space=" + std::to_string(done.space_id));
        return;
    }
    if (done.start_epoch != reg->second.start_epoch) {
        worldLog().info("space reclaim done from stale incarnation dropped: cell="
                        + std::to_string(done.cell_id)
                        + " reported_epoch=" + std::to_string(done.start_epoch));
        return;
    }
    if (reg->second.suspect) {
        worldLog().warning("space reclaim done from suspect cell dropped: cell="
                           + std::to_string(done.cell_id)
                           + " space=" + std::to_string(done.space_id));
        return;
    }
    auto& conf = reclaimConfirmations_[done.space_id];
    conf.space_id = done.space_id;
    conf.cell_id = done.cell_id;
    ++conf.count;
    ++reclaimDoneCount_;
    worldLog().info("space reclaim confirmed: space=" + std::to_string(done.space_id)
                    + " cell=" + std::to_string(done.cell_id)
                    + " count=" + std::to_string(conf.count));
}

const WorldApp::ReclaimConfirmation* WorldApp::find_reclaim_confirmation(
    std::uint64_t space_id) const {
    const auto it = reclaimConfirmations_.find(space_id);
    return it != reclaimConfirmations_.end() ? &it->second : nullptr;
}

void WorldApp::publishProjection(std::uint64_t space_id, std::uint64_t cell_id,
                                 std::uint64_t version,
                                 std::uint64_t topology_version,
                                 const std::string& cell_host,
                                 std::uint32_t cell_port, bool ready) {
    // No publish surface present = no-op (surface-off form: the directory side
    // converges via kUp replay and the next ownership change); present = direct
    // send (same management pump thread - same thread discipline as publish/
    // pump, see the client header). topology_version = layout generation passed
    // through (L120 topology-producer wiring, carried by 968). cell_host/
    // cell_port = the owning cell's M1 listening endpoint (L122 gateway direct
    // endpoint-discovery surface, carried by 968; empty/0 in tombstones).
    if (projection_ != nullptr) {
        projection_->publish(space_id, cell_id, version, topology_version,
                             config_.m1AuthorityEpoch, cell_host, cell_port,
                             ready);
    }
}

} // namespace world_app
