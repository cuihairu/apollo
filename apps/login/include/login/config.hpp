#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#ifndef APOLLO_LOGIN_CONTRACT_ROUTE_JSON
#define APOLLO_LOGIN_CONTRACT_ROUTE_JSON ""
#endif

namespace login {

struct LoginConfig {
    bool directoryEnabled = false;
    std::uint16_t directoryPort = 0;
    std::string directoryEpochPath;

    // ---- Directory / recovery / death fleet faces (P3-1 re-home: with
    //      baseappmgr retired the directory owner is the Login process; all
    //      three faces at 0 = off, behavior identical to the old process shell)
    //      ----
    // Directory mirror owner face (increment 2): directory events -> Delta +
    // periodic full snapshots
    std::string mirrorHost = "127.0.0.1";  // mirror consumer address
    std::uint16_t mirrorPort = 0;          // 0 = mirror face off
    std::uint32_t mirrorSnapshotMs = 10000;
    // Fleet-recovery intake face (increment 3): receives full re-reports from
    // every World/gateway; recovery-phase exclusive (rejects new entrants) until
    // convergence (all reported or timeout)
    std::uint16_t recoveryPort = 0;        // 0 = recovery face off (binding port
                                           // 0 = kernel-assigned)
    std::uint32_t recoveryExpected = 0;
    std::uint32_t recoveryTimeoutMs = 5000;
    // Death-subscription face (machined -> Login): World/gateway process death
    // -> directory death-row window handling. machinedPort = 0 = both faces off
    std::string machinedHost = "127.0.0.1";
    std::uint16_t machinedPort = 0;
    std::uint64_t machinedComponentId = 0;  // subscriber identity (this
                                            // process's component id)
    std::uint32_t suspendWindowTicks = 30;  // keepalive window (main-loop
                                            // one-second ticks)
    // Death wire frames carry no gateway identity: explicit component -> gateway
    // mapping (bridging during the skeleton phase)
    std::map<std::uint64_t, std::uint32_t> gatewayByComponent;

    // Listening configuration
    std::string host = "0.0.0.0";
    uint16_t port = 9001;

    // M1 admission acceptance face (P4-4 batch item 1): linkrpc passive
    // endpoint, the accept side of the gateway admission RPC re-equipped with
    // link M1; 0 = face off (local build faces not wired to M1)
    uint16_t m1Port = 0;
    bool m1Enabled = false;
    std::string m1RouteJson = APOLLO_LOGIN_CONTRACT_ROUTE_JSON;

    // M1 service-registration acceptance face (L123 service-directory first
    // slice): Base/World dial in with bare 964 to register logical identity /
    // process incarnation / management address / compatibility / readiness.
    // Explicit opt-in (assembled when the CLI passes --service-register-port;
    // otherwise not assembled). port 0 = kernel-assigned (listenPort reads back
    // the actual port); the route table is shared with m1RouteJson.
    uint16_t serviceRegisterPort = 0;
    bool serviceRegisterEnabled = false;

    // Backend service addresses

    // M1 base client face (P4-4 batch item 3): the link side dialing the
    // base-app M1 acceptance face; 0 = face off
    // 0 = not assembled (absent RPC face = degradation seam throw). The route
    // table is shared with m1RouteJson
    uint16_t worldStoreM1Port = 0;
    std::string worldStoreM1Host = "127.0.0.1";

    // M1 OnlineDirectory client face (P4-4 batch item 4): dials the baseappmgr
    // control plane (AssignWorld landing adjudication); 0 = not assembled
    // (AssignWorld absent = degradation seam throw)
    uint16_t m1OnlineDirectoryPort = 0;
    std::string m1OnlineDirectoryHost = "127.0.0.1";

    // Default world to enter
    uint32_t initialWorldId = 1;
    uint64_t initialMapId = 1;
    uint64_t initialInstanceId = 1;
    uint64_t initialSpaceId = 1;

    // Gateway configuration
    std::vector<std::string> gatewayUrls = {
        "tcp://127.0.0.1:8888"
    };

    // Authentication configuration
    int maxLoginAttempts = 5;
    int lockoutDurationMs = 300000;  // 5 minutes

    // Test-user load gating: off by default in production, explicitly enabled
    // by a test-build macro
#ifdef APOLLO_LOGIN_ENABLE_TEST_USERS
    bool enableTestUsers = true;
#else
    bool enableTestUsers = false;
#endif

    // Session configuration
    int sessionTimeoutMs = 300000;   // 5 minutes

};

} // namespace login