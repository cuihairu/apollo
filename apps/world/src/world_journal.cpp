#include "world_app/world_app.hpp"
#include "world_app_detail.hpp"
// POSIX journal fsync (batch A decision closed out)
#include <fcntl.h>
#include <fstream>
#include <unistd.h>
#include <algorithm>
#include <limits>

namespace world_app {

namespace {

// Library-side log outlet (single definition lives in detail; this unit
// forwards - defined in world_app.cpp)
apollo::core::log::Logger& worldLog() {
    return detail::world_log();
}

// Assignment-pool membership check (per the SpaceSlot table contract; pool is
// reused in two places: load-time terminal-state rebuild + observation).
bool pool_has(const WorldAppConfig& config, std::uint64_t space_id) {
    for (const auto& slot : config.assignSpaces) {
        if (slot.space_id == space_id) {
            return true;
        }
    }
    return false;
}
} // namespace

//==============================================================================
// Management journal (journal v2 load replay / unified append entry point /
// epoch tombstone watermarks)
//==============================================================================

void WorldApp::loadWorldJournal() {
    // Management journal load (startup window, before the M1 link opens - the
    // acceptance surface is not up, so there is no concurrent writer).
    // v2 row types (world-reconciliation design draft §2, prefix-tagged):
    // `[T] cell|epoch` epoch tombstone (the T prefix is optional - v1 bare rows
    // are upgraded in place, no migration), `A space|cell|version` claim
    // transfer, `R space` release (owner reset to zero, version unchanged),
    // `B epoch` startup epoch. Terminal loaded state = last A/R per space + max
    // T per cell + max B. Zero id / non-numeric / missing fields / extra fields
    // = corruption, explicitly refuse startup (no silent partial replay - same
    // contract as the orders journal); strip a trailing \r (defense against the
    // Windows line-ending logging pitfall). Missing file = first boot, create it
    // by appending (the ban on substituting an empty journal is ruled on in
    // batch C).
    // Dynamic-mint counter baseline (L134 dynamic-creation assignment path
    // batch): first align with the pool ids (still valid on the journal-off /
    // missing-file early-return paths); when a journal is present, after parsing
    // D/A rows raise it to max(pool ∪ D ∪ A) + 1 - a restart must not re-mint an
    // already minted id.
    for (const auto& slot : config_.assignSpaces) {
        nextDynamicSpaceId_ = std::max(nextDynamicSpaceId_, slot.space_id);
    }
    ++nextDynamicSpaceId_;
    if (config_.worldJournalPath.empty()) {
        return;
    }
    std::ifstream in(config_.worldJournalPath, std::ios::binary);
    if (!in) {
        // Empty-journal determination (world-reconciliation §2) has two steps:
        // at startup, a missing file is first admitted as a "vacuum candidate
        // with no cell dial-in"; the first 961 dial-in then proves an old
        // management relationship existed, switching to recorded-missing and
        // freezing the whole pool. A load-side T watermark can also prove the
        // evidence is missing directly.
        journalMissingAtBoot_ = true;
        if (!cellEpochWatermarks_.empty()) {
            missingJournal_ = true;
            worldLog().warning(
                "world journal file missing: " + config_.worldJournalPath
                + " known_cells=" + std::to_string(cellEpochWatermarks_.size())
                + " (missing journal evidence frozen all assignments)");
            return;
        }
        return;  // no records = first-boot candidate; ruled by dial-in evidence after acceptance
    }
    const auto bad_line = [&](std::uint64_t line_no, const char* why) {
        throw std::runtime_error(std::string("world journal corrupt (") + why
                                 + ") at " + config_.worldJournalPath + ":"
                                 + std::to_string(line_no));
    };
    const auto parse_u64 = [&](const std::string& field,
                               std::uint64_t line_no) -> std::uint64_t {
        std::size_t pos = 0;
        std::uint64_t value = 0;
        try {
            value = std::stoull(field, &pos);
        } catch (const std::exception&) {
            bad_line(line_no, "not a number");
        }
        if (pos != field.size() || field.empty()) {
            bad_line(line_no, "trailing garbage");
        }
        return value;
    };
    struct ReplaySpace {
        std::uint64_t cell_id = 0;
        std::uint64_t version = 0;
    };
    std::unordered_map<std::uint64_t, ReplaySpace> replay;
    std::uint64_t max_boot_epoch = 0;
    bool saw_boot_row = false;
    std::string line;
    std::uint64_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        if (line.compare(0, 2, "A ") == 0) {
            const std::string body = line.substr(2);
            const auto b1 = body.find('|');
            if (b1 == std::string::npos) {
                bad_line(line_no, "missing '|'");
            }
            const auto b2 = body.find('|', b1 + 1);
            if (b2 == std::string::npos) {
                bad_line(line_no, "missing '|'");
            }
            if (body.find('|', b2 + 1) != std::string::npos) {
                bad_line(line_no, "extra field");
            }
            const auto space_id = parse_u64(body.substr(0, b1), line_no);
            const auto cell_id = parse_u64(body.substr(b1 + 1, b2 - b1 - 1), line_no);
            const auto version = parse_u64(body.substr(b2 + 1), line_no);
            if (space_id == 0 || cell_id == 0 || version == 0) {
                bad_line(line_no, "zero id or version");
            }
            replay[space_id] = ReplaySpace{cell_id, version};  // last A row wins
            continue;
        }
        if (line.compare(0, 2, "R ") == 0) {
            const std::string body = line.substr(2);
            if (body.find('|') != std::string::npos) {
                bad_line(line_no, "extra field");
            }
            const auto space_id = parse_u64(body, line_no);
            if (space_id == 0) {
                bad_line(line_no, "zero space id");
            }
            const auto it = replay.find(space_id);
            if (it != replay.end()) {
                it->second.cell_id = 0;  // terminal state: owner zeroed (version kept)
            }
            // R with no prior A = no-op (releasing equals never having claimed)
            continue;
        }
        if (line.compare(0, 2, "D ") == 0) {
            // D row (L134 dynamic-creation assignment path batch):
            // `D space_id` dynamic-mint marker - minting is the first row of a
            // durable fact (write-ahead before the A row); load uses it to
            // rebuild off-pool dynamic spaces as usual (old A rows after a
            // static pool-config change are still skipped, so batch B
            // reconciliation semantics stay intact). Duplicate D = idempotent
            // (set converges). D with no A = minted but never assigned (the
            // persistence-interruption surface): only raise the counter, create
            // no entry, leave the space for re-minting (the counter has passed).
            const std::string body = line.substr(2);
            if (body.find('|') != std::string::npos) {
                bad_line(line_no, "extra field");
            }
            const auto space_id = parse_u64(body, line_no);
            if (space_id == 0) {
                bad_line(line_no, "zero space id");
            }
            mintedDynamicSpaces_.insert(space_id);
            continue;
        }
        if (line.compare(0, 2, "B ") == 0) {
            const std::string body = line.substr(2);
            if (body.find('|') != std::string::npos) {
                bad_line(line_no, "extra field");
            }
            const auto epoch = parse_u64(body, line_no);
            if (epoch == 0) {
                bad_line(line_no, "zero epoch");
            }
            max_boot_epoch = std::max(max_boot_epoch, epoch);
            saw_boot_row = true;
            continue;
        }
        if (line.compare(0, 2, "C ") == 0 || line.compare(0, 2, "S ") == 0) {
            continue;
        }
        // T rows (optional prefix): v2 carries the `T ` prefix or a v1 bare row,
        // same parsing; other pipe-less row types are explicitly corrupted (so a
        // new row type is not swallowed by the T compatibility surface by mistake).
        if (line.compare(0, 2, "T ") != 0 && line.find('|') == std::string::npos) {
            bad_line(line_no, "unknown row type");
        }
        std::string body;
        if (line.compare(0, 2, "T ") == 0) {
            body = line.substr(2);
        } else {
            body = line;
        }
        const auto bar = body.find('|');
        if (bar == std::string::npos) {
            bad_line(line_no, "missing '|'");
        }
        if (body.find('|', bar + 1) != std::string::npos) {
            bad_line(line_no, "extra field");
        }
        const auto cell_id = parse_u64(body.substr(0, bar), line_no);
        const auto epoch = parse_u64(body.substr(bar + 1), line_no);
        if (cell_id == 0 || epoch == 0) {
            bad_line(line_no, "zero id or epoch");
        }
        auto& wm = cellEpochWatermarks_[cell_id];
        if (epoch > wm) {
            wm = epoch;
        }
    }
    // B row casts the epoch (design draft §5 step 3): restart = max B + 1;
    // first boot with no B row = the configured epoch is the initial one (write
    // the first B row - record before opening the acceptance surface; this
    // function runs before link assembly). Self-cast epoch (config 0) with no B
    // row = nothing to record from, keep the process-self-cast value (naturally
    // different each start). Append failure degrades to an alert: the in-memory
    // epoch has already been cast, so two starts could share an epoch (loudly
    // visible; the flush/fsync durability level follows the design draft's
    // pending decision).
    if (config_.m1AuthorityEpoch != 0 || saw_boot_row) {
        if (saw_boot_row && max_boot_epoch == std::numeric_limits<std::uint64_t>::max()) {
            throw std::runtime_error("world journal epoch exhausted at "
                                     + config_.worldJournalPath);
        }
        const std::uint64_t cast = saw_boot_row ? max_boot_epoch + 1
                                                : config_.m1AuthorityEpoch;
        if (!appendJournalRow("B " + std::to_string(cast))) {
            worldLog().warning("world journal B row append failed: "
                               + config_.worldJournalPath
                               + " (restart may reuse management epoch)");
        }
        config_.m1AuthorityEpoch = cast;  // acceptance surface uniformly uses the cast epoch (passed through 961/962)
    }
    // Terminal-state rebuild into the pool (batch A): pool members only (a
    // non-pool row is counted and alerted - after a pool-config change an old
    // record has no authoritative landing spot, item-by-item reconciliation
    // follows batch B); released entries (owner=0) are still rebuilt - the
    // reclaim +1 version bump depends on the historical version (restarting at
    // version 1 would move backwards, opening an ABA replay surface). Owned
    // entries enter the pending expiry window (release driven by
    // driveCellRegistry).
    std::size_t seeded = 0;
    std::size_t skipped = 0;
    for (const auto& entry : replay) {
        // Off-pool entries: only those with a dynamic-mint marker (D row) are
        // rebuilt as usual - old records after a static pool-config change
        // (no D row) are still skipped (batch B reconciliation has no
        // authoritative landing spot); a dynamic space is authoritative for the
        // D-row minting fact, and rebuild keeps its ownership (so cell 967
        // reconciliation does not misread it as unregistered authority).
        if (!pool_has(config_, entry.first) &&
            mintedDynamicSpaces_.count(entry.first) == 0) {
            ++skipped;
            continue;
        }
        SpaceAssignment a;
        a.space_id = entry.first;
        a.cell_id = entry.second.cell_id;
        a.version = entry.second.version;
        spaceAssignments_[entry.first] = a;
        if (a.cell_id != 0) {
            pendingJournalOwners_[a.cell_id] = config_.bootAtMs;
        }
        ++seeded;
    }
    // Dynamic-mint counter raise (L134 dynamic-creation assignment path batch):
    // max(pool ∪ D rows ∪ A rows) + 1 - a restart must not re-mint an already
    // minted id (A rows include skipped off-pool old records; raise past them
    // too to avoid collisions).
    for (const auto& sid : mintedDynamicSpaces_) {
        nextDynamicSpaceId_ = std::max(nextDynamicSpaceId_, sid + 1);
    }
    for (const auto& kv : replay) {
        nextDynamicSpaceId_ = std::max(nextDynamicSpaceId_, kv.first + 1);
    }
    worldLog().info("world journal loaded: " + config_.worldJournalPath
                    + " watermarks=" + std::to_string(cellEpochWatermarks_.size())
                    + " spaces=" + std::to_string(seeded)
                    + " dynamic=" + std::to_string(mintedDynamicSpaces_.size())
                    + (skipped != 0
                           ? " skipped_nonpool=" + std::to_string(skipped)
                           : "")
                    + " epoch=" + std::to_string(config_.m1AuthorityEpoch));
}

bool WorldApp::appendJournalRow(const std::string& row, bool durable) {
    // Unified journal v2 append entry point (batch A; batch C inspection ruling:
    // A rows fsync - a write-ahead decision must reach the medium first; R/B/T
    // rows flush with failure degraded to an alert, following availability
    // priority). Journal off = pure in-memory semantics, always succeeds
    // (already ruled in batch 30, carried forward). All call sites are on the
    // kernel thread (acceptance points / driver hooks = registry single-writer
    // context), so there are no concurrent writers.
    if (config_.worldJournalPath.empty()) {
        return true;
    }
    std::ofstream out(config_.worldJournalPath, std::ios::app | std::ios::binary);
    if (!out) {
        return false;
    }
    out << row << '\n';
    out.flush();
    if (!out) return false;
    if (!durable) {
        return true;
    }
    const int fd = ::open(config_.worldJournalPath.c_str(), O_RDONLY);
    if (fd < 0) return false;
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    return synced;
}

void WorldApp::recordEpochWatermark(std::uint64_t cell_id, std::uint64_t epoch) {
    // Watermark recording + tombstone append (L101 management journal slice):
    // persist only when the watermark truly advances - an epoch refresh/rollback
    // appends nothing (row redundancy is harmless but this saves I/O; prev is
    // already in the journal or was appended by this process). The v1 bare-row
    // format is kept (the load surface upgrades it in place, no migration). An
    // append failure only warns, never rejects the acceptance: without a
    // tombstone, isolation degrades to the batch-27 in-memory watermark
    // (availability first, loudly visible). Call site = the onCellRegister
    // acceptance point (kernel-thread pump context, single writer).
    const auto it = cellEpochWatermarks_.find(cell_id);
    const std::uint64_t prev = it != cellEpochWatermarks_.end() ? it->second : 0;
    cellEpochWatermarks_[cell_id] = std::max(prev, epoch);
    if (epoch <= prev) {
        return;
    }
    if (!appendJournalRow(std::to_string(cell_id) + '|' + std::to_string(epoch))) {
        worldLog().warning("world journal append failed: " + config_.worldJournalPath
                           + " (isolation degrades to in-memory watermark)");
    }
}

} // namespace world_app
