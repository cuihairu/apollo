#pragma once

#include <string>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "world_app/world_types.hpp"

// Build-time default path for the contract route table JSON (CMake injects the
// generated artifact path; empty under a bare build = M1 endpoint assembly
// failure surfaces explicitly, with no implicit fallback).
#ifndef APOLLO_WORLD_APP_CONTRACT_ROUTE_JSON
#define APOLLO_WORLD_APP_CONTRACT_ROUTE_JSON ""
#endif

namespace world_app {

struct WorldAppConfig {
    std::uint32_t worldId = 1;  // Logical World ID the executor process belongs to
    // World management-side role (L104 close-out slice one): manager is the sole
    // accepting role (default). The executor side is handled by the cellServer
    // standalone entry (no longer delegated via --role=cell). See role_options.hpp
    // for parsing -- unknown/missing/cell entry are explicitly rejected; the
    // management/executor duty split follows the P2 design, and role is recorded
    // first (visible in logs/config, never silently dropped).
    std::string role = "manager";
    // Squad instance capacity (P2): upper bound on the number of independent
    // Instances this World can host concurrently.
    std::size_t maxInstances = 16;
    // Squad capacity reservation bridge value (D11 issuer=Base batch two;
    // 04 §4.3 S03 slot semantics): the original per-cell squad slot headroom
    // (974 application accounting surface); the ledger hold deducts on its own.
    // Bridge contract -- real self-reported capacity is swapped in with the S03
    // landing batch (967 family self-reported values).
    std::int32_t squadSlotsPerCell = 64;
    // Reservation expiry window (975 expires_at = now + window; the whole batch is
    // reclaimed if unconsumed at expiry; same order of magnitude as the
    // admission credential TTL of 5min).
    std::uint64_t squadGrantWindowMs = 300000;
    // Issuer=Base acceptance reroute (04 §4.3 batch ④), cell-side flag: launch
    // no longer self-signs admission credentials -- the cell sends 972
    // squad_validation_request upstream (over the registration connection) and
    // consumes the wire credentials pushed down as 976 in enter admission.
    // false (default) = self-sign semantics unchanged (zero regression).
    bool squadCredentialsViaBase = false;
    // Same batch, World-side relay routing: the Base squad peer's dial-in
    // self-name (default "base-squad-<id>", WorldSquadClientConfig.self_name).
    // 972 from cells relays to this peer; 973/976 from this peer route back to
    // the requesting cell by request_id. Empty = relay face dormant (972 intake
    // counted and dropped -- the default single-machine shape stays unchanged).
    std::string squadValidationBasePeer;
    // Listen configuration
    std::string host = "0.0.0.0";

    // net M1 receiving end (M1 upper-layer wiring batch 2b-ii; from 2b-iii on, the
    // sole acceptance entry of WorldApp): an InterServerLink passive endpoint
    // through which the gateway delivers cell intents (924-928)
    uint16_t m1Port = 9101;
    std::string m1RouteJson = APOLLO_WORLD_APP_CONTRACT_ROUTE_JSON;
    // Process epoch pass-through (§5.7; 0 = process self-mints) -- real processes
    // do not configure it (self-minting already differs); same-process simulated
    // replacement (e2e) injects a different epoch here.
    std::uint64_t m1AuthorityEpoch = 0;

    // cell-role registration dial-out (L101 sub-slice; contract 960/961): after
    // startup, actively dial the owning World's M1 acceptance surface to register
    // (logical ID + startup epoch + advertised surface). port = 0 = no
    // registration (default single-machine manager shape; absent config surface
    // is silent).
    std::string registerHost;
    std::uint16_t registerPort = 0;
    // Logical cell ID (must be non-zero when registration is on; PID/IP are not
    // identities -- restart keeps the same ID and changes the epoch).
    CellExecutorId cellId = 0;
    // Process-avatar epoch in milliseconds (L132 settlement ID simulated epoch
    // domain): self-minted at load_cell_config load time (steady_now_ms, always
    // increases across restarts); the 960 registration epoch (969 avatar
    // adjudication) shares the same source as the settlement ID salt -- minting
    // each separately would diverge. 0 = not minted (registration surface keeps
    // its self-mint fallback as before).
    std::uint64_t startEpochMs = 0;

    // login service registration dial-out (L123 dial-out sub-slice, manager role):
    // after startup, proactively register the logical identity with the
    // loginServer service registration surface (964/965) (kind=World,
    // logical_id=worldId, epoch self-minted/injected). port = 0 = no registration
    // (silent in the default single-machine shape; assembly failure degrades to
    // a warning without blocking startup, same as the cell registration surface
    // convention).
    std::string serviceRegisterHost;
    std::uint16_t serviceRegisterPort = 0;

    // Registry expiry window in milliseconds (L101 heartbeat batch, manager-side
    // unilateral adjudication): a registered entry whose last-heard
    // (registered_at_ms, refreshed on each acceptance) is not refreshed within
    // the window is removed whole -- the cell-side periodic heartbeat (960
    // resend) keeps it alive. 0 = never expires (no difference when the
    // single-machine shape has no registration surface; removing cells 30s
    // after all of them stop sending is the default policy).
    std::uint64_t cellExpiryMs = 30000;

    // Mixed-version compatibility-range whitelist (960 version/compatibility
    // adjudication slice, L109 compatibility-range whitelist surface): a cell's
    // declared 960 compat projection is accepted only if it falls within
    // "this process's projection ∪ whitelist" (the version side of §4.3 "World
    // verifies ownership, version and identity"; during upgrades/mixed-version
    // operation, cells declaring an older projection may coexist with a newer
    // World). Empty = accept only this process's projection (current semantics:
    // the declared value must equal contract_compat_projection() to be accepted,
    // otherwise reject with 961 code 5). Whitelist entries are FNV-1a projection
    // values of the contract schema (same contract as 960 compat), non-zero; a 0
    // entry is ignored (undeclared/unverifiable semantics unchanged).
    std::vector<std::int64_t> compatWhitelist;

    // Startup credential attestation (L109 authenticated-credential surface,
    // manager-side): the credential a cell self-reports on registration (960)
    // must be byte-identical to this value to be accepted -- the deployer
    // injects APOLLO_REGISTER_TOKEN into the process environment shared by World
    // and cell (machined fork+execvp or a same-source startup script
    // pass-through), rejecting cells that hold no credential or a wrong one
    // (forged registration). Empty = authentication off (same convention as
    // 944/952/956 bare-frame acceptance; any credential value is accepted,
    // including undeclared). The credential never enters a public log; a
    // non-empty config while the cell reports nothing = reject with 961 code 6.
    // The transport channel is an environment variable (not the command line /
    // /proc cmdline -- processes on the same machine can read the command line,
    // and a machined exec failure will not print its value).
    std::string registerToken;

    // Declared capability bits (capacity declaration adjudication, cell side,
    // L134 real multi-cell allocation batch): the capability bit mask the cell
    // reports with 960, passed through by host assembly from
    // CellRegisterConfig.capabilities (CLI --declare-capabilities). On the World
    // side, every space's needs in assignSpaces must be fully covered by this
    // value for the cell to be eligible to claim it (world_space_assign
    // capability_fit -- needs=0 imposes no requirement, current semantics
    // unchanged). 0 = undeclared (claims only Spaces with needs=0; first-ready
    // wins exclusively in multi-cell mode -- the default single-cell shape is
    // unchanged).
    std::int32_t declaredCapabilities = 0;

    // Epoch tombstone journal (L101 management-log slice, manager-side):
    // append-only text lines `cell_id|start_epoch`; on load, take each cell's
    // maximum value to rebuild the high-water mark. Empty = off (current
    // in-memory watermark, forgotten on restart); when configured, each
    // acceptance appends to disk, so isolation of old executors holds across
    // restarts.
    std::string worldJournalPath;

    // cell-side link-loss grace window in milliseconds (L101 link-loss policy
    // slice): when the registration link is down beyond the window, freeze the
    // kernel (stop simulation + close the acceptance gate -- §4 link-loss
    // policy; unfreeze only upon a 961 re-review acceptance). 0 = never freeze.
    // The default 15000 tolerates 3 heartbeat beats (default 5000) and is
    // shorter than the 30000 expiry window -- the cell self-freezes first, the
    // World removes it afterwards.
    std::uint64_t linkGraceMs = 15000;

    // World process startup time (steady milliseconds). Injected during manager
    // assembly; used as the re-registration window basis when journal loading
    // lacks historical timestamps -- shares the same monotonic domain and the
    // same adjudication window as registered_at_ms and cellExpiryMs, so no
    // second expiry contract is introduced.
    std::uint64_t bootAtMs = 0;

    // Space allocation pool (L101 allocation surface first slice, manager-side):
    // Spaces in the pool are allocated to registration-eligible cells --
    // eligible = ready, not self-reporting drained, not unilaterally scaled down
    // by the World, and declaring capabilities that cover this Space's needs
    // (capacity declaration adjudication); if a lower-loaded eligible candidate
    // exists in the same window, it yields; a Space with no eligible candidate
    // stays in the pool unclaimed (world-cell-management §5 "explicitly reject
    // when there is no capacity" -- never forced onto an ineligible cell just to
    // fill a slot), and later registrations do not reallocate (rebalancing,
    // reclamation, topology version follow L108). Empty = allocation off (default
    // single-machine shape unchanged).
    struct SpaceSlot {
        std::uint64_t space_id = 0;
        // Capability bit requirement (capacity declaration adjudication): the
        // 960 capabilities declared by a cell must cover all bits of this mask
        // for it to be eligible to claim the Space; 0 = no requirement (any
        // eligible cell may claim it, including undeclared capabilities=0 --
        // current semantics).
        std::int32_t needs = 0;
    };
    std::vector<SpaceSlot> assignSpaces;

    // Base business acceptance surface (P1 settlement migration in): the
    // settlement ledger write = the returned business request dials the base
    // store M1 surface (958/959). port = 0 = surface closed (settlement
    // pending-account degraded mode -- after the L19 data-ownership switch the
    // World has no anchor resolver). With multiple Bases, this endpoint = the
    // single-Base backstop (falls here when directory resolution is absent or
    // the endpoint is undeclared).
    std::string baseBusinessHost = "127.0.0.1";
    std::uint16_t baseBusinessPort = 0;

    // Settlement directory resolution surface (D12 per-Base settlement routing):
    // the cell settlement surface dials the OnlineDirectory M1 control surface
    // (917/918) to resolve the owning Base endpoint per player (the login
    // dial-out endpoint is formed per landing point). port = 0 = no resolution --
    // always take the single-Base backstop (zero regression against current
    // semantics).
    std::string settlementDirectoryHost = "127.0.0.1";
    std::uint16_t settlementDirectoryPort = 0;

    // Settlement credential directory (L67 dedup-credential surface production
    // wiring): persistent commit of (squad, player, score) credentials -- reloaded
    // and backfilled on restart within the settle/release crash window, so a
    // replay never double-books. Empty = no persistence (credentials live only
    // in process memory, degraded mode).
    std::string settlementCredentialDir;

    // Settlement recovery record directory (D13 sole settlement and recovery
    // record surface): a persistent intent record keyed by stable settlement ID
    // -- pending as soon as the account opens, per-player confirmations written
    // along with each ledger write, deleted only after all required confirmations
    // are complete; a failed cancellation is marked cancelled. Empty = no
    // persistence (degraded mode).
    std::string settlementRecordDir;

    // Periodic re-drive cadence (D13 #1 deferred Base recovery backfill,
    // 2026-11-23): pending records are re-driven on game beats at this interval
    // (members whose intent is known but unconfirmed get 958 resent; the Base
    // dedup ring is the backstop against double-booking) -- pending accounts
    // whose Base was unreachable at startup scan no longer rely on a restart
    // for backfill. Beats where the Base link is not up (dial peerUp=false) are
    // skipped without advancing the cadence; 0 = disabled (startup scan runs
    // only once).
    int settlementRedriveMs = 30000;

    // Space configuration
    std::string spaceName = "main_world";
    float spaceWidth = 1000.0f;
    float spaceHeight = 1000.0f;
    float gridSize = 100.0f;

    // AOI configuration
    float viewRadius = 200.0f;

    // Multi-Space declaration surface (L100): additional Spaces assembled during
    // the cell process startup window (besides the default Space 1, one scene +
    // route per Space, Instance-less -- instances are created by the gameplay
    // instance flow). Geometry follows the global size fields above; map asset
    // references share the single registered asset. Repeated declaration is
    // idempotent (add_space contract); the CLI entry separately rejects
    // duplicate/illegal ids.
    struct SpaceDecl {
        std::uint64_t space_id = 0;
        std::string name;
    };
    std::vector<SpaceDecl> spaces;

    // Internal status Dashboard (DASH-1, user directive 2026-11-02): an embedded
    // HTTP status page, disabled by default (port 0 = not assembled, no port
    // occupied). host binds loopback only by default; an unset token = no
    // authentication, while a set token requires Authorization: Bearer <t> on
    // every route.
    std::string dashboardHost = "127.0.0.1";
    std::uint16_t dashboardPort = 0;
    std::string dashboardToken;

    // Tick configuration
    int tickRateMs = 50;  // 20 ticks per second

    // Script host (scripting-lua §2/§5.1): startup load order = handler surface
    // → contract → boot source (the contract load gate requires the handler to
    // be in place first, so the boot source can read contract globals). An empty
    // path per file = do not load; any step failing to load/assemble does not
    // stop the process (faults go through the runtime event surface, the cell
    // keeps serving).
    std::string scriptHandersFile;
    std::string scriptContractFile;
    std::string scriptBootFile;

};

} // namespace world_app
