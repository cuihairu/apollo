#pragma once

// Write-behind journal (contract §1.5 PersistJournal; attribute-sync §8.2 terms):
//   changes are appended to the journal (also the recovery checkpoint) → a fixed quota is drained evenly each tick → periodic snapshot compaction;
//   on process restart, replay from the journal checkpoint (infrastructure for P1-5 Recovery).
//
// Skeleton terms (P1-4):
//   - the file is the sole authority: append writes one line of text (seq|timestamp_ms|key|payload),
//     pending_ is the in-memory mirror;
//   - drain(sink, max): dequeue up to the quota; sink returning true counts as applied;
//     applied lines are compacted out of the file by compact();
//   - replay(sink): replay all entries from the start of the file (crash recovery), then continue the seq numbering;
//   - thread safety (PlayerStore save serialization batch): append/open/replay/compact
//     are mutually exclusive in-class; drain is serialized (drain mutex) and sink runs outside the journal lock —
//     concurrent multi-thread append plus single/multi-thread drain loses no entries and preserves order (seq is monotonic).
//
// Durability batch (2026-10-13): append uses a persistent handle (P1-4 per-line open/close exceeded the frame budget by
// 1-3x in measurements, capacity-and-benchmark §2.4) — the per-line flush durability contract
// is unchanged; on write failure the handle is closed and reopened on the next append tick (self-healing with the old per-line open semantics); compact
// uses a tmp+rename atomic rewrite that swaps the inode (Windows also forbids deleting an open file), so
// the handle is closed before compaction and reopened after the rewrite.

#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>

namespace apollo::data::journal {

struct JournalEntry {
    std::uint64_t sequence = 0;
    std::int64_t timestamp_ms = 0;
    std::string key;      // Business key (e.g. a decimal player id string)
    std::string payload;  // Business payload (a JSON line)
};

class PersistJournal {
public:
    // Returning false means the entry was not applied (it stays in the queue and is retried next round)
    using ApplySink = std::function<bool(const JournalEntry&)>;

    explicit PersistJournal(std::string journal_path);

    // Open (or create) the journal file; if it exists, restore next_sequence_
    bool open();

    // Append one entry (write-ahead: persist to disk before enqueueing); returns the assigned global sequence (0 = disk write failed)
    std::uint64_t append(std::string key, std::string payload, std::int64_t timestamp_ms);

    // Number of unapplied entries
    std::size_t pending() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return pending_.size();
    }

    // Quota dequeue: hand at most max_entries entries to sink; returns the number actually applied
    std::size_t drain(const ApplySink& sink, std::size_t max_entries);

    // Crash recovery replay: hand all file entries to sink; returns the number replayed.
    // Only call during startup (after open, before append).
    std::size_t replay(const ApplySink& sink);

    // Snapshot compaction: rewrite the file with only unapplied entries; returns the entry count after compaction.
    // When applied is empty, the file is truncated to zero.
    std::size_t compact();

    std::uint64_t next_sequence() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return next_sequence_;
    }

private:
    // Persistent write handle (app|binary); a closed handle is reopened on the next append tick
    bool ensure_handle();

    std::string journal_path_;
    std::deque<JournalEntry> pending_;
    std::uint64_t next_sequence_ = 1;
    bool opened_ = false;
    std::ofstream out_;

    mutable std::mutex mutex_;   // Data-plane mutex (append/open/drain/compact/replay)
    std::mutex drainMutex_;      // Drain serialization (multiple drainers are mutually exclusive; sink runs outside the lock)
};

} // namespace apollo::data::journal
