#include "apollo/game/orders/order_fulfillment.hpp"

#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace apollo::game::orders {

OrderFulfillment::OrderFulfillment(OrderStore& store,
                                   std::string credential_journal_path,
                                   BaseResolver authority_view)
    : store_(store),
      journal_path_(std::move(credential_journal_path)),
      authority_view_(std::move(authority_view)) {}

bool OrderFulfillment::open(RewardApply apply) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (opened_) {
        return true;
    }
    credentials_.clear();
    applied_.clear();
    replay_apply_failures_ = 0;
    apply_ = std::move(apply);
    if (!replay(apply_)) {
        return false;
    }
    out_.open(journal_path_, std::ios::app | std::ios::binary);
    opened_ = out_.good();
    return opened_;
}

OrderFulfillment::Result OrderFulfillment::fulfill(std::uint64_t order_id,
                                                   const BaseEndpoint& via,
                                                   std::int64_t now_ms) {
    // Check ①: acceptance ledger (never fulfill an unaccepted order id).
    const OrderRecord* found = store_.find(order_id);
    if (found == nullptr) {
        return {false, false, true, "unknown order"};
    }
    const OrderRecord record = *found;  // copy: do not hold the OrderStore lock across this class's
                                        // critical section
    // Check ②: payload line-format double guard.
    if (record.player_id == 0 || record.payload.empty() ||
        record.payload.find('\n') != std::string::npos ||
        record.payload.find('|') != std::string::npos) {
        return {false, false, true, "invalid order payload"};
    }
    // Check ③: unique Base write authority (orders look up the current owner by the stable player
    // identity; fulfillment requires the same address and same generation).
    std::optional<BaseEndpoint> current;
    if (authority_view_) {
        current = authority_view_(record.player_id);
    }
    if (!current) {
        return {false, false, true, "no write authority"};
    }
    if (current->generation != via.generation || current->address != via.address) {
        return {false, false, true, "stale write authority"};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!opened_) {
        return {false, false, true, "not opened"};
    }
    // Credential idempotency: a hit short-circuits (duplicate notification / lost ack / resend
    // never awards twice).
    const auto it = credentials_.find(order_id);
    if (it != credentials_.end()) {
        if (applied_.count(order_id) != 0) {
            return {true, true, false, ""};
        }
        // Recorded in this process but apply did not land (an earlier exception): apply once more.
        if (!apply_) {
            return {false, false, true, "no reward executor"};
        }
        try {
            apply_(to_record(it->second));
            applied_.insert(order_id);
        } catch (...) {
            return {false, false, true, "apply failed"};
        }
        return {true, true, false, ""};
    }
    // Atomic commit: first append the credential (write-ahead), then apply (the crash window is
    // made up by replay at open).
    if (!apply_) {
        return {false, false, true, "no reward executor"};
    }
    CredentialRecord credential;
    credential.order_id = record.order_id;
    credential.player_id = record.player_id;
    credential.base_generation = via.generation;
    credential.fulfilled_ms = now_ms;
    credential.payload = record.payload;
    if (!append_line(render_line(credential))) {
        return {false, false, true, "credential write failed"};  // do not claim fulfillment
    }
    credentials_.emplace(order_id, credential);
    try {
        apply_(record);
        applied_.insert(order_id);
    } catch (...) {
        return {false, false, true, "apply failed"};  // credential kept, resend applies once more
    }
    return {true, false, false, ""};
}

bool OrderFulfillment::has_credential(std::uint64_t order_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return credentials_.count(order_id) != 0;
}

std::size_t OrderFulfillment::credential_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return credentials_.size();
}

std::size_t OrderFulfillment::replay_apply_failures() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return replay_apply_failures_;
}

OrderRecord OrderFulfillment::to_record(const CredentialRecord& credential) {
    // The credential ledger carries the minimum replay payload: the receive sequence/received time
    // live in the OrderStore ledger, not forged here.
    OrderRecord record;
    record.order_id = credential.order_id;
    record.player_id = credential.player_id;
    record.payload = credential.payload;
    record.delivered_ms = credential.fulfilled_ms;
    record.delivered_base_generation = credential.base_generation;
    return record;
}

std::string OrderFulfillment::render_line(const CredentialRecord& credential) const {
    std::string line = std::to_string(credential.order_id);
    line += '|';
    line += std::to_string(credential.player_id);
    line += '|';
    line += std::to_string(credential.base_generation);
    line += '|';
    line += std::to_string(credential.fulfilled_ms);
    line += '|';
    line += credential.payload;  // accept has already guaranteed no '|'/'\n'
    return line;
}

bool OrderFulfillment::append_line(const std::string& line) {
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
        out_.close();  // next-tick append reopens and self-heals
        return false;
    }
    return true;
}

bool OrderFulfillment::replay(RewardApply& apply) {
    std::ifstream in(journal_path_, std::ios::binary);
    if (!in.good()) {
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
        // Split into 5 fields (exactly 4 separators; payload holds the remainder).
        std::vector<std::string> fields;
        fields.reserve(5);
        std::size_t begin = 0;
        for (int i = 0; i < 4; ++i) {
            const std::size_t sep = line.find('|', begin);
            if (sep == std::string::npos) {
                throw std::runtime_error("credential journal corrupt at line "
                                         + std::to_string(line_no) + ": " + journal_path_);
            }
            fields.emplace_back(line.substr(begin, sep - begin));
            begin = sep + 1;
        }
        fields.emplace_back(line.substr(begin));
        CredentialRecord credential;
        credential.order_id = std::strtoull(fields[0].c_str(), nullptr, 10);
        credential.player_id = std::strtoull(fields[1].c_str(), nullptr, 10);
        credential.base_generation = std::strtoull(fields[2].c_str(), nullptr, 10);
        credential.fulfilled_ms =
            static_cast<std::int64_t>(std::strtoll(fields[3].c_str(), nullptr, 10));
        credential.payload = fields[4];
        if (credential.order_id == 0 || credential.player_id == 0 ||
            credential.base_generation == 0) {
            throw std::runtime_error("credential journal corrupt at line "
                                     + std::to_string(line_no) + ": " + journal_path_);
        }
        const auto [it, inserted] = credentials_.try_emplace(credential.order_id, credential);
        if (!inserted) {
            continue;  // later lines for the same order ignored: credential is unique (first one
                       // stands)
        }
        // Replay apply: make up the crash window (recorded but not landed). apply is reentrant
        // (idempotency anchor = credential).
        if (apply) {
            try {
                apply(to_record(credential));
                applied_.insert(credential.order_id);
            } catch (...) {
                ++replay_apply_failures_;  // credential still present: the next fulfill hit applies it
            }
        }
    }
    return true;
}

}  // namespace apollo::game::orders
