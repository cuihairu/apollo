#include "player_store/database_service.hpp"
#include "apollo/core/log/log_manager.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace player_store {

namespace fs = std::filesystem;

//==============================================================================
// PlayerData serialization (P1-4: fromJson/toJson symmetric on every field; the definition moved here from
// base_server.cpp - PlayerData is declared in the database_service.hpp matching this file)
//==============================================================================

// L69 profile-face fix: the old implementation wrote strings unescaped - special-character usernames produced ambiguous
// profiles, and fragments containing "exp": could even poison field parsing (stof/stoi threw and blew up the reader).
// Switched to nlohmann: serialization truly escapes, deserialization is typed and tolerant (missing field = struct
// default, unknown field ignored); invalid JSON throws and the calling face backstops it (loadPlayer fails honestly,
// journal dirty entries are kept, no silent default profile).
std::string PlayerData::toJson() const {
    nlohmann::json j;
    j["playerId"] = playerId;
    j["username"] = username;
    j["level"] = level;
    j["exp"] = exp;
    j["hp"] = hp;
    j["maxHp"] = maxHp;
    j["mp"] = mp;
    j["maxMp"] = maxMp;
    j["x"] = runtime.x;
    j["y"] = runtime.y;
    j["z"] = runtime.z;
    j["writeGen"] = writeGen;
    j["homeZoneId"] = homeZoneId;
    j["settledIds"] = settledIds;  // settled dedup ring (L132; an empty ring is written as an empty array)
    return j.dump();
}

PlayerData PlayerData::fromJson(const std::string& json) {
    PlayerData data;
    const auto j = nlohmann::json::parse(json);
    data.playerId = static_cast<PlayerID>(j.value("playerId", std::int64_t(0)));
    data.username = j.value("username", std::string());
    data.level = j.value("level", data.level);
    data.exp = j.value("exp", data.exp);
    data.hp = j.value("hp", data.hp);
    data.maxHp = j.value("maxHp", data.maxHp);
    data.mp = j.value("mp", data.mp);
    data.maxMp = j.value("maxMp", data.maxMp);
    data.runtime.x = j.value("x", data.runtime.x);
    data.runtime.y = j.value("y", data.runtime.y);
    data.runtime.z = j.value("z", data.runtime.z);
    data.writeGen = j.value("writeGen", std::uint64_t(0));
    data.homeZoneId = j.value("homeZoneId", std::uint32_t(0));
    if (j.contains("settledIds") && j["settledIds"].is_array()) {
        for (const auto& v : j["settledIds"]) {
            data.settledIds.push_back(v.get<std::uint64_t>());
        }
    }
    return data;
}


class DatabaseService::ConnectionPool {
public:
    explicit ConnectionPool(const PlayerStoreConfig& config)
        : config_(config) {
    }

private:
    PlayerStoreConfig config_;
};

DatabaseService::DatabaseService(const PlayerStoreConfig& config)
    : config_(config)
    , pool_(std::make_unique<ConnectionPool>(config)) {
}

DatabaseService::~DatabaseService() = default;

bool DatabaseService::initialize() {
    std::error_code ec;
    fs::create_directories(config_.dataDir, ec);
    if (ec) {
        apollo::core::log::global_log_manager()
            .createLogger("database_service")
            ->error(std::string("create data dir failed: ") + config_.dataDir
                    + " (" + ec.message() + ")");
        return false;
    }
    return true;
}

void DatabaseService::shutdown() {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    cache_.clear();
}

std::string DatabaseService::playerPath(PlayerID playerId) const {
    std::ostringstream os;
    os << config_.dataDir << "/player_" << playerId << ".json";
    return os.str();
}

bool DatabaseService::writePlayerFile(const PlayerData& data) {
    const std::string path = playerPath(data.playerId);
    const std::string tmp = path + ".tmp";

    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            return false;
        }
        out << data.toJson();
        out.flush();
        if (!out) {
            return false;
        }
    }

    // atomic replace: a crash never leaves half a file
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code ignore;
        fs::remove(tmp, ignore);
        return false;
    }
    return true;
}

bool DatabaseService::loadPlayer(PlayerID playerId, PlayerData& outData) {
    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        const auto it = cache_.find(playerId);
        if (it != cache_.end()) {
            outData = it->second;
            return true;
        }
    }

    // profile on disk (P1-4 real-path load side); missing = failure - no more fabricating a bootstrap profile
    std::ifstream in(playerPath(playerId));
    if (!in) {
        return false;
    }
    std::ostringstream os;
    os << in.rdbuf();
    if (os.str().empty()) {
        return false;
    }

    PlayerData data;
    try {
        data = PlayerData::fromJson(os.str());
    } catch (const std::exception&) {
        return false;  // garbage/corrupt profiles fail honestly, no silent default profile
    }
    data.playerId = playerId;  // the path is authoritative, guarding against a missing payload

    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        cache_[playerId] = data;
    }
    outData = data;
    return true;
}

bool DatabaseService::savePlayer(const PlayerData& data) {
    if (!writePlayerFile(data)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(cacheMutex_);
    cache_[data.playerId] = data;
    return true;
}

void DatabaseService::savePlayerAsync(const PlayerData& data, std::function<void(bool)> callback) {
    const bool success = savePlayer(data);
    if (callback) {
        callback(success);
    }
}

bool DatabaseService::createPlayer(const PlayerData& data) {
    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        if (!cache_.emplace(data.playerId, data).second) {
            return false;
        }
    }
    if (!writePlayerFile(data)) {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        cache_.erase(data.playerId);
        return false;
    }
    return true;
}

bool DatabaseService::deletePlayer(PlayerID playerId) {
    {
        std::lock_guard<std::mutex> lock(cacheMutex_);
        if (cache_.erase(playerId) == 0) {
            return false;
        }
    }
    std::error_code ec;
    fs::remove(playerPath(playerId), ec);
    return true;
}

bool DatabaseService::queryPlayer(const std::string& username, PlayerID& outPlayerId) {
    std::lock_guard<std::mutex> lock(cacheMutex_);

    for (const auto& [player_id, player] : cache_) {
        if (player.username == username) {
            outPlayerId = player_id;
            return true;
        }
    }

    return false;
}

bool DatabaseService::listPlayers(std::vector<std::uint64_t>& ids) {
    ids.clear();
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(config_.dataDir, ec)) {
        const auto name = entry.path().filename().string();
        if (name.rfind("player_", 0) != 0 || name.size() <= 12 ||
            name.substr(name.size() - 5) != ".json") continue;
        const auto id = name.substr(7, name.size() - 12);
        if (id.find_first_not_of("0123456789") != std::string::npos) continue;
        try { ids.push_back(std::stoull(id)); } catch (const std::exception&) {}
    }
    return !ec;
}

void DatabaseService::saveBatch(const std::vector<PlayerData>& players) {
    for (const auto& player : players) {
        savePlayer(player);
    }
}

SaveQueue::SaveQueue(int workerThreads, std::size_t maxPending)
    : workers_(static_cast<std::size_t>(workerThreads))
    , maxPending_(maxPending) {
    // one slot per thread: tasks for the same player are pinned to a slot by playerId, so within a slot it is single-threaded =
    const std::size_t slotCount = workers_.empty() ? 1u : workers_.size();
    slots_.assign(slotCount, {});
    inflight_.assign(slotCount, 0u);
}

SaveQueue::~SaveQueue() {
    stop();
}

bool SaveQueue::enqueue(const SaveTask& task) {
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (slots_.empty()) {
            return false;
        }
        const std::size_t slot = task.playerId % slots_.size();
        // the player already has an unpersisted task (queued or in flight): merge-skip. An in-flight task + a new task
        // writing the same profile in parallel = a breach where a stale snapshot overwrites newer data; the skipped one keeps its dirty bit for the next round
        if (!pendingPlayers_.insert(task.playerId).second) {
            return false;
        }
        // bounded queue: when queued + in flight reaches the cap, refuse admission (backpressure). The payload already has a
        // journal segment (write-ahead), so rejection loses no data - drain replays it, or the next flush picks it up
        if (maxPending_ != 0 && pendingTotal_ >= maxPending_) {
            pendingPlayers_.erase(task.playerId);
            return false;
        }
        slots_[slot].push_back(task);
        ++pendingTotal_;
    }
    queueCV_.notify_all();
    return true;
}

void SaveQueue::set_worker(Worker worker) {
    worker_ = std::move(worker);
}

void SaveQueue::start() {
    if (running_.exchange(true)) {
        return;
    }

    for (std::size_t slot = 0; slot < workers_.size(); ++slot) {
        workers_[slot] = std::thread(&SaveQueue::workerLoop, this, slot);
    }
}

void SaveQueue::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    queueCV_.notify_all();
    for (auto& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
}

size_t SaveQueue::size() const {
    std::lock_guard<std::mutex> lock(queueMutex_);
    std::size_t total = 0;
    for (const auto& slot : slots_) {
        total += slot.size();
    }
    return total;
}

bool SaveQueue::has_pending_or_inflight(PlayerID playerId) const {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (slots_.empty()) {
        return false;
    }
    return pendingPlayers_.count(playerId) != 0;
}

void SaveQueue::workerLoop(std::size_t slot) {
    while (true) {
        SaveTask task;

        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCV_.wait_for(lock, std::chrono::milliseconds(100), [this, slot] {
                return !running_ || !slots_[slot].empty();
            });

            if (!running_ && slots_[slot].empty()) {
                return;
            }

            if (slots_[slot].empty()) {
                continue;
            }

            task = std::move(slots_[slot].front());
            slots_[slot].pop_front();
            ++inflight_[slot];  // dequeue -> in flight: the reservation stays (pendingTotal_ counts queued + in flight, released only on completion)
        }

        // P1-4 real-path persistence branch: with no worker set, treat as success (idle-compatible)
        const bool ok = worker_ ? worker_(task.data) : true;
        if (task.callback) {
            task.callback(ok);
        }

        // after clearing in-flight, release the next task for the same player (leave the critical section to persist, then re-enter it
        // to release the slot and wake others waiting on that slot)
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            --inflight_[slot];
            --pendingTotal_;  // persistence complete, release the capacity reservation
            pendingPlayers_.erase(task.playerId);
        }
        queueCV_.notify_all();
    }
}

} // namespace player_store
