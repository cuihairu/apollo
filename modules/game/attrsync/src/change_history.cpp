#include "apollo/game/attrsync/change_history.hpp"

#include <algorithm>

namespace apollo::game::attrsync {

ChangeHistory::ChangeHistory(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity), ring_(capacity_) {}

std::uint64_t ChangeHistory::append(std::uint32_t attr_id, std::int64_t value) {
    ++world_seq_;
    ring_[head_] = HistoryEntry{world_seq_, attr_id, value};
    head_ = (head_ + 1) % capacity_;
    if (size_ < capacity_) {
        ++size_;
    }
    return world_seq_;
}

std::vector<HistoryEntry> ChangeHistory::entries_since(std::uint64_t since_seq) const {
    std::vector<HistoryEntry> result;
    if (size_ == 0) {
        return result;
    }

    // Entries in the ring buffer are laid out in write order
    // Start position: once wrapped, head_ is the oldest entry; otherwise 0 is the earliest
    std::size_t start = (size_ == capacity_) ? head_ : 0;

    for (std::size_t i = 0; i < size_; ++i) {
        const auto& entry = ring_[(start + i) % capacity_];
        if (entry.seq > since_seq) {
            result.push_back(entry);
        }
    }
    return result;
}

}  // namespace apollo::game::attrsync
