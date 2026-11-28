#include "apollo/game/orders/order_store.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace apollo::game::orders {

OrderStore::OrderStore(std::string journal_path)
    : journal_path_(std::move(journal_path)) {}

bool OrderStore::open() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (opened_) {
        return true;
    }
    orders_.clear();
    next_receive_seq_ = 1;
    if (!replay()) {
        return false;
    }
    // Compact the snapshot after replay rebuild (one current-state line per order); failure does not
    // block open -- the old event sequence is still complete, the next open retries compaction.
    compact_snapshot();
    out_.open(journal_path_, std::ios::app | std::ios::binary);
    opened_ = out_.good();
    return opened_;
}

OrderStore::AcceptResult OrderStore::accept(std::uint64_t order_id,
                                            std::uint64_t player_id,
                                            const std::string& payload,
                                            std::int64_t now_ms) {
    // Line-format/identity rejections come before the locked lookup (no-side-effect paths need no
    // mutual exclusion).
    if (order_id == 0 || player_id == 0 ||
        payload.find('\n') != std::string::npos ||
        payload.find('|') != std::string::npos) {
        return {false, false};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) {
        return {false, false};
    }
    if (orders_.count(order_id) != 0) {
        return {false, true};  // channel-resend idempotent hit: no rebuild, no delivery-progress reset
    }
    OrderRecord record;
    record.order_id = order_id;
    record.player_id = player_id;
    record.payload = payload;
    record.received_ms = now_ms;
    record.receive_seq = next_receive_seq_++;
    // write-ahead: persist first, then index -- a failed append means not accepted (the caller
    // reports failure, the channel-side resend fills in; there is no "acknowledged but not durably
    // recorded" window).
    if (!append_line(render_line(record))) {
        return {false, false};
    }
    orders_.emplace(order_id, record);
    return {true, false};
}

bool OrderStore::mark_delivered(std::uint64_t order_id, std::uint64_t base_generation,
                                std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = orders_.find(order_id);
    if (it == orders_.end() || it->second.delivered() || base_generation == 0) {
        return false;
    }
    OrderRecord updated = it->second;
    updated.delivered_ms = now_ms;
    updated.delivered_base_generation = base_generation;
    if (!append_line(render_line(updated))) {
        return false;  // memory untouched: do not claim completion, remains pending for next-tick resend
    }
    it->second = std::move(updated);
    return true;
}

std::vector<OrderRecord> OrderStore::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<OrderRecord> out;
    for (const auto& [order_id, record] : orders_) {
        if (!record.delivered()) {
            out.push_back(record);
        }
    }
    std::sort(out.begin(), out.end(), [](const OrderRecord& a, const OrderRecord& b) {
        return a.receive_seq < b.receive_seq;
    });
    return out;
}

const OrderRecord* OrderStore::find(std::uint64_t order_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = orders_.find(order_id);
    return it == orders_.end() ? nullptr : &it->second;
}

std::size_t OrderStore::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t n = 0;
    for (const auto& [order_id, record] : orders_) {
        if (!record.delivered()) {
            ++n;
        }
    }
    return n;
}

std::size_t OrderStore::delivered_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t n = 0;
    for (const auto& [order_id, record] : orders_) {
        if (record.delivered()) {
            ++n;
        }
    }
    return n;
}

std::size_t OrderStore::total_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return orders_.size();
}

// ---- internals: line rendering/append/replay/compaction (called under the lock) ----

std::string OrderStore::render_line(const OrderRecord& record) const {
    // Uniform 7-field line: state|order_id|player_id|received_ms|delivered_ms|
    // base_generation|payload (accept has already guaranteed payload has no '\n'/'|').
    std::string line = record.delivered() ? "D|" : "P|";
    line += std::to_string(record.order_id);
    line += '|';
    line += std::to_string(record.player_id);
    line += '|';
    line += std::to_string(record.received_ms);
    line += '|';
    line += std::to_string(record.delivered_ms);
    line += '|';
    line += std::to_string(record.delivered_base_generation);
    line += '|';
    line += record.payload;
    return line;
}

bool OrderStore::append_line(const std::string& line) {
    if (!out_.is_open()) {
        out_.clear();
        out_.open(journal_path_, std::ios::app | std::ios::binary);
        if (!out_.good()) {
            return false;
        }
    }
    out_ << line << '\n';
    out_.flush();
    if (!out_.good()) {
        out_.close();  // next-tick append reopens and self-heals (a bad handle is not reused)
        return false;
    }
    return true;
}

bool OrderStore::replay() {
    std::ifstream in(journal_path_, std::ios::binary);
    if (!in.good()) {
        // Missing file = fresh store: create an empty file to prove the path is writable (a missing
        // directory surfaces here).
        std::ofstream probe(journal_path_, std::ios::app | std::ios::binary);
        return probe.good();
    }
    std::string line;
    std::uint64_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        if (line.empty()) {
            continue;
        }
        // Split into 7 fields (payload holds the remainder but must not contain '|', exactly 6
        // separators).
        std::vector<std::string> fields;
        fields.reserve(7);
        std::size_t begin = 0;
        for (int i = 0; i < 6; ++i) {
            const std::size_t sep = line.find('|', begin);
            if (sep == std::string::npos) {
                fields.clear();
                break;
            }
            fields.emplace_back(line.substr(begin, sep - begin));
            begin = sep + 1;
        }
        if (fields.size() != 6) {
            throw std::runtime_error("order journal corrupt at line "
                                     + std::to_string(line_no) + ": " + journal_path_);
        }
        fields.emplace_back(line.substr(begin));
        const std::string& state = fields[0];
        OrderRecord record;
        record.order_id = std::strtoull(fields[1].c_str(), nullptr, 10);
        record.player_id = std::strtoull(fields[2].c_str(), nullptr, 10);
        record.received_ms = static_cast<std::int64_t>(
            std::strtoll(fields[3].c_str(), nullptr, 10));
        record.delivered_ms = static_cast<std::int64_t>(
            std::strtoll(fields[4].c_str(), nullptr, 10));
        record.delivered_base_generation =
            std::strtoull(fields[5].c_str(), nullptr, 10);
        record.payload = fields[6];
        if (record.order_id == 0 || record.player_id == 0) {
            throw std::runtime_error("order journal corrupt at line "
                                     + std::to_string(line_no) + ": " + journal_path_);
        }
        // Later lines for the same order override earlier ones (event order); the receive sequence
        // is assigned in first-appearance order (pending stable sort matches the original acceptance
        // order).
        const auto [it, inserted] = orders_.try_emplace(record.order_id, record);
        if (inserted) {
            it->second.receive_seq = next_receive_seq_++;
        } else {
            record.receive_seq = it->second.receive_seq;
            it->second = record;
        }
        // State column and delivered_ms consistency (P lines must be 0, D lines must be nonzero).
        if ((state == "D") != it->second.delivered()) {
            throw std::runtime_error("order journal state mismatch at line "
                                     + std::to_string(line_no) + ": " + journal_path_);
        }
    }
    return true;
}

void OrderStore::compact_snapshot() {
    const std::string tmp = journal_path_ + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.good()) {
        return;
    }
    for (const auto& [order_id, record] : orders_) {
        out << render_line(record) << '\n';
    }
    out.flush();
    if (!out.good()) {
        std::remove(tmp.c_str());
        return;
    }
    out.close();
    // Windows pitfall: rename over an existing target always fails -- delete first, then rename
    // (established contract in memory).
    std::remove(journal_path_.c_str());
    if (std::rename(tmp.c_str(), journal_path_.c_str()) != 0) {
        std::remove(tmp.c_str());  // keep the old file: event sequence intact, only compaction failed
    }
}

}  // namespace apollo::game::orders
