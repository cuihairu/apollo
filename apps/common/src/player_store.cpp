#include "player_store/player_store.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/migration_puller.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store_detail.hpp"
#include "apollo/core/log/log_manager.h"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "apollo/protocol/messages.hpp"
#include "apollo/protocol/codec.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace player_store {

namespace store_detail {

// Single definition of the library-side log outlet (shared by the player_store split units - declared in the detail header;
// cat=base_server (§5.1 cat= lookup key; main program already wired to the file face))
apollo::core::log::Logger& blog() {
    return *apollo::core::log::global_log_manager().createLogger("base_server");
}
} // namespace store_detail

namespace {

// Library-side log outlet (single definition in detail, forwarded by this unit - defined in player_store.cpp)
apollo::core::log::Logger& blog() {
    return store_detail::blog();
}

} // namespace

//==============================================================================
// PlayerStore implementation
//==============================================================================

PlayerStore::PlayerStore(const PlayerStoreConfig& config,
                         std::unique_ptr<PlayerStorage> storage)
    : config_(config)
    , database_(storage ? std::move(storage) : std::make_unique<DatabaseService>(config))
    , saveQueue_(std::make_unique<SaveQueue>(config_.workerThreads, config_.saveQueueCapacity))
    , avatarManager_(std::make_shared<apollo::game::base::AvatarManager>())
    , sessionLocator_(std::make_shared<apollo::game::session::SessionLocator>())
    , journal_(database_->ownsJournal() ? nullptr :
          std::make_unique<apollo::data::journal::PersistJournal>(config_.journalPath)) {
    // P1-4 real path: SaveQueue dequeue -> DatabaseService persistence (workerLoop
    // previously only called callback(true) without writing to any medium)
    saveQueue_->set_worker([this](const PlayerData& data) {
        return database_->savePlayer(data);
    });
}

std::uint64_t PlayerStore::nextWriteGen(PlayerID playerId,
                                        const std::uint64_t* seed_hint) {
    auto it = writeGens_.find(playerId);
    if (it != writeGens_.end()) {
        return ++it->second;
    }
    // Missing-ledger seeding: when the caller already holds the source of truth (adopt snapshot / first-load baseline), take the larger value; if needed, do one extra
    // profile read - taking over from an old process leaves no local ledger, and a late marker value is necessarily <= the database floor and gets rejected
    std::uint64_t seed = seed_hint != nullptr ? *seed_hint : 0;
    PlayerData landed{};
    if (database_->loadPlayer(playerId, landed)) {
        seed = std::max(seed, landed.writeGen);
    }
    return ++writeGens_.emplace(playerId, seed).first->second;
}

void PlayerStore::refundWriteGen(PlayerID playerId, std::uint64_t used) {
    // Called with storeMutex_ held (as in nextWriteGen): refund only the generation consumed by this call - if the ledger has
    // already been advanced by a later success, leave it alone (concurrency is closed out at the serialization point; this guard is defense in depth)
    auto it = writeGens_.find(playerId);
    if (it != writeGens_.end() && it->second == used) {
        --it->second;
    }
}

std::uint64_t PlayerStore::appendJournal(const PlayerData& data) {
    if (!journal_) return 0; // Remote database owns its journal and write ordering.
    // write-ahead: journal first (recovery position), then persist the profile asynchronously via SaveQueue;
    // return the segment global sequence for landed-watermark accounting (SaveTask::journalSeq)
    return journal_->append(std::to_string(data.playerId), data.toJson(),
                            getCurrentTimeMs());
}

std::size_t PlayerStore::drainJournal() {
    if (!journal_) return 0;
    // journal consumer side (P1-5): dequeue a fixed quota and push journaled payloads into profiles;
    // payloads are full snapshots, so replay is idempotent. Persistence always goes through the same-player SaveQueue slot (the
    // same serialization point as flush/RPC; writing directly would race in-flight queue tasks on the same profile); when the queue
    // is stopped (shutdown catch-up face), switch to synchronous direct writes - all producers are stopped at this point, so single-thread safe.
    // if enqueue is rejected because that player slot is busy: push the entry back to the journal head and retry next round (write order
    // is preserved: first enqueued in a slot persists first)
    return journal_->drain(
        [this](const apollo::data::journal::JournalEntry& e) {
            PlayerData data;
            try {
                data = PlayerData::fromJson(e.payload);
                data.playerId = static_cast<PlayerID>(std::stoull(e.key));
            } catch (const std::exception&) {
                return false;  // keep the dirty entry for manual investigation
            }
            std::lock_guard<std::mutex> lock(storeMutex_);
            // read-only-state player (migration has handed off write rights / adopt drain window): the profile is not written by this domain queue
            // (no-double-write invariant; the freeze/adopt segment already closed out via synchronous direct writes, so just consume the entry)
            if (const auto avatar = avatarManager_->find(data.playerId);
                avatar &&
                avatar->state() == apollo::game::base::AvatarState::Transferring) {
                return true;
            }
            // pre-adopt entry from the old domain (seq < watermark): consume without persisting - the adopt direct write is already the final value
            if (const auto wm = adoptWatermarks_.find(data.playerId);
                wm != adoptWatermarks_.end() && e.sequence < wm->second) {
                return true;
            }
            // landed watermark: an entry payload <= what is already persisted = stale snapshot - consuming it must not write back backwards;
            // > watermark = the only payload carrier for a merge-skipped task; persist via the queue (journalSeq
            // is accounted on the task; once persisted, same-sequence entries naturally give way)
            if (const auto it = landedSeqs_.find(data.playerId);
                it != landedSeqs_.end() && e.sequence <= it->second) {
                return true;
            }
            if (saveQueue_->is_running()) {
                SaveTask task;
                task.playerId = data.playerId;
                task.data = std::move(data);
                task.journalSeq = e.sequence;
                task.createdAtMs = getCurrentTimeMs();
                return saveQueue_->enqueue(task);
            }
            return database_->savePlayer(data);
        },
        static_cast<std::size_t>(config_.journalDrainQuota));
}

PlayerStore::~PlayerStore() {
    stop();
}

void PlayerStore::start() {
    if (running_) return;
    // one-way shutdown flag (G-3): after stop this instance no longer serves - restart semantics belong to a process restart,
    // preventing a silent fall back into maintenance-mode acceptance after a reset
    if (shuttingDown_) {
        throw std::runtime_error("PlayerStore cannot restart after stop (process restart instead)");
    }

    // initialize the database
    if (!database_->initialize()) {
        throw std::runtime_error("Failed to initialize database");
    }

    // startup sequence restore->admission->ready (P1-5, lifecycle §3): journal
    // replay restores unlanded positions -> admission check (data plane serviceable) -> RPC opens only at Ready
    if (journal_ && !journal_->open()) {
        throw std::runtime_error("Failed to open storage journal");
    }
    recovery_ = std::make_unique<apollo::game::base::RecoveryCoordinator>(
        "base-app",
        [this]() -> std::size_t {
            if (!journal_) return 0;
            return journal_->replay([this](const apollo::data::journal::JournalEntry& e) {
                PlayerData data;
                try {
                    data = PlayerData::fromJson(e.payload);
                    data.playerId = static_cast<PlayerID>(std::stoull(e.key));
                } catch (const std::exception&) {
                    return false;
                }
                return database_->savePlayer(data);
            });
        },
        [this]() {
            // Avatar restoration (profile exists, no session; Offline awaiting login) + data-plane admission
            std::vector<PlayerID> ids;
            if (!database_->listPlayers(ids)) return false;
            const auto restored =
                apollo::game::base::restore_avatars(*avatarManager_, ids);
            blog().info("Avatar restore: " + std::to_string(restored)
                        + " avatars offline-resumed");
            // restore-anchor seeding (real reward persistence): flush collection treats the Avatar as the exp source of truth -
            // an unseeded restored anchor would overwrite the profile exp with zero on its first flush
            for (const auto id : ids) {
                PlayerData profile;
                if (!database_->loadPlayer(id, profile)) continue;
                if (auto avatar = avatarManager_->find(id)) {
                    avatar->add_progress(
                        apollo::game::base::AvatarRewardSink::kExpKey,
                        profile.exp);
                    // home-zone read-back seeding (L118): restored anchors recover it from the profile under the same exp contract
                    // (profile = flush write-back source of truth; the migration/adopt path is persisted explicitly by adoptPlayer)
                    if (profile.homeZoneId != 0) {
                        avatar->set_home_zone_id(profile.homeZoneId);
                    }
                    // settled-ring read-back seeding (L132 settlement idempotence): a replay after a lost receipt hits the ring
                    // -> acceptance does not double-count (the ring and exp are one persistence unit)
                    if (!profile.settledIds.empty()) {
                        avatar->restore_settled(profile.settledIds);
                    }
                    avatar->clear_dirty();
                }
            }
            return true;
        });
    if (!recovery_->run() || !recovery_->ready()) {
        throw std::runtime_error(std::string("Recovery failed at phase: ") +
                                 apollo::game::base::to_string(recovery_->phase()));
    }

    // start the save queue
    saveQueue_->start();

    running_ = true;

    // M1 base acceptance face (P4-4 batch ③): nonzero m1Port = link M1 face (dispatchRequest
    // passes straight through - nng REP was retired in batch ⑤ [stub transport dead face]); assembly failure degrades gracefully (warn + do not block
    // startup, RPC face absent).
    if (config_.m1Enabled || config_.m1Port != 0) {
        PlayerStoreLinkServerConfig m1Config;
        m1Config.host = config_.host;
        m1Config.port = config_.m1Port;
        m1Config.route_json = config_.m1RouteJson;
        m1Config.self_name = config_.m1SelfName;
        m1Config.endpoint_name = config_.m1EndpointName;
        m1Server_ = makePlayerStoreLinkServer(
            std::move(m1Config), [this](const std::uint8_t* frame, std::size_t size) {
                try {
                    return dispatchRequest(std::vector<std::uint8_t>(frame, frame + size));
                } catch (const std::exception&) {
                    protocol::ErrorMessage error{};
                    error.code = 1;
                    error.message = "Base request rejected";
                    return protocol::MessageCodec::encode(error);
                }
            });
        if (m1Server_->start()) {
            blog().info("M1 base face listening on " + config_.host + ":"
                        + std::to_string(m1Server_->listenPort()));
        } else {
            blog().warning("M1 base face degraded: route table unavailable ("
                           + config_.m1RouteJson + "), rpc face stays off");
            m1Server_.reset();
        }
    }

    // start the auto-save thread
    autoSaveThread_ = std::thread(&PlayerStore::autoSaveLoop, this);

    blog().info("Base storage ready; M1 port=" + std::to_string(m1_listen_port()));
}

void PlayerStore::stop() {
    // idempotence gate (G-3): the signal handler and destructor may each call once - CAS ensures the five phases
    // run only once (previously a second call repeated the flush and doubly shut down the database)
    bool expected = false;
    if (!shuttingDown_.compare_exchange_strong(expected, true)) {
        return;
    }

    // ① stop accepting new requests (§10.2-①): the maintenance flag is set (dispatchRequest reports maintenance),
    // wind down the M1 face (pump thread stops driving + listener torn down; same-beat semantics as the net disconnection in §10.2-④).
    running_ = false;
    if (m1Server_) {
        m1Server_->stop();
        m1Server_.reset();
    }

    // ② put the final round of changes into the journal (§10.2-②): stop the auto-save producer first (previously
    // join came after the queue drain - a race where the producer could still enqueue after the drain),
    // then fully flush dirty anchors (flush journals before enqueueing, write-ahead semantics)
    if (autoSaveThread_.joinable()) {
        autoSaveThread_.join();
    }
    flushDirtyAvatars("shutdown_flush");

    // ③ catch up the persistence chain (§10.2-③): fully drain the queue (SaveQueue::stop workers
    // exit only when the queue is empty) -> loop-drain the journal until pending==0, with a timeout cap - on timeout
    // warn and continue (log integrity takes priority over shutdown speed: leftover entries await replay at restart, which is idempotent)
    saveQueue_->stop();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.shutdownFlushTimeoutMs);
    while ((journal_ ? journal_->pending() : 0) > 0) {
        const std::size_t applied = drainJournal();
        if ((journal_ ? journal_->pending() : 0) == 0) {
            break;
        }
        if (applied == 0) {
            // zero progress within the quota: sink rejected (dirty entry) - warn and let through after the timeout check
            if (std::chrono::steady_clock::now() >= deadline) {
                blog().error("journal drain timeout, " + std::to_string((journal_ ? journal_->pending() : 0))
                             + " entries left for restart replay");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    // ⑤ stop modules in reverse dependency order (§10.2-⑤): storage, the innermost layer, closes last
    database_->shutdown();
    blog().info("Base server stopped (journal pending: "
                + std::to_string((journal_ ? journal_->pending() : 0)) + ")");
}

void PlayerStore::autoSaveLoop() {
    while (running_) {
        // sliced sleep (G-3): running_ flipping to false becomes observable within at most one slice - shutdown
        // join does not consume a whole autoSaveIntervalMs (§10.2 shutdown-latency backstop; previously one full
        // sleep could hang SIGTERM shutdown for up to one save period)
        int waited = 0;
        while (running_ && waited < config_.autoSaveIntervalMs) {
            const int slice = config_.autoSaveIntervalMs - waited < 50
                                  ? config_.autoSaveIntervalMs - waited
                                  : 50;
            std::this_thread::sleep_for(std::chrono::milliseconds(slice));
            waited += slice;
        }

        // auto-save (P0-4 "Saving really persists"): send dirty anchors into the save queue (the six-state
        // Disconnected/Saving states are maintained by flush and callbacks), no longer just logging.
        flushDirtyAvatars("auto_save");

        // journal consumer side (P1-5): dequeue a fixed quota into profiles (attribute-sync §8.2
        // fixed ratio per tick, bounded queue)
        drainJournal();
    }
}

std::size_t PlayerStore::flushDirtyAvatars(const char* reason) {
    // single critical section (serialization batch): state check, baseline read, exp collection, journaling and enqueueing are atomic
    // - the baseline is read under the lock (DatabaseService cache refreshes on every save; a cache hit
    // is taken immediately, no disk I/O while holding the lock; activation already loaded the cache), in-lock baseline + in-lock enqueue
    // eliminate the stale window where an RPC task completes between the baseline read and the enqueue and old fields overwrite the new persisted data.
    // Anchor creation always goes through activatePlayer (first load), so the cache always hits here.
    std::lock_guard<std::mutex> lock(storeMutex_);
    std::size_t flushed = 0;
    for (auto& avatar : avatarManager_->snapshot()) {
        if (!avatar || !avatar->needs_save()) {
            continue;
        }
        // skip anchors mid-migration (P0-2 path 2 ① Transferring = read-only state): write rights have been handed
        // to the new process, so the old process no longer persists (no-double-write invariant, §9.2)
        if (avatar->state() == apollo::game::base::AvatarState::Transferring) {
            continue;
        }

        SaveTask task;
        task.playerId = avatar->player_id();
        // payload is based on the current profile (once P1-4 makes persistence real, a default-value payload would wipe the profile):
        // skip when there is no profile - do not fabricate one (the bootstrap boogeyman is gone).
        if (!database_->loadPlayer(task.playerId, task.data)) {
            blog().warning("Flush skipped for player " + std::to_string(task.playerId)
                            + " (no profile) (" + reason + ")");
            continue;
        }
        // exp is collected from Avatar long-term state (real reward persistence): rewards landing on the anchor are the source of truth,
        // flush overwrites on write-back - no longer just rewriting the old profile and losing increments (seeding: see activatePlayer/
        // startup restore/adoptPlayer).
        task.data.exp = avatar->progress(
            apollo::game::base::AvatarRewardSink::kExpKey);
        // home-zone write-back (L118): the anchor home_zone is the source of truth and persists with the profile - after restart/
        // or domain change, read-back seeding does not lose it (unassigned on the normal login path it stays 0, still written without rollback)
        task.data.homeZoneId = avatar->home_zone_id();
        // settled-ring write-back (L132 settlement idempotence): the anchor ring is the source of truth, persisted together with exp
        // (one persistence unit - exp written without the ring cannot occur; a retry hit does not double-count)
        task.data.settledIds.assign(avatar->settled_ids().begin(),
                                    avatar->settled_ids().end());
        if (database_->ownsJournal()) {
            // writer owns its generation (L64 Base half; database half checks monotonicity) - the baseline is the current profile,
            // serving as the seed source when the ledger is missing; no extra read
            task.data.writeGen = nextWriteGen(task.playerId, &task.data.writeGen);
            if (database_->savePlayer(task.data)) {
                avatar->clear_dirty();
                ++flushed;
            } else {
                // rejection does not burn a generation (L120): retries reuse the same one, and the floor rejects forever - a late write
                // must not catch up with or cross the floor via retries; the dirty bit is left for the next round
                refundWriteGen(task.playerId, task.data.writeGen);
            }
            continue;
        }
        task.createdAtMs = getCurrentTimeMs();

        // set Saving before journaling/enqueueing (only then can worker finalize write back to Saving;
        // setting it afterwards races with fast completion and can strand the anchor in Saving)
        const auto prev = avatar->state();
        avatar->set_state(apollo::game::base::AvatarState::Saving);
        // write-ahead (P1-5): as in handleDbSaveRequest - when a merge is rejected, the payload
        // is carried by the journal segment (next drain persists it via the queue) and the anchor stays dirty
        task.journalSeq = appendJournal(task.data);
        task.callback = [this, playerId = task.playerId,
                         seq = task.journalSeq](bool success) {
            finalizeSave(playerId, success, seq);
        };
        if (!saveQueue_->enqueue(task)) {
            avatar->set_state(prev);  // in-flight for the same player: merge skipped, picked up next round
            continue;
        }
        ++flushed;
        blog().info("Flush queued for player " + std::to_string(task.playerId)
                    + " (" + reason + ")");
    }
    return flushed;
}

int64_t PlayerStore::getCurrentTimeMs() const {
    auto now = std::chrono::steady_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

std::shared_ptr<apollo::game::base::Avatar> PlayerStore::activateAvatar(PlayerID playerId) {
    auto avatar = avatarManager_->activate(playerId);
    if (!avatar) {
        return nullptr;
    }

    if (avatar->state() == apollo::game::base::AvatarState::Loading) {
        avatar->set_state(apollo::game::base::AvatarState::Online);
    }

    return avatar;
}

void PlayerStore::finalizeSave(PlayerID playerId, bool success, std::uint64_t journalSeq) {
    // serialization: the state-guard check and write-back share one critical section - interleaving atomically with the freeze/adopt read-only gate
    // must not overwrite Transferring (closing the breach in the no-double-write invariant)
    std::lock_guard<std::mutex> lock(storeMutex_);
    auto avatar = avatarManager_->find(playerId);
    if (!avatar) {
        return;
    }
    // landed-watermark accounting (advance only on success): journal replay entries with sequence <= this one have been covered by this task
    // payload (or a newer writer) - drain consumption does not persist, and stale snapshots are not written back
    if (success && journalSeq != 0) {
        auto& landed = landedSeqs_[playerId];
        if (journalSeq > landed) {
            landed = journalSeq;
        }
    }

    // state guard (P0-2 path 2 ①): while a SaveTask is in flight, migration may already have put the anchor into
    // Transferring (the race window between freeze and autoSave) - finalize must not overwrite
    // a read-only state (pushing it back to Online breaches the no-double-write invariant). Only a Saving state gets its result state written back;
    // other states only clear or mark dirty; the state is left to its owner.
    if (avatar->state() != apollo::game::base::AvatarState::Saving) {
        if (success) {
            avatar->clear_dirty();
        } else {
            avatar->mark_dirty("save_failed");
        }
        return;
    }

    if (success) {
        avatar->clear_dirty();
        avatar->set_state(apollo::game::base::AvatarState::Online);
        return;
    }

    avatar->mark_dirty("save_failed");
    avatar->set_state(apollo::game::base::AvatarState::Disconnected);
}

} // namespace player_store

