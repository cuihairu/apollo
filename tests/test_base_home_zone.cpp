// L118 home zone (home_zone_id) business semantics wiring -- closed-loop acceptance against the source of truth:
//   1. The archive is the source of truth: flush writes homeZoneId back from the anchor (a new PlayerData field),
//      and restart re-activation seeds the home zone from the archive; a legacy archive missing the key defaults to 0 = unassigned, never a phantom value;
//   2. A stale-domain homeZoneId in an RPC save payload is overwritten by the anchor's current value (same contract as the exp anti-rollback rule).
// The migration takeover path (adoptPlayer explicitly landing home_zone + snapshot echo) is already covered
// by existing cases in the migration family; not duplicated here.
// Host: standalone PlayerStore (no M1/report face), temp directory self-cleans.

#include "player_store/player_store.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

namespace fs = std::filesystem;

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")" \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

std::string make_tmp_dir(const char* tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = fs::temp_directory_path() /
               ("apollo_home_zone_" + std::string(tag) + "_" + std::to_string(now));
    fs::create_directories(dir);
    return dir.string();
}

player_store::PlayerStoreConfig make_config(const std::string& dir) {
    player_store::PlayerStoreConfig config;
    config.workerThreads = 1;
    config.autoSaveIntervalMs = 10;
    config.dataDir = dir + "/players";
    config.journalPath = dir + "/journal/persist.log";
    config.shutdownFlushTimeoutMs = 2000;
    return config;
}

bool test_home_zone_persists_across_restart() {
    const auto dir = make_tmp_dir("restart");
    const auto config = make_config(dir);

    // Legacy archive (no homeZoneId key): activation stays truthful -- anchor unassigned keeps 0
    player_store::PlayerData seed;
    seed.playerId = 1100;
    seed.username = "homezone-test";
    seed.exp = 10;
    {
        player_store::DatabaseService seeder(config);
        TEST_ASSERT(seeder.initialize(), "seed archive initialize");
        TEST_ASSERT(seeder.savePlayer(seed), "seed archive written");
    }

    // Generation one: assign home zone 7 -> flush lands on archive at shutdown
    {
        player_store::PlayerStore server(config);
        server.start();
        const auto avatar = server.activatePlayer(1100);
        TEST_ASSERT(avatar != nullptr, "avatar activated");
        TEST_ASSERT(avatar->home_zone_id() == 0,
                    "legacy archive keeps home zone unassigned");
        avatar->set_home_zone_id(7);
        server.stop();
    }
    {
        player_store::DatabaseService reloader(config);
        player_store::PlayerData loaded;
        TEST_ASSERT(reloader.initialize(), "reload initialize");
        TEST_ASSERT(reloader.loadPlayer(1100, loaded) && loaded.homeZoneId == 7,
                    "flush stamps home zone into archive");
    }

    // Generation two: restart re-seeds, and a stale RPC payload rollback is blocked by the anchor truth
    {
        player_store::PlayerStore server(config);
        server.start();
        const auto avatar = server.activatePlayer(1100);
        TEST_ASSERT(avatar != nullptr, "reactivated");
        TEST_ASSERT(avatar->home_zone_id() == 7,
                    "restart seeds home zone from archive");

        player_store::PlayerData payload;
        payload.playerId = 1100;
        payload.username = "homezone-test";
        payload.homeZoneId = 99;  // stale-domain replay value
        apollo::protocol::DbSaveRequest req;
        req.playerId = 1100;
        req.jsonData = payload.toJson();
        (void)server.dispatchRequest(
            apollo::protocol::MessageCodec::encode(req, 0));
        server.stop();
    }
    {
        player_store::DatabaseService reloader(config);
        player_store::PlayerData loaded;
        TEST_ASSERT(reloader.initialize(), "reload initialize 2");
        TEST_ASSERT(reloader.loadPlayer(1100, loaded) && loaded.homeZoneId == 7,
                    "stale payload home zone blocked by anchor truth");
    }

    std::error_code ec;
    fs::remove_all(dir, ec);
    return true;
}

} // namespace

int main() {
    struct Named {
        const char* name;
        bool (*fn)();
    };
    const Named tests[] = {
        {"home_zone_persists_across_restart", test_home_zone_persists_across_restart},
    };

    bool all = true;
    for (const auto& t : tests) {
        std::cout << "Running test_" << t.name << "... " << std::endl;
        if (!t.fn()) {
            all = false;
        }
    }
    std::cout << (all ? "base_home_zone_tests passed" : "base_home_zone_tests FAILED")
              << std::endl;
    return all ? 0 : 1;
}
