#pragma once
//
// ChangeHistory — sequence-numbered ring log of changes (attribute-sync §3.1).
//
// Each attribute change appends a (seq, attr_id, value) record. seq increases monotonically;
// the ring buffer has capacity N (default 1024), and older entries are overwritten on overflow.
// The sole truth projection for sync: delta = entries_since(acked_seq),
// snapshot = the current value set (read from attribute storage by the caller).
//

#include <cstdint>
#include <vector>

namespace apollo::game::attrsync {

struct HistoryEntry {
    std::uint64_t seq = 0;
    std::uint32_t attr_id = 0;
    std::int64_t value = 0;  // zigzag-encoded value (design §2.2 standardizes on int64)
};

class ChangeHistory {
public:
    explicit ChangeHistory(std::size_t capacity = 1024);

    // Append a change record and return the new seq
    std::uint64_t append(std::uint32_t attr_id, std::int64_t value);

    // Get changes in the (since_seq, world_seq] interval (excluding since_seq itself)
    [[nodiscard]] std::vector<HistoryEntry> entries_since(std::uint64_t since_seq) const;

    // Current latest seq
    [[nodiscard]] std::uint64_t world_seq() const noexcept { return world_seq_; }

    // Ring capacity
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

    // Number of stored entries
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    // Whether the ring has wrapped (old entries evicted)
    [[nodiscard]] bool wrapped() const noexcept { return size_ > capacity_; }

private:
    std::size_t capacity_;
    std::vector<HistoryEntry> ring_;
    std::size_t head_ = 0;   // next write position
    std::size_t size_ = 0;   // current entry count
    std::uint64_t world_seq_ = 0;
};

}  // namespace apollo::game::attrsync
