#include "apollo/data/orm/persist_journal.hpp"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

namespace apollo::data::journal {

namespace {

// Line format: seq|timestamp_ms|key|payload (key/payload contain no newlines; '|" escapes are preserved verbatim)
bool parse_line(const std::string& line, JournalEntry& out) {
    const auto p1 = line.find('|');
    if (p1 == std::string::npos) {
        return false;
    }
    const auto p2 = line.find('|', p1 + 1);
    if (p2 == std::string::npos) {
        return false;
    }
    const auto p3 = line.find('|', p2 + 1);
    if (p3 == std::string::npos) {
        return false;
    }
    try {
        out.sequence = std::stoull(line.substr(0, p1));
        out.timestamp_ms = std::stoll(line.substr(p1 + 1, p2 - p1 - 1));
    } catch (const std::exception&) {
        return false;
    }
    out.key = line.substr(p2 + 1, p3 - p2 - 1);
    out.payload = line.substr(p3 + 1);
    return true;
}

std::string encode_line(const JournalEntry& e) {
    std::ostringstream os;
    os << e.sequence << '|' << e.timestamp_ms << '|' << e.key << '|' << e.payload << '\n';
    return os.str();
}

// Atomic rewrite: tmp + rename, so a crash during compact/truncate never leaves a partial file
bool rewrite_file(const std::string& path, const std::deque<JournalEntry>& entries) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            return false;
        }
        for (const auto& e : entries) {
            out << encode_line(e);
        }
    }
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

} // namespace

PersistJournal::PersistJournal(std::string journal_path)
    : journal_path_(std::move(journal_path)) {
}

bool PersistJournal::ensure_handle() {
    if (out_.is_open()) {
        return true;
    }
    // Open in binary mode: lines are byte-identical, with no newline translation by Windows text mode
    out_.open(journal_path_, std::ios::app | std::ios::binary);
    return static_cast<bool>(out_);
}

bool PersistJournal::open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (opened_) {
        return true;
    }

    std::ifstream in(journal_path_);
    if (in) {
        JournalEntry e;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || !parse_line(line, e)) {
                continue;
            }
            pending_.push_back(e);
            if (e.sequence >= next_sequence_) {
                next_sequence_ = e.sequence + 1;
            }
        }
    }

    opened_ = true;
    // Failure to open the handle does not fail open (the replay-only recovery surface still works); append retries each tick
    ensure_handle();
    return true;
}

std::uint64_t PersistJournal::append(std::string key, std::string payload, std::int64_t timestamp_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) {
        return 0;
    }

    JournalEntry e;
    e.sequence = next_sequence_;
    e.timestamp_ms = timestamp_ms;
    e.key = std::move(key);
    e.payload = std::move(payload);

    // write-ahead: persist to disk first, then enqueue in memory (persistent handle + per-line flush; durability contract unchanged)
    if (!ensure_handle()) {
        return 0;
    }
    out_ << encode_line(e);
    out_.flush();
    if (!out_) {
        out_.close();  // reopen on the next append tick (self-healing with the same per-line open semantics as before)
        return 0;
    }

    ++next_sequence_;
    pending_.push_back(std::move(e));
    return e.sequence;
}

std::size_t PersistJournal::drain(const ApplySink& sink, std::size_t max_entries) {
    if (!sink) {
        return 0;
    }
    // Serialize drain: multiple drainers are mutually exclusive (sink disk I/O runs outside the journal lock)
    std::lock_guard<std::mutex> drainLock(drainMutex_);

    std::size_t applied = 0;
    bool failed = false;
    while (applied < max_entries && !failed) {
        JournalEntry front;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_.empty()) {
                break;
            }
            front = pending_.front();
            pending_.pop_front();
        }
        if (!sink(front)) {
            // Apply failure: push the entry back to the queue head (appends in the meantime go to the tail, preserving relative order —
            // stop at the first failure (order is preserved; the failed entry is retried next round)
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.push_front(std::move(front));
            failed = true;
            break;
        }
        ++applied;
    }

    if (applied > 0) {
        compact();  // Compact the applied portion out of the file
    }
    return applied;
}

std::size_t PersistJournal::replay(const ApplySink& sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) {
        return 0;
    }

    std::size_t count = 0;
    std::ifstream in(journal_path_);
    if (!in) {
        return 0;
    }

    JournalEntry e;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || !parse_line(line, e)) {
            continue;
        }
        if (sink && sink(e)) {
            ++count;
        }
    }
    return count;
}

std::size_t PersistJournal::compact() {
    std::lock_guard<std::mutex> lock(mutex_);
    // Close the handle before rewriting: tmp+rename swaps the inode (a stale handle writing on would be a ghost file and lose data),
    // Windows also forbids deleting an open file; reopen after the rewrite, and retry on the next append if opening fails
    out_.close();
    if (!rewrite_file(journal_path_, pending_)) {
        return pending_.size();
    }
    ensure_handle();
    return pending_.size();
}

} // namespace apollo::data::journal
