#pragma once

#include "player_store/config.hpp"
#include "player_store/storage.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <deque>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace player_store {

using PlayerID = uint64_t;

// Simulated position/runtime fields (L92 split): owned by the simulation domain, they stage
// the last position alongside the profile — not long-term progress, and outside the write-gen
// semantics; future gameplay snapshot projections (read-only, World side) exclude this section.
// JSON still uses flat x/y/z keys: legacy profiles stay readable and the cross-process wire is
// unchanged.
struct PlayerRuntimeState {
    float x = 0;
    float y = 0;
    float z = 0;
};

// Player data (L92: long-term fields and simulated position/runtime fields are typed apart,
// with the position inside the runtime substructure)
struct PlayerData {
    // ——— Long-term fields: gameplay progress persisted in the profile (write authority in the Base domain) ———
    PlayerID playerId;
    std::string username;
    int level = 1;
    int64_t exp = 0;
    int hp = 100;
    int maxHp = 100;
    int mp = 50;
    int maxMp = 50;
    // Writer-held write generation (persisted with the profile; the database checks monotonicity
    // and rejects stale writes); 0 = no version
    std::uint64_t writeGen = 0;
    // Home zone (L118 home_zone business wiring): the anchor's home_zone is persisted with the
    // profile — flush writes it back from the anchor, activation seeds it from the profile, so
    // the home zone survives restarts/domain switches; 0 = unassigned
    std::uint32_t homeZoneId = 0;
    // Settled-id dedup ring (L132 settlement idempotency): the anchor's settled_ids are persisted
    // with the profile — the same persistence unit as exp accounting (one atomic savePlayer
    // write), so a lost-reply replay of the same settlement id after a Base restart hits the ring
    // → accepted but not double-credited; the oldest entry is evicted at overflow (ring width =
    // retry window)
    std::vector<std::uint64_t> settledIds;

    // ——— Simulated position/runtime fields: see PlayerRuntimeState (L92 split) ———
    PlayerRuntimeState runtime;

    // Serialize to JSON
    std::string toJson() const;

    // Parse from JSON
    static PlayerData fromJson(const std::string& json);
};

// Database service interface
class DatabaseService : public PlayerStorage {
public:
    explicit DatabaseService(const PlayerStoreConfig& config);
    ~DatabaseService() override;

    // Initialize
    bool initialize() override;

    // Shut down
    void shutdown() override;

    // Load player data (cache → on-disk profile); returns false when absent —
    // no more bootstrapping a "player_+id" out of thin air (P1-4 close-out; numbering goes
    // through createPlayer, account domain deferred to P2)
    bool loadPlayer(PlayerID playerId, PlayerData& outData) override;

    // Save player data
    bool savePlayer(const PlayerData& data) override;

    bool listPlayers(std::vector<std::uint64_t>& ids) override;

    // Asynchronous save
    void savePlayerAsync(const PlayerData& data, std::function<void(bool)> callback);

    // Create a new player
    bool createPlayer(const PlayerData& data);

    // Delete a player
    bool deletePlayer(PlayerID playerId);

    // Look up a player
    bool queryPlayer(const std::string& username, PlayerID& outPlayerId);

    // Batch save
    void saveBatch(const std::vector<PlayerData>& players);

private:
    PlayerStoreConfig config_;

    // Connection pool
    class ConnectionPool;
    std::unique_ptr<ConnectionPool> pool_;

    // On-disk player profile path (dataDir/player_<id>.json)
    std::string playerPath(PlayerID playerId) const;

    // Full persistence (atomic tmp + rename swap)
    bool writePlayerFile(const PlayerData& data);

    // Cache
    std::unordered_map<PlayerID, PlayerData> cache_;
    std::mutex cacheMutex_;
};

// Save task
class SaveTask {
public:
    PlayerID playerId;
    PlayerData data;
    std::function<void(bool)> callback;
    int64_t createdAtMs;
    int retryCount = 0;
    std::uint64_t journalSeq = 0;  // Global sequence of the paired write-ahead segment (persisted-watermark accounting)
};

// Save queue manager
class SaveQueue {
public:
    // Persistence executor (P1-4 real path): invoked after a worker dequeues, returning the
    // persistence result; unset means always success (idle-compatible backstop)
    using Worker = std::function<bool(const PlayerData&)>;

    // maxPending = total cap of queued + in-flight (bounded queue; 0 = unbounded)
    explicit SaveQueue(int workerThreads = 4, std::size_t maxPending = 4096);
    ~SaveQueue();

    // Enqueue a save task. Sharded by playerId (playerId % slot count) — a player's tasks
    // always land on the same single-threaded execution surface, so persistence order equals
    // enqueue order and an older snapshot may never overwrite newer data (PlayerStore serializes
    // its saves); different players still run in parallel.
    // Returns false = rejected: that player already has an unpersisted in-flight task (merged
    // away), or the queue is full (queued + in-flight at capacity, backpressure refusal). The
    // caller must retain the skipped payload (dirty flag or journal); the queue never updates
    // the in-flight payload.
    bool enqueue(const SaveTask& task);

    // Install the persistence executor (call before start)
    void set_worker(Worker worker);

    // Start
    void start();

    // Stop
    void stop();

    // Query queue size
    size_t size() const;

    // Whether the player has unpersisted tasks (queued or in-flight) — freeze/adopt write-order
    // close-out waits on this
    bool has_pending_or_inflight(PlayerID playerId) const;

    // Whether the worker face is still serving (the drain-sink direct-write routing criterion
    // after stop)
    bool is_running() const { return running_.load(); }

private:
    // Single-slot consumer: only drains its own slot (playerId hash) — strictly serial per player
    void workerLoop(std::size_t slot);

    Worker worker_;
    std::vector<std::thread> workers_;
    std::vector<std::deque<SaveTask>> slots_;
    std::vector<std::size_t> inflight_;  // Number of tasks executing inside the slot (merge decision)
    std::size_t pendingTotal_ = 0;       // Total queued + in-flight (bounded check, maintained under the same lock as slots_/inflight_)
    std::size_t maxPending_;             // Capacity cap (0 = unbounded)
    std::unordered_set<PlayerID> pendingPlayers_;
    mutable std::mutex queueMutex_;
    std::condition_variable queueCV_;
    std::atomic<bool> running_{false};
};

} // namespace player_store
