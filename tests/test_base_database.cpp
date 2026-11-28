#include "database/client.hpp"
#include "database/server.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/database_service.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store/player_store.hpp"
#include "player_store/store_dial.hpp"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "apollo/protocol/codec.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>


#define CHECK(condition) do { if (!(condition)) \
    throw std::runtime_error(std::string(#condition) + " @" + std::to_string(__LINE__)); } while (false)
namespace fs = std::filesystem;
namespace protocol = apollo::protocol;

struct Fixture {
    fs::path path = fs::temp_directory_path() /
        ("apollo_base_database_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    database::ServerConfig config;
    Fixture() {
        config.host = "127.0.0.1";
        config.port = 0;
        config.route_json = APOLLO_TEST_ROUTE_JSON;
        config.storage.dataDir = (path / "database" / "players").string();
        config.storage.journalPath = (path / "database" / "journal.log").string();
    }
    ~Fixture() { std::error_code ec; fs::remove_all(path, ec); }
    database::ClientConfig client(std::uint16_t port) {
        database::ClientConfig c;
        c.port = port;
        c.route_json = config.route_json;
        return c;
    }
};

void roundtrip_and_base_restart() {
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    auto observer = f.client(server.port());
    observer.self_name = "storage-test-observer";
    auto client = database::makeClient(observer);
    CHECK(client->initialize());
    player_store::PlayerData profile{};
    profile.playerId = 81;
    profile.username = "base-owned";
    profile.exp = 9876543210LL;
    CHECK(client->savePlayer(profile));
    player_store::PlayerData loaded{};
    CHECK(client->loadPlayer(81, loaded));
    CHECK(loaded.exp == profile.exp);
    CHECK(!client->loadPlayer(999, loaded));

    player_store::PlayerStoreConfig baseConfig;
    // These are deliberately unusable storage paths. Remote Base must not touch them.
    fs::create_directories(f.path);
    const auto blocked = f.path / "not-a-directory";
    std::ofstream(blocked) << "blocked";
    baseConfig.dataDir = (blocked / "players").string();
    baseConfig.journalPath = (blocked / "journal.log").string();
    baseConfig.autoSaveIntervalMs = 60000;
    {
        player_store::PlayerStore base(baseConfig, database::makeClient(f.client(server.port())));
        base.start();
        auto avatar = base.activatePlayer(81);
        CHECK(avatar);
        CHECK(avatar->progress(apollo::game::base::AvatarRewardSink::kExpKey) == profile.exp);
        avatar->add_progress(apollo::game::base::AvatarRewardSink::kExpKey, 37);
        base.stop();
    }
    {
        player_store::PlayerStore base(baseConfig, database::makeClient(f.client(server.port())));
        base.start();
        auto avatar = base.activatePlayer(81);
        CHECK(avatar);
        CHECK(avatar->progress(apollo::game::base::AvatarRewardSink::kExpKey) == profile.exp + 37);
        base.stop();
    }
    CHECK(!fs::exists(f.path / "data"));
    CHECK(client->loadPlayer(81, loaded)); // Stopping Base must not stop database.
    CHECK(loaded.exp == profile.exp + 37);
    client->shutdown();
    server.stop();

    // Read from a fresh backend, bypassing every RPC/process cache.
    player_store::DatabaseService disk(f.config.storage);
    CHECK(disk.initialize());
    CHECK(disk.loadPlayer(81, loaded));
    CHECK(loaded.exp == profile.exp + 37);
}

// L92 split verification: persistent fields and simulation-position/runtime fields are separate types (PlayerData / PlayerRuntimeState).
// Archive JSON keys stay flat x/y/z (legacy archives readable, cross-process wire unchanged); position travels through the runtime
// sub-structure, and persistent fields are no longer mixed with the simulation position.
void runtime_field_split() {
    // A legacy archive (flat JSON persisted before the split) stays readable -- position keys land in the runtime sub-structure.
    const std::string legacy =
        R"({"playerId":82,"username":"legacy","level":3,"exp":42,)"
        R"("hp":77,"maxHp":90,"mp":30,"maxMp":50,"x":1.5,"y":2.5,"z":3.5,"writeGen":7})";
    const auto restored = player_store::PlayerData::fromJson(legacy);
    CHECK(restored.playerId == 82);
    CHECK(restored.level == 3);
    CHECK(restored.exp == 42);
    CHECK(restored.writeGen == 7);
    CHECK(restored.runtime.x == 1.5f);
    CHECK(restored.runtime.y == 2.5f);
    CHECK(restored.runtime.z == 3.5f);

    // Roundtrip: runtime fields are symmetric in and out, and the JSON still emits flat x/y/z keys (key-name compatibility).
    player_store::PlayerData data{};
    data.playerId = 83;
    data.username = "split";
    data.exp = 1234;
    data.runtime = player_store::PlayerRuntimeState{9.5f, -2.0f, 4.25f};
    const auto encoded = data.toJson();
    CHECK(encoded.find("\"x\":9.5") != std::string::npos);
    CHECK(encoded.find("\"y\":-2.0") != std::string::npos);
    CHECK(encoded.find("\"z\":4.25") != std::string::npos);
    const auto back = player_store::PlayerData::fromJson(encoded);
    CHECK(back.runtime.x == 9.5f);
    CHECK(back.runtime.y == -2.0f);
    CHECK(back.runtime.z == 4.25f);
    CHECK(back.exp == 1234);

    // JSON without position keys reads back runtime defaults of 0; persistent fields are not lost along with the missing keys.
    const auto no_pos = player_store::PlayerData::fromJson(R"({"playerId":84,"exp":5})");
    CHECK(no_pos.exp == 5);
    CHECK(no_pos.runtime.x == 0.0f);
    CHECK(no_pos.runtime.y == 0.0f);
    CHECK(no_pos.runtime.z == 0.0f);
}

// D19 snapshot migration sample (todo L143 still lacks a face): the archive JSON gains the new field settledIds (the L132
// settlement dedup ring); legacy archives missing the field default it -- archives persisted before the upgrade point carry no ring memory (no pretending to
// remember pre-upgrade settlements), and archives persisted after the upgrade always carry the key (an empty ring writes an empty array, so loading no longer
// takes the default branch); ring values roundtrip symmetrically (ring and exp share one persistence unit); a bad key shape (non-array) is rejected by the guard.
void settled_ring_legacy_archive_default() {
    // Legacy archive (persisted before the L132 upgrade): no settledIds key -> ring defaults to empty.
    const std::string legacy =
        R"({"playerId":85,"username":"pre-ring","level":2,"exp":77,)"
        R"("hp":50,"maxHp":60,"mp":10,"maxMp":20,"x":0,"y":0,"z":0,"writeGen":3})";
    auto restored = player_store::PlayerData::fromJson(legacy);
    CHECK(restored.settledIds.empty());
    CHECK(restored.exp == 77 && restored.writeGen == 3);

    // First archive after the upgrade: an empty ring still writes an empty array (the key is always present).
    const auto first_save = restored.toJson();
    CHECK(first_save.find("\"settledIds\":[]") != std::string::npos);

    // Settlements after the upgrade point enter the ring: ring values roundtrip symmetrically with the archive.
    player_store::PlayerData post{};
    post.playerId = 86;
    post.username = "post-ring";
    post.exp = 78;
    post.settledIds = {5001, 5002};
    const auto encoded = post.toJson();
    CHECK(encoded.find("5001") != std::string::npos
          && encoded.find("5002") != std::string::npos);
    const auto back = player_store::PlayerData::fromJson(encoded);
    CHECK(back.settledIds.size() == 2);
    CHECK(back.settledIds[0] == 5001 && back.settledIds[1] == 5002);

    // Bad key shape (non-array) is rejected by the guard: ring defaults to empty, no crash and no partial adoption.
    const auto malformed =
        player_store::PlayerData::fromJson(R"({"playerId":87,"settledIds":7})");
    CHECK(malformed.settledIds.empty());
}

void reject_bad_requests_and_failures() {
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    protocol::DbSaveRequest bad{};
    bad.playerId = 10;
    bad.tableName = "players";
    player_store::PlayerData wrong{};
    wrong.playerId = 11;
    wrong.username = "wrong-owner";
    bad.jsonData = wrong.toJson();
    auto reply = server.dispatch(protocol::MessageCodec::encode(bad));
    auto header = protocol::MessageCodec::parseHeader(reply);
    CHECK(header.type == static_cast<std::uint16_t>(protocol::DbSaveResponse::TYPE));
    auto result = protocol::MessageCodec::decodeBody<protocol::DbSaveResponse>(
        {reply.begin() + sizeof(header), reply.end()});
    CHECK(!result.success);
    CHECK(!fs::exists(fs::path(f.config.storage.dataDir) / "player_11.json"));
    auto rejected = server.dispatch({1, 2, 3});
    CHECK(protocol::MessageCodec::parseHeader(rejected).type ==
          static_cast<std::uint16_t>(protocol::ErrorMessage::TYPE));
    auto config = f.client(server.port());
    server.stop();
    config.timeout = std::chrono::milliseconds(50);
    auto disconnected = database::makeClient(config);
    CHECK(!disconnected->initialize());
    CHECK(!disconnected->savePlayer(wrong));

    // A failed journal path is a readiness failure, never an empty "healthy" service.
    const auto blocker = f.path / "blocker";
    std::ofstream(blocker) << "x";
    f.config.storage.journalPath = (blocker / "journal.log").string();
    database::Server broken(f.config);
    CHECK(!broken.start());
    CHECK(!broken.port());
}

// L25 crash-recovery contract (retry/failure/restart each distinguishable): terminating database mid-run ->
// saves fail truthfully (transport failure, no fake acceptance success) and the anchor truth is preserved -> database restarts on the same storage
// and the same port -> the base process also restarts with the formation (new storage client) -> what loads is the last
// truth already flushed to disk rather than the un-archived increments from the broken-link window; writes that failed during the broken link must not resurrect,
// and new writes land on disk as usual after the revival. No retry buffer for cross-crash un-archived increments exists in remote mode (no local
// journal) -- that is a provable boundary, not a fallback success.
void database_crash_survives_restart() {
    Fixture f;
    // Seed by writing straight to disk (bypassing the server, ruling out any cache involvement)
    {
        player_store::DatabaseService seed(f.config.storage);
        CHECK(seed.initialize());
        player_store::PlayerData p;
        p.playerId = 501;
        p.username = "crash-restart";
        p.exp = 1;
        CHECK(seed.savePlayer(p));
    }

    database::Server server(f.config);
    CHECK(server.start());
    const auto realPort = server.port();

    auto readerCfg = f.client(realPort);
    readerCfg.timeout = std::chrono::milliseconds(400);  // fail fast while the link is broken
    readerCfg.self_name = "crash-restart-reader";  // same-name is exclusive: the read face gets its own name so the base chain cannot displace it
    auto reader = database::makeClient(readerCfg);
    CHECK(reader->initialize());

    auto clientCfg = f.client(realPort);
    clientCfg.timeout = std::chrono::milliseconds(400);  // fail fast while the link is broken

    player_store::PlayerStoreConfig baseCfg;
    baseCfg.dataDir = (f.path / "blocked" / "players").string();  // a remote base must not touch local archives
    baseCfg.journalPath = (f.path / "blocked" / "journal.log").string();
    baseCfg.autoSaveIntervalMs = 60000;  // saves driven manually, ruling out auto-save interference
    baseCfg.workerThreads = 1;
    baseCfg.shutdownFlushTimeoutMs = 4000;
    const auto key = apollo::game::base::AvatarRewardSink::kExpKey;
    const auto dispatch_save = [](std::unique_ptr<player_store::PlayerStore>& base,
                                  std::uint64_t id, std::int64_t exp) {
        protocol::DbSaveRequest request;
        request.playerId = id;
        request.tableName = "players";
        player_store::PlayerData data;
        data.playerId = id;
        data.exp = exp;
        request.jsonData = data.toJson();
        const auto reply = base->dispatchRequest(protocol::MessageCodec::encode(request, 0));
        const auto header = protocol::MessageCodec::parseHeader(reply);
        CHECK(header.type == static_cast<std::uint16_t>(protocol::DbSaveResponse::TYPE));
        return protocol::MessageCodec::decodeBody<protocol::DbSaveResponse>(
            {reply.begin() + sizeof(header), reply.end()});
    };

    // 1 Normal path: truth of 100 already on disk
    {
        std::unique_ptr<player_store::PlayerStore> base(
            new player_store::PlayerStore(baseCfg, database::makeClient(clientCfg)));
        base->start();
        auto avatar = base->activatePlayer(501);
        CHECK(avatar);
        CHECK(avatar->progress(key) == 1);
        avatar->add_progress(key, 99);  // truth becomes 100
        CHECK(dispatch_save(base, 501, avatar->progress(key)).success);
        base->stop();
    }
    {
        player_store::PlayerData landed;
        CHECK(reader->loadPlayer(501, landed));
        CHECK(landed.exp == 100);
    }

    // 2 Broken link: base first loads over the live link, then the server is stopped -- saves fail truthfully and the anchor truth is preserved
    std::unique_ptr<player_store::PlayerStore> base(
        new player_store::PlayerStore(baseCfg, database::makeClient(clientCfg)));
    base->start();
    auto avatar = base->activatePlayer(501);
    CHECK(avatar);
    CHECK(avatar->progress(key) == 100);  // truth was already loadable before the break
    server.stop();
    avatar->add_progress(key, 50);  // un-archived increment: truth would be 150
    player_store::PlayerData ghost;
    ghost.playerId = 501;
    ghost.exp = 999;  // a write that must fail during the break and never resurrect
    CHECK(!reader->savePlayer(ghost));  // transport failure: no reply, no fake success
    const auto failed = dispatch_save(base, 501, avatar->progress(key));
    CHECK(!failed.success);  // persistence failure reported truthfully
    CHECK(avatar->progress(key) == 150);  // failure does not swallow the anchor truth
    base->stop();

    // 3 Revival: after the old link is fully wound down, rebuild database on the same storage and port
    auto revivedCfg = f.config;
    revivedCfg.port = realPort;
    reader->shutdown();
    database::Server revived(revivedCfg);
    CHECK(revived.start());

    // 4 The base restarts with the formation (new storage client): loads the last truth landed on disk
    {
        std::unique_ptr<player_store::PlayerStore> base2;
        for (int attempt = 0; attempt < 20 && !base2; ++attempt) {
            try {
                base2 = std::make_unique<player_store::PlayerStore>(
                    baseCfg, database::makeClient(clientCfg));
                base2->start();
            } catch (const std::runtime_error&) {
                base2.reset();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        CHECK(base2);
        auto restored = base2->activatePlayer(501);
        CHECK(restored);
        CHECK(restored->progress(key) == 100);  // the un-archived 150 does not resurrect; the landed 100 survives
        restored->add_progress(key, 5);  // a new write after revival
        CHECK(dispatch_save(base2, 501, restored->progress(key)).success);
        base2->stop();
    }

    // 5 Final truth on disk (fresh backend, bypassing every cache)
    player_store::DatabaseService disk(f.config.storage);
    CHECK(disk.initialize());
    player_store::PlayerData final;
    CHECK(disk.loadPlayer(501, final));
    CHECK(final.exp == 105);
    CHECK(final.exp != 999);
    reader->shutdown();
    revived.stop();
}

void pending_journal_recovery() {
    Fixture f;
    fs::create_directories(fs::path(f.config.storage.journalPath).parent_path());
    player_store::PlayerData profile{};
    profile.playerId = 52;
    profile.username = "recover";
    profile.exp = 123;
    {
        apollo::data::journal::PersistJournal journal(f.config.storage.journalPath);
        CHECK(journal.open());
        CHECK(journal.append("52", profile.toJson(), 1));
    }
    database::Server server(f.config);
    CHECK(server.start());
    auto client = database::makeClient(f.client(server.port()));
    CHECK(client->initialize());
    player_store::PlayerData recovered{};
    CHECK(client->loadPlayer(52, recovered));
    CHECK(recovered.exp == 123);
}

// L23 write generation (database half): the writer (Base) owns a monotonic per-player write generation,
// while database only checks monotonicity and never allocates -- a late write from an old process (lower generation) is rejected truthfully and the archive stays untouched;
// same-generation retries get an idempotent reply with no duplicate disk write (first-landed truth wins); higher generations land;
// an unversioned writer (writeGen=0) is accepted for compatibility without clearing the generation floor (old generations are still rejected);
// after a database restart the floor is restored from the archive, and old generations are still rejected across the restart.
void write_generation_ordering() {
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    const auto realPort = server.port();
    auto readerCfg = f.client(realPort);
    readerCfg.self_name = "write-gen-reader";  // dedicated read face so the main chain cannot displace it
    auto reader = database::makeClient(readerCfg);
    CHECK(reader->initialize());

    // Direct-frame helper: explicit writeGen (simulating a generation-aware writer); the server instance is passed in per step
    const auto dispatch_gen_save = [](database::Server& srv, std::uint64_t gen,
                                      std::int64_t exp) {
        protocol::DbSaveRequest request;
        request.playerId = 601;
        request.tableName = "players";
        request.writeGen = gen;
        player_store::PlayerData data;
        data.playerId = 601;
        data.exp = exp;
        request.jsonData = data.toJson();
        const auto reply = srv.dispatch(protocol::MessageCodec::encode(request));
        const auto header = protocol::MessageCodec::parseHeader(reply);
        CHECK(header.type == static_cast<std::uint16_t>(protocol::DbSaveResponse::TYPE));
        return protocol::MessageCodec::decodeBody<protocol::DbSaveResponse>(
            {reply.begin() + sizeof(header), reply.end()});
    };

    // 1 Higher generation accepted and landed: gen 5 -> exp 10, archive writeGen=5
    auto first = dispatch_gen_save(server, 5, 10);
    CHECK(first.success);
    player_store::PlayerData landed{};
    CHECK(reader->loadPlayer(601, landed));
    CHECK(landed.exp == 10);
    CHECK(landed.writeGen == 5);

    // 2 Late write from an old process (gen 3 < floor 5) is rejected; archive untouched
    auto stale = dispatch_gen_save(server, 3, 999);
    CHECK(!stale.success);
    CHECK(reader->loadPlayer(601, landed));
    CHECK(landed.exp == 10 && landed.writeGen == 5);

    // 3 Same-generation retry (lost-reply replay): succeeds idempotently without a duplicate disk write
    auto replay = dispatch_gen_save(server, 5, 999);
    CHECK(replay.success);
    CHECK(reader->loadPlayer(601, landed));
    CHECK(landed.exp == 10 && landed.writeGen == 5);

    // 4 A still higher generation lands: gen 6 -> exp 20
    auto next = dispatch_gen_save(server, 6, 20);
    CHECK(next.success);
    CHECK(reader->loadPlayer(601, landed));
    CHECK(landed.exp == 20 && landed.writeGen == 6);

    // 5 Database restart: the floor is restored from the archive and old generations remain rejected across the restart
    reader->shutdown();
    server.stop();
    auto revivedCfg = f.config;
    revivedCfg.port = realPort;
    database::Server revived(revivedCfg);
    CHECK(revived.start());
    auto reader2 = database::makeClient(readerCfg);
    CHECK(reader2->initialize());
    CHECK(reader2->loadPlayer(601, landed));
    CHECK(landed.exp == 20 && landed.writeGen == 6);  // read back with generation after restart
    auto crossRestart = dispatch_gen_save(revived, 2, 999);
    CHECK(!crossRestart.success);
    CHECK(reader2->loadPlayer(601, landed));
    CHECK(landed.exp == 20);

    // 6 Unversioned writer (writeGen=0) is accepted for compatibility without clearing the generation floor
    auto legacy = dispatch_gen_save(revived, 0, 30);
    CHECK(legacy.success);
    CHECK(reader2->loadPlayer(601, landed));
    CHECK(landed.exp == 30);
    CHECK(landed.writeGen == 6);  // floor retained, later old generations still rejected
    auto staleAfterLegacy = dispatch_gen_save(revived, 4, 999);
    CHECK(!staleAfterLegacy.success);

    // 7 Generation-aware client: PlayerData.writeGen is passed through to disk and read back by load
    auto clientCfg = f.client(realPort);
    clientCfg.self_name = "write-gen-writer";
    auto client = database::makeClient(clientCfg);
    CHECK(client->initialize());
    player_store::PlayerData genAware{};
    genAware.playerId = 602;
    genAware.username = "gen-aware";
    genAware.writeGen = 7;
    CHECK(client->savePlayer(genAware));
    player_store::PlayerData round{};
    CHECK(client->loadPlayer(602, round));
    CHECK(round.writeGen == 7);

    client->shutdown();
    reader2->shutdown();
    revived.stop();
}

// L64 Base half: the writer allocates its own generations -- store activation seeds the floor on first load,
// and each persistence increments the generation (the database half only checks monotonicity); generations continue across restarts; after takeover, a late write from an old process
// (generation <= floor) is rejected by the database half, leaving persistent data untouched.
void base_write_generation_self_managed() {
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    const auto realPort = server.port();
    auto observerCfg = f.client(realPort);
    observerCfg.self_name = "base-gen-observer";  // dedicated read face + stand-in for the old process
    auto observer = database::makeClient(observerCfg);
    CHECK(observer->initialize());

    // Account creation (unversioned writer accepted for compatibility, floor 0)
    player_store::PlayerData profile{};
    profile.playerId = 51;
    profile.username = "base-gen-seed";
    profile.exp = 100;
    CHECK(observer->savePlayer(profile));

    player_store::PlayerStoreConfig baseConfig;
    fs::create_directories(f.path);
    baseConfig.dataDir = (f.path / "blocked" / "players").string();
    baseConfig.journalPath = (f.path / "blocked" / "journal.log").string();
    baseConfig.autoSaveIntervalMs = 60000;

    // Direct disk read (bypassing every RPC/process cache)
    const auto read_archive = [&](std::uint64_t& gen, std::int64_t& exp) {
        player_store::DatabaseService disk(f.config.storage);
        CHECK(disk.initialize());
        player_store::PlayerData landed{};
        CHECK(disk.loadPlayer(51, landed));
        gen = landed.writeGen;
        exp = landed.exp;
        disk.shutdown();
    };
    std::uint64_t gen = 0;
    std::int64_t exp = 0;

    // 1 This process persists: activation seeds floor 0 on first load -> shutdown flush lands generation 1
    {
        player_store::PlayerStore base(baseConfig, database::makeClient(f.client(realPort)));
        base.start();
        auto avatar = base.activatePlayer(51);
        CHECK(avatar);
        avatar->add_progress(apollo::game::base::AvatarRewardSink::kExpKey, 5);
        base.stop();
    }
    read_archive(gen, exp);
    CHECK(gen == 1);
    CHECK(exp == 105);

    // 2 Generation continues across restart: first load seeds floor 1 -> flush lands generation 2 (monotonic continuation)
    {
        player_store::PlayerStore base(baseConfig, database::makeClient(f.client(realPort)));
        base.start();
        auto avatar = base.activatePlayer(51);
        CHECK(avatar);
        avatar->add_progress(apollo::game::base::AvatarRewardSink::kExpKey, 7);
        base.stop();
    }
    read_archive(gen, exp);
    CHECK(gen == 2);
    CHECK(exp == 112);

    // 3 Late write from an old process (old Base revives after takeover and writes with its stale generation): <= floor -> rejected by the database half
    player_store::PlayerData stale{};
    stale.playerId = 51;
    stale.username = "base-gen-seed";
    stale.exp = 1;
    stale.writeGen = 1;
    CHECK(!observer->savePlayer(stale));
    read_archive(gen, exp);
    CHECK(gen == 2);
    CHECK(exp == 112);

    observer->shutdown();
    server.stop();
}

// L120 cross-process adjudication of the data write-generation, Base half (real chain): two live Base processes (A/B =
// real PlayerStore + M1 admission face genuinely listening) share one database::Server (one write-authority
// floor); handover runs over the real wire -- the 933 freeze and the 937 handoff are both StoreDial direct dials (937 carries the source address
// -> the target MigrationPuller genuinely dials the source 935/936). Assertion face:
//   1 A lands gen 1 (958 settlement credit via the real admission face + autoSave persisting in step);
//   2 Handover takeover: B's adopt first lands gen 2 (continuing from its snapshot generation, no rollback to 1);
//   3 B keeps writing gen 3, 4 -- the floor advances monotonically with the takeover;
//   4 Late write: the write-stop gate (1) takes effect before the floor gate; explicitly setting Online simulates
//      "write-stop not applied / rolled back" (the 933 lost/timed-out shape) -- A's ledger continues from gen 1 -> its next write is gen 2 < floor 4
//      -> rejected by the database half; the archive stays untouched and the anchor stays dirty (a late write never lands);
//   5 Duplicate takeover: dialing the target again with the same new_epoch over 937 -> rejected by the adoptedEpochs_ high-water mark.
void write_generation_cross_process_adjudication() {
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    const auto realPort = server.port();

    // Account creation (unversioned writer, floor 0)
    auto seedCfg = f.client(realPort);
    seedCfg.self_name = "xproc-seed";
    auto seed = database::makeClient(seedCfg);
    CHECK(seed->initialize());
    player_store::PlayerData profile{};
    profile.playerId = 61;
    profile.username = "gen-cross-process";
    profile.exp = 100;
    CHECK(seed->savePlayer(profile));

    // Authoritative archive read face (own self_name so the main chain cannot displace it)
    auto readerCfg = f.client(realPort);
    readerCfg.self_name = "xproc-reader";
    auto reader = database::makeClient(readerCfg);
    CHECK(reader->initialize());
    std::uint64_t gen = 0;
    std::int64_t exp = 0;
    const auto archive = [&]() {
        player_store::PlayerData landed{};
        CHECK(reader->loadPlayer(61, landed));
        gen = landed.writeGen;
        exp = landed.exp;
    };

    // Polling predicate (10ms beat; autoSave persists asynchronously)
    const auto pump_until = [](std::function<bool()> done, int timeout_ms,
                               const char* tag) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                throw std::runtime_error(std::string("pump_until exceeded: ") + tag);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };

    // Two live Bases: M1 admission face + the same database (shared floor) -- the storage clients
    // use distinct self_names (identical names would displace each other in the peer table).
    player_store::PlayerStoreConfig aCfg;
    aCfg.host = "127.0.0.1";
    aCfg.m1Enabled = true;
    aCfg.m1Port = 0;                // kernel-assigned, read back via m1_listen_port()
    aCfg.m1SelfName = "base";
    aCfg.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    aCfg.dataDir = (f.path / "a" / "players").string();
    aCfg.journalPath = (f.path / "a" / "journal" / "persist.log").string();
    aCfg.autoSaveIntervalMs = 25;
    player_store::PlayerStoreConfig bCfg = aCfg;
    bCfg.dataDir = (f.path / "b" / "players").string();
    bCfg.journalPath = (f.path / "b" / "journal" / "persist.log").string();
    fs::create_directories(f.path / "a" / "journal");
    fs::create_directories(f.path / "b" / "journal");
    auto aStorage = f.client(realPort);
    aStorage.self_name = "xproc-store-a";
    auto bStorage = f.client(realPort);
    bStorage.self_name = "xproc-store-b";
    player_store::PlayerStore a(aCfg, database::makeClient(aStorage));
    a.start();
    player_store::PlayerStore b(bCfg, database::makeClient(bStorage));
    b.start();
    CHECK(a.m1_listen_port() != 0 && b.m1_listen_port() != 0);

    // 958 settlement credit (real-chain admission face: StoreDial -> M1 -> dispatchRequest)
    std::uint64_t creditSeq = 0;
    const auto credit = [&](player_store::PlayerStore& store, std::int64_t score) {
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", store.m1_listen_port());
        CHECK(dial.ready() && dial.waitUp());
        player_store::business::ScoreCreditRequest req;
        req.request_id = ++creditSeq;
        req.player_id = 61;
        req.score = score;
        req.source_zone_id = 3;
        const auto reply = dial.call(player_store::business::encodeFrame(req));
        CHECK(reply);
        player_store::business::ScoreCreditReply out;
        protocol::SessionID sid = 0;
        CHECK(player_store::business::decodeFrame(*reply, out, sid));
        CHECK(out.accepted);
    };

    // 1 A activates (first load seeds writeGens_ = 0) -> 958 credits +50 -> autoSave lands gen 1
    auto avatarA = a.activatePlayer(61);
    CHECK(avatarA);
    CHECK(avatarA->progress(apollo::game::base::AvatarRewardSink::kExpKey) == 100);
    credit(a, 50);
    pump_until([&] {
        archive();
        return gen == 1 && exp == 150;
    }, 5000, "A first write lands gen 1");
    archive();
    CHECK(gen == 1 && exp == 150);

    // 1' Write-stop (933 genuinely dials the source): the anchor goes Transferring (prior writes already drained -- the frozen stretch
    // adds no more generations)
    {
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", a.m1_listen_port());
        CHECK(dial.ready() && dial.waitUp());
        player_store::migration::FreezeRequest req;
        req.player_id = 61;
        req.request_id = 900;
        const auto reply = dial.call(player_store::migration::encodeFrame(req));
        CHECK(reply);
        player_store::migration::FreezeReply out;
        protocol::SessionID sid = 0;
        CHECK(player_store::migration::decodeFrame(*reply, out, sid));
        CHECK(out.accepted);
    }
    CHECK(avatarA->state() == apollo::game::base::AvatarState::Transferring);

    // 2 Handoff (937 genuinely dials the target, carrying the source address -> MigrationPuller genuinely dials the source 935/936):
    // B's takeover ledger continues from the snapshot generation (1) -- first landed gen 2 (a rollback to 1 would show up right here)
    {
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", b.m1_listen_port());
        CHECK(dial.ready() && dial.waitUp());
        player_store::migration::HandoffRequest req;
        req.player_id = 61;
        req.request_id = 901;
        req.new_epoch = 2;
        req.session_id = 6100;
        req.gateway_id = 7;
        req.source_host = "127.0.0.1";
        req.source_port = a.m1_listen_port();
        const auto reply = dial.call(player_store::migration::encodeFrame(req));
        CHECK(reply);
        player_store::migration::HandoffReply out;
        protocol::SessionID sid = 0;
        CHECK(player_store::migration::decodeFrame(*reply, out, sid));
        CHECK(out.accepted);
    }
    const auto avatarB = b.findAvatar(61);
    CHECK(avatarB);
    CHECK(avatarB->state() == apollo::game::base::AvatarState::Online);
    archive();
    CHECK(gen == 2 && exp == 150);  // takeover lands gen 2 first -- generation continues, no rollback

    // 3 B keeps writing: +100 -> gen 3; +200 -> gen 4 (floor advances with the takeover)
    credit(b, 100);
    pump_until([&] {
        archive();
        return gen == 3 && exp == 250;
    }, 5000, "B continuation write gen 3");
    credit(b, 200);
    pump_until([&] {
        archive();
        return gen == 4 && exp == 450;
    }, 5000, "B continuation write gen 4");

    // 4 Late write (the old process holds no valid ledger): the write-stop gate takes effect before the floor gate --
    // explicitly setting Online simulates "write-stop not applied / rolled back" (the 933 lost or timed-out shape). A's ledger stops at gen 1 -> its next
    // persist is gen 2 < floor 4 -> rejected by the database half: archive untouched, anchor left dirty.
    avatarA->set_state(apollo::game::base::AvatarState::Online);
    credit(a, 9999);
    pump_until([&] { return avatarA->needs_save(); }, 5000,
               "late write marked dirty");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // several full beats
    // autoSave beats -- a wrong acceptance must already be visible (if the late write were wrongly taken, it would be on disk within 200ms)
    archive();
    CHECK(gen == 4 && exp == 450);      // archive untouched (the late write is rejected by the floor)
    CHECK(avatarA->needs_save());       // persist rejected -- the dirty bit is not cleared (the never-lands face)

    // 5 Duplicate takeover (a late replay of the old 937): new_epoch <= the adoptedEpochs_ high-water mark -> rejected
    {
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", b.m1_listen_port());
        CHECK(dial.ready() && dial.waitUp());
        player_store::migration::HandoffRequest req;
        req.player_id = 61;
        req.request_id = 902;
        req.new_epoch = 2;  // same-generation replay (<= the already-adopted generation 2)
        req.source_host = "127.0.0.1";
        req.source_port = a.m1_listen_port();
        const auto reply = dial.call(player_store::migration::encodeFrame(req));
        CHECK(reply);
        player_store::migration::HandoffReply out;
        protocol::SessionID sid = 0;
        CHECK(player_store::migration::decodeFrame(*reply, out, sid));
        CHECK(!out.accepted);
        CHECK(out.error_message.find("duplicate takeover") != std::string::npos);
    }
    archive();
    CHECK(gen == 4 && exp == 450);  // no re-pull of the old archive, no second adopt

    a.stop();
    b.stop();
    reader->shutdown();
    seed->shutdown();
    server.stop();
}

void stale_session_bind_rejected() {
    // Late input from an old session is rejected (L120, D07 3.2): within the same session line, a rebind with a lower generation is rejected. The real
    // PlayerStore calls bindSession directly (the 913 admission face enters the same path via dispatchRequest):
    //   1 first bind gen1 accepted 2 rebind on the same line gen2 accepted (reconnect rebind +1) 3 late gen1 rejected
    //     (binding does not roll back) 4 gen1 accepted on a new cross-session line (the gateway-restart-to-1 shape --
    //     a fresh login is not wrongly killed) 5 an old peer that does not declare it, 0, is still accepted (missing wire field -> decode default contract).
    Fixture f;
    database::Server server(f.config);
    CHECK(server.start());
    auto seed = f.client(server.port());
    seed.self_name = "session-gate-seed";
    auto seedClient = database::makeClient(seed);
    CHECK(seedClient->initialize());
    player_store::PlayerData profile{};
    profile.playerId = 61;
    profile.username = "session-gate";
    profile.exp = 100;
    CHECK(seedClient->savePlayer(profile));

    player_store::PlayerStoreConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.m1Enabled = false;
    cfg.dataDir = (f.path / "s" / "players").string();
    cfg.journalPath = (f.path / "s" / "journal" / "persist.log").string();
    cfg.autoSaveIntervalMs = 25;
    fs::create_directories(f.path / "s" / "journal");
    auto storage = f.client(server.port());
    storage.self_name = "session-gate-store";
    player_store::PlayerStore base(cfg, database::makeClient(storage));
    base.start();

    CHECK(base.activatePlayer(61));
    apollo::game::base::SessionBinding b;
    b.session_id = 100;
    b.gateway_id = 1;
    b.gateway_addr = "tcp://127.0.0.1:9002";

    b.session_version = 1;  // 1 first bind
    CHECK(base.bindSession(61, b));
    b.session_version = 2;  // 2 rebind on the same line, +1
    CHECK(base.bindSession(61, b));
    auto avatar = base.findAvatar(61);
    CHECK(avatar);
    CHECK(avatar->session_binding().session_version == 2);
    b.session_version = 1;  // 3 late old generation
    CHECK(!base.bindSession(61, b));
    CHECK(avatar->session_binding().session_version == 2);  // no rollback
    b.session_id = 200;     // 4 new session on a new line (restart-to-1 shape)
    b.session_version = 1;
    CHECK(base.bindSession(61, b));
    b.session_id = 300;     // 5 old peer without a declaration
    b.session_version = 0;
    CHECK(base.bindSession(61, b));

    base.stop();
    seedClient->shutdown();
    server.stop();
}

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::string(argv[1]) == "--probe") {
            database::ClientConfig config;
            config.port = static_cast<std::uint16_t>(std::stoul(argv[2]));
            config.peer_name = argv[3];
            config.self_name = "process-smoke-probe";
            config.route_json = APOLLO_TEST_ROUTE_JSON;
            auto client = database::makeClient(config);
            CHECK(client->initialize());
            player_store::PlayerData profile{};
            profile.playerId = 900001;
            profile.username = "process-persistence";
            profile.exp = 9876543210LL;
            if (std::string(argv[4]) == "seed") CHECK(client->savePlayer(profile));
            player_store::PlayerData loaded{};
            CHECK(client->loadPlayer(profile.playerId, loaded));
            CHECK(loaded.exp == profile.exp);
            return 0;
        }
        // L132 multi-Base real-process formation drill probes (base_multi_base_process_smoke.py):
        // short-lived standalone processes connect to the real M1 face and print a single result line for script assertions.
        if (argc == 5 && std::string(argv[1]) == "--probe-seed") {
            // --probe-seed <db_port> <player> <exp>: persists the login user's profile
            database::ClientConfig config;
            config.port = static_cast<std::uint16_t>(std::stoul(argv[2]));
            config.peer_name = "database";
            config.self_name = "multi-base-probe";
            config.route_json = APOLLO_TEST_ROUTE_JSON;
            auto client = database::makeClient(config);
            CHECK(client->initialize());
            player_store::PlayerData profile{};
            profile.playerId = std::stoull(argv[3]);
            profile.username = std::string("drill-") + argv[3];
            profile.exp = std::stoll(argv[4]);
            CHECK(client->savePlayer(profile));
            std::cout << "PLAYER_SEED player=" << profile.playerId
                      << " exp=" << profile.exp << std::endl;
            return 0;
        }
        if (argc == 4 && std::string(argv[1]) == "--probe-load") {
            // --probe-load <db_port> <player>: reads back the profile's exp / dedup-ring count
            database::ClientConfig config;
            config.port = static_cast<std::uint16_t>(std::stoul(argv[2]));
            config.peer_name = "database";
            config.self_name = "multi-base-probe";
            config.route_json = APOLLO_TEST_ROUTE_JSON;
            auto client = database::makeClient(config);
            CHECK(client->initialize());
            player_store::PlayerData loaded{};
            CHECK(client->loadPlayer(std::stoull(argv[3]), loaded));
            std::cout << "PLAYER_LOAD player=" << loaded.playerId
                      << " exp=" << loaded.exp
                      << " settled=" << loaded.settledIds.size() << std::endl;
            return 0;
        }
        if (argc == 7 && std::string(argv[1]) == "--probe-base" &&
            std::string(argv[3]) == "save") {
            // --probe-base <base_port> save <player> <exp> <request_id>:
            // late-archive injection (D22) -- an old Base with stale state directly dials the DB archive wire,
            // and the frozen anchor must reject it (reply saved=0); prints the reply face for drill assertions.
            player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "multi-base-probe",
                                         "base", "127.0.0.1",
                                         static_cast<std::uint16_t>(std::stoul(argv[2])));
            CHECK(dial.ready());
            CHECK(dial.waitUp());
            protocol::DbSaveRequest req;
            req.playerId = std::stoull(argv[4]);
            player_store::PlayerData stale{};
            stale.playerId = req.playerId;
            stale.username = "late-save";
            stale.exp = std::stoll(argv[5]);
            req.jsonData = stale.toJson();
            const auto reply = dial.call(protocol::MessageCodec::encode(req, 0));
            CHECK(reply.has_value());
            const auto header = protocol::MessageCodec::parseHeader(*reply);
            CHECK(static_cast<protocol::MessageType>(header.type)
                  == protocol::MessageType::DB_SAVE_RESPONSE);
            protocol::DbSaveResponse res =
                protocol::MessageCodec::decodeBody<protocol::DbSaveResponse>(
                    std::vector<std::uint8_t>(reply->begin() + sizeof(protocol::MessageHeader),
                                              reply->end()));
            std::cout << "BASE_PROBE ok=1 saved=" << (res.success ? 1 : 0)
                      << " error=" << res.errorMessage << std::endl;
            return res.success ? 0 : 2;
        }
        if (argc == 8 && std::string(argv[1]) == "--probe-base") {
            // --probe-base <base_port> <activate|credit> <player>
            //              <settlement_id> <score> <request_id>
            // activate = 0x60 to activate the anchor; credit = 958 to award score (stable settlement ID).
            player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "multi-base-probe",
                                         "base", "127.0.0.1",
                                         static_cast<std::uint16_t>(std::stoul(argv[2])));
            CHECK(dial.ready());
            CHECK(dial.waitUp());
            const std::string action = argv[3];
            const auto player = std::stoull(argv[4]);
            const auto settlement_id = std::stoull(argv[5]);
            const auto score = std::stoll(argv[6]);
            const auto request_id = std::stoull(argv[7]);
            if (action == "activate") {
                protocol::PlayerActivateRequest req;
                req.playerId = player;
                const auto reply = dial.call(
                    protocol::MessageCodec::encode(req, 0));
                CHECK(reply.has_value());
                protocol::PlayerActivateResponse res =
                    protocol::MessageCodec::decodeBody<protocol::PlayerActivateResponse>(
                        std::vector<std::uint8_t>(reply->begin() + sizeof(protocol::MessageHeader),
                                                  reply->end()));
                std::cout << "BASE_PROBE ok=" << (res.success ? 1 : 0)
                          << " accepted=0 duplicate=0 error=" << res.errorMessage
                          << std::endl;
                return res.success ? 0 : 2;
            }
            player_store::business::ScoreCreditRequest req;
            req.request_id = request_id;
            req.player_id = player;
            req.score = score;
            req.source_zone_id = 1;
            req.settlement_id = settlement_id;
            const auto reply = dial.call(player_store::business::encodeFrame(req));
            CHECK(reply.has_value());
            player_store::business::ScoreCreditReply res;
            protocol::SessionID sid = 0;
            CHECK(player_store::business::decodeFrame(*reply, res, sid));
            std::cout << "BASE_PROBE ok=1"
                      << " accepted=" << (res.accepted ? 1 : 0)
                      << " duplicate=" << (res.duplicate ? 1 : 0)
                      << " error=" << res.error_message << std::endl;
            return res.accepted ? 0 : 2;
        }
        if (argc == 5 && std::string(argv[1]) == "--probe-login") {
            // --probe-login <admission_port> <username> <password>: the real LOGIN
            // REQUEST full chain (authentication -> base activation/binding -> directory binding + routing stamp)
            player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "multi-base-probe",
                                         "gateway", "127.0.0.1",
                                         static_cast<std::uint16_t>(std::stoul(argv[2])));
            CHECK(dial.ready());
            CHECK(dial.waitUp());
            protocol::LoginRequest req;
            req.username = argv[3];
            req.password = argv[4];
            req.timestamp = 1;
            const auto reply = dial.call(protocol::MessageCodec::encode(req, 0));
            CHECK(reply.has_value());
            const auto header = protocol::MessageCodec::parseHeader(*reply);
            CHECK(static_cast<protocol::MessageType>(header.type)
                  == protocol::MessageType::LOGIN_RESPONSE);
            protocol::LoginResponse res =
                protocol::MessageCodec::decodeBody<protocol::LoginResponse>(
                    std::vector<std::uint8_t>(reply->begin() + sizeof(protocol::MessageHeader),
                                              reply->end()));
            std::cout << "LOGIN_PROBE ok=" << (res.success ? 1 : 0)
                      << " player=" << res.playerId
                      << " session=" << res.sessionId
                      << " error=" << res.errorMessage << std::endl;
            return res.success ? 0 : 2;
        }
        roundtrip_and_base_restart();
        runtime_field_split();
        settled_ring_legacy_archive_default();
        reject_bad_requests_and_failures();
        database_crash_survives_restart();
        pending_journal_recovery();
        write_generation_ordering();
        base_write_generation_self_managed();
        write_generation_cross_process_adjudication();
        stale_session_bind_rejected();
        std::cout << "Base/database TCP, persistence, isolation, failures, crash restart, replay, cross-process write-gen and stale session bind passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
