#pragma once

#include <string>
#include <cstdint>

#ifndef APOLLO_BASEAPP_CONTRACT_ROUTE_JSON
#define APOLLO_BASEAPP_CONTRACT_ROUTE_JSON ""
#endif

namespace player_store {

struct PlayerStoreConfig {
    // Listener configuration
    std::string host = "0.0.0.0";
    uint16_t port = 9002;

    // M1 base acceptance face (P4-4 batch ③): a linkrpc passive endpoint that
    // re-dresses the login→base RPC chain onto link M1's acceptance side; 0 = face off (RPC face absent)
    uint16_t m1Port = 0;
    bool m1Enabled = false;
    std::string m1RouteJson = APOLLO_BASEAPP_CONTRACT_ROUTE_JSON;
    std::string m1SelfName = "world"; // Existing embedded host; standalone Base sets base.
    std::string m1EndpointName = "login";

    // Database configuration
    std::string dbHost = "localhost";
    uint16_t dbPort = 3306;
    std::string dbName = "apollo";

    // Persistence configuration
    std::string dataDir = "data/world-1/players";       // On-disk directory for player profiles (P1-4)
    std::string journalPath = "data/world-1/journal/persist.log";  // write-ahead (P1-5)
    int autoSaveIntervalMs = 60000;  // Auto-save once per minute
    int journalDrainQuota = 32;      // Fixed per-round dequeue quota for the journal (attribute-sync §8.2)
    int shutdownFlushTimeoutMs = 5000;  // Upper bound on the journal catch-up wait at shutdown (§10.2-③: log integrity outranks shutdown speed)
    std::size_t saveQueueCapacity = 4096;  // Bounded save-queue capacity (total cap on queued + in-flight; 0 = unbounded). Full-queue rejections fall back to dirty-flag/journal retries

    // Performance configuration
    int workerThreads = 4;

};

} // namespace player_store
