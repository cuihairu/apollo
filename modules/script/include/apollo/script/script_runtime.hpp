// ScriptRuntime sandbox host (scripting-lua.md §2/§4/§6, first batch).
//
// Delivered surface:
//   - one lua_State per state (§2: one state per logical thread, no cross-locking)
//   - standard library whitelist (base/string/table/math/utf8/coroutine; io/os/debug disabled)
//   - dangerous base surface removed (dofile/loadfile/collectgarbage forbidden; load accepts text only)
//   - instruction budget (COUNT hook coarse check every 10k steps, abort current call on exceed)
//   - memory limit (custom allocf, reject allocations over the limit)
//   - pcall isolation (errors classified into fault events, no process crash, state stays usable)
//   - named module injection (§4.1 startup injection via register_module, the only channel)
//
// Delivered surface: bytecode cache (§3.5 manifest triple verification, fallback to
// source compilation), attach debugging (§7.1).

#pragma once

#include "apollo/script/lua_bytecode_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <lua.hpp>

namespace apollo {
namespace script {

struct ScriptConfig {
    // Instruction budget per call (0 = unlimited). Design §6: per-state
    // per-frame budget - frame-level enforcement belongs to the §5.2 hook-window
    // batch; this batch carries per-call semantics.
    std::uint64_t instruction_budget = 100000;
    // Per-state memory limit (0 = unlimited). Over the limit -> reject new
    // allocations (Lua turns this into a memory error).
    std::size_t memory_limit_bytes = 8u << 20;
    // §6.1 module circuit breaker (W/M/Q configured at startup, not hardcoded):
    // M FAULTs within a sliding window of W ticks -> quarantine for Q ticks;
    // another FAULT from a half-open probe doubles quarantine, capped at max.
    std::uint64_t breaker_window_ticks = 1000;
    std::uint32_t breaker_fault_limit = 3;
    std::uint64_t breaker_quarantine_ticks = 600;
    std::uint64_t breaker_max_quarantine_ticks = 4800;
    // §7.1 attach eval: per-tick call cap (0 = unlimited) and result-string size cap.
    std::uint32_t debug_eval_max_per_tick = 8;
    std::size_t debug_eval_result_max = 4096;
    // §6.1 WARN soft threshold (percentage of budget, default 80; 0 = disable WARN).
    std::uint32_t warn_threshold_percent = 80;
    // §8 async: default timeout for services without an explicit timeout
    // (ms, 0 = unlimited); coroutine age threshold (in ticks, 0 = disable leak
    // detection - aged-out coroutines are flagged leaked in the listing).
    std::uint64_t async_default_timeout_ms = 5000;
    std::uint64_t async_leak_threshold_ticks = 0;
    // §3.2 path to persist the current version pointer (patch-directory version
    // manifest; empty = disabled, no write on swap/rollback). Set by the control
    // plane; see module_version_store for host-side read/write discipline.
    std::string version_store_path;
};

struct ScriptFaultEvent {
    enum class Kind {
        kSyntax,           // compile error (including binary chunk rejection)
        kRuntime,          // runtime error
        kMemoryLimit,      // memory limit exceeded
        kInstructionBudget, // instruction budget exceeded
        kWarnBudget,       // §6.1 WARN: a single call uses >= 80% of budget (256-tick debounce)
        kCircuitTripped,   // §6.1 TRIP: module quarantine
        kCircuitRecovered, // §6.1 quarantine lifted (half-open cleared / hot reload / rollback)
    };
    Kind kind;
    std::string chunk;    // source name (chunkname / module name / handler name)
    std::string message;  // error string
    // §6.1 structured fields (closed set; filled uniformly by the engine,
    // downstream routes by field without parsing text).
    std::uint64_t ts_wall_ms = 0;  // wall-clock dual-write (clock-and-time §7 discipline)
    std::uint64_t tick = 0;        // host tick (fed via set_tick)
    std::uint64_t consumed = 0;    // instruction consumption this call (10k-step quantization)
    std::uint64_t budget = 0;      // configured budget (0 = unlimited)
};

struct ScriptStats {
    std::uint64_t calls = 0;
    std::uint64_t faults = 0;
    std::uint64_t fault_syntax = 0;
    std::uint64_t fault_runtime = 0;
    std::uint64_t fault_memory = 0;
    std::uint64_t fault_budget = 0;
    std::uint64_t instructions = 0;   // coarse approximation (accumulated in 10k steps)
    std::uint64_t reload_success = 0;  // §3.2 successful swaps
    std::uint64_t reload_failed = 0;   // §3.2 rejected swaps (compile / smoke / dependencies)
    std::uint64_t attr_hook_calls = 0;             // §5.1 hook invocations
    std::uint64_t attr_hook_skipped_whitelist = 0; // §5.1 skipped (outside whitelist)
    std::uint64_t attr_hook_skipped_budget = 0;    // §5.2 skipped (budget exhausted)
    std::uint64_t attr_hook_faults = 0;            // §5.1 hook errors (original value preserved)
    std::uint64_t circuit_rejects = 0;             // §6.1 calls short-circuit-rejected while quarantined
    std::uint64_t budget_warns = 0;                // §6.1 WARN events after debounce
    std::uint64_t debug_evals = 0;                 // §7.1 attach eval count
    std::uint64_t cache_hits = 0;                  // §3.5 bytecode cache hits
    std::uint64_t cache_misses = 0;                // §3.5 cache misses (fallback to source)
    std::uint64_t async_requests = 0;              // §8 async.call accepted
    std::uint64_t async_completed = 0;             // §8 completed normally and resumed
    std::uint64_t async_failed = 0;                // §8 terminated on service-side failure
    std::uint64_t async_timeouts = 0;              // §8 terminated on timeout
    std::uint64_t async_cancelled = 0;             // §8 cooperative cancellation
    std::uint64_t async_invalid = 0;               // §8 terminated on re-validation failure
    std::uint64_t async_late = 0;                  // §8 late / orphaned completions discarded
};

// §3.1 module = Lua source + metadata declared in the header comment
// (name/version/deps).
struct ModuleSpec {
    std::string name;
    std::uint64_t version = 0;
    std::vector<std::string> deps;
};

// §7.2 read-only snapshot of Lua state (detection primitive stays in-process;
// aggregation/presentation belongs to a later observability batch). Call at
// owning-thread tick boundaries (same window discipline as §7.1 eval).
struct LuaGcState {
    std::size_t used_bytes = 0;   // host allocf count (authoritative for limit enforcement)
    std::size_t limit_bytes = 0;  // 0 = unlimited
    std::size_t lua_gc_kib = 0;   // GC's own view (LUA_GCCOUNT)
    std::size_t gc_pause = 0;     // incremental-mode parameters (LUA_GCPARAM read-only query)
    std::size_t gc_stepmul = 0;
    std::size_t gc_stepsize = 0;
    bool gc_is_running = false;
};

// Hot-swap audit record (§7.2: which version each module runs in production
// and how it got there; a rejected load is also an event - failures are
// recorded too).
struct LuaReloadRecord {
    std::string name;
    std::uint64_t from_version = 0;  // 0 = first load
    std::uint64_t to_version = 0;
    std::uint64_t tick = 0;          // host-fed tick (set_tick)
    bool success = false;
    std::string reason;              // rejection reason (truncated to 256 chars); empty on success
};

// Read-only snapshot of top-level module env values (depth 1, raw traversal +
// typed get - no metamethods, no in-place numeric conversion; overlong values
// truncated).
struct LuaEnvSnapshot {
    bool found = false;              // false if module name is absent from globals
    bool truncated = false;          // flag set when truncated at the entry cap
    std::vector<std::pair<std::string, std::string>> entries;
};

// §7.3 performance attribution buckets (second role of the COUNT hook's dual
// duty: bucket instruction counts on cost already paid in the hook, take
// wall-clock measurements at the host call boundary - no new hot-path
// mechanism).
struct ProfileBucket {
    std::string chunk;               // attribution key: chunk name / module name / handler dotted path
    std::uint64_t calls = 0;
    std::uint64_t instructions = 0;  // coarse approximation (10k-step quantization, same terms as stats)
    std::uint64_t wall_us = 0;       // host-side wall-clock accumulation (steady clock, microseconds)
};

// §7.3 state-surface record of over-budget events (infinite-loop detection:
// instruction-budget abort - which chunk, this call's consumption, configured
// budget; the ScriptFaultEvent is still emitted in the same beat).
struct OverBudgetRecord {
    std::string chunk;
    std::uint64_t tick = 0;
    std::uint64_t consumed = 0;
    std::uint64_t budget = 0;
};

// §8.2 async handoff object (a message, not a future - no lua_State reference
// held across yield; typed single-value snapshot shared by arguments and
// completion; rich payloads such as DB row sets are composed by the consuming
// batch on top of single-value semantics).
struct LuaValue {
    enum class Type { kNil, kBool, kInt, kDouble, kString };
    Type type = Type::kNil;
    bool b = false;
    std::int64_t i = 0;
    double d = 0;
    std::string s;
    static LuaValue nil() { return {}; }
    static LuaValue of_bool(bool v) {
        LuaValue x; x.type = Type::kBool; x.b = v; return x;
    }
    static LuaValue of_int(std::int64_t v) {
        LuaValue x; x.type = Type::kInt; x.i = v; return x;
    }
    static LuaValue of_double(double v) {
        LuaValue x; x.type = Type::kDouble; x.d = v; return x;
    }
    static LuaValue of_string(std::string v) {
        LuaValue x; x.type = Type::kString; x.s = std::move(v); return x;
    }
};

// §7.2 coroutine listing row (§8.2 coroutine registry = data source): status,
// suspend reason, pending request, age-out (leak detection). running/normal are
// transient during resume and invisible at the owning thread's snapshot point -
// the listing presents suspended/ready plus lazily swept terminal states.
struct LuaCoroutineInfo {
    std::uint64_t handle = 0;
    std::string status;                  // "suspended" (await/yield) / "ready"
    std::string suspend_reason;          // "await <service>" / "yield" / ""
    std::string origin;                  // attribution key: module:func / coroutine.create|wrap
    std::uint64_t born_tick = 0;
    std::uint64_t age_ticks = 0;
    std::uint64_t pending_request = 0;   // 0 = no pending request
    std::uint64_t timeout_ms = 0;        // timeout config while awaiting
    bool leaked = false;                 // aged out (async_leak_threshold_ticks hit)
};

// §8.2 L0 execution-layer service registration point (Redis/DB/cross-server
// plugged in by their own batches): return on acceptance (real IO belongs to
// execution-layer threads / async clients), call complete_async/fail_async on
// completion from any thread - not blocking the owning thread is a tick hard
// line.
using AsyncHandler = std::function<void(std::uint64_t request_id,
                                        const std::vector<LuaValue>& args)>;

// §3.2 Phase A artifact: compile + evaluate + smoke in a separate preparation
// sandbox (the host chooses the thread - control plane calls serially); commit
// does an O(1) table swap at the owning thread's tick boundary.
struct PreparedModule {
    std::string name;
    std::uint64_t version = 0;
    std::vector<std::string> deps;
    // Output of our own lua_dump pipeline (strip=0, same terms as
    // lua_precompile). commit uses "b" loading (Lua self-checks the artifact
    // header signature) plus hash handoff integrity verification; it does not
    // go through sandbox `load`.
    std::vector<std::uint8_t> bytecode;
    std::uint64_t bytecode_hash = 0;  // guards against substitution / artifact mix-up (fnv1a64, §3.5 terms)
    std::string error;                // non-empty = prepare failed (raw reason)
    bool ok() const { return error.empty(); }
};

class ScriptRuntime {
public:
    // §5.1 hook payload: snapshot copy on the C++ side (int64 pairs), lock-free
    // - all on the owning thread.
    struct AttrChange {
        std::uint64_t entity;
        std::uint64_t attr_id;
        std::int64_t old_value;
        std::int64_t new_value;
    };

    explicit ScriptRuntime(ScriptConfig config = {});
    ~ScriptRuntime();

    ScriptRuntime(const ScriptRuntime&) = delete;
    ScriptRuntime& operator=(const ScriptRuntime&) = delete;

    // Single cold-path sink for fault events (§6.1): if unset, only counted.
    void set_fault_sink(std::function<void(const ScriptFaultEvent&)> sink);

    // §4.1 startup injection: attach named module tables to globals
    // (whitelist-based, no automatic reflection).
    void register_module(const char* name, const luaL_Reg* funcs);
    // §4.1 module injection with host context: one lightuserdata upvalue per
    // function (lua_upvalueindex(1) = ctx); module functions obtain the host
    // handle through it (no global state).
    void register_module_ctx(const char* name, const luaL_Reg* funcs, void* ctx);

    // §3.2 hot swap: the module source must return a table. Compile + smoke
    // (smoke()) run on a shadow stack; only when all pass is _G[name] swapped
    // atomically (Phase B); any failure leaves the old table untouched.
    bool swap_module(const ModuleSpec& spec, const std::string& source);
    // §3.2 Phase C: restore the frozen area to the active area (one rollback
    // per swap).
    bool rollback_module(const std::string& name);

    // §3.2 Phase A (worker-thread preload): compile + evaluate + smoke finish
    // in a separate preparation sandbox (the owning thread pays no parse or
    // self-check cost - the host dispatches this method to a worker thread;
    // control-plane serial discipline: prepare/commit never concurrent). The
    // preparation mirror accumulates in topological order: dependency modules
    // must be prepared first (modules swapped outside the preparation surface
    // are absent from the mirror and reported as missing dependencies).
    // Returns !ok with the raw reason (compile / evaluate / smoke / missing
    // dependency); does not throw.
    PreparedModule prepare_module(const ModuleSpec& spec, const std::string& source);
    // §3.2 Phase B (tick boundary, O(1)): load prepared artifact -> evaluate ->
    // atomic table swap. Smoke is not rerun (already checked during preparation;
    // repeating self-checks would spend what Phase A saved in Phase B);
    // dependency presence, swap atomicity, frozen area / breaker accounting
    // cleanup / onReload follow the same path as swap_module.
    bool commit_module(const PreparedModule& prepared);

    bool has_module(const char* name) const;
    std::uint64_t module_version(const std::string& name) const;  // returns 0 if no such module
    std::map<std::string, std::uint64_t> active_modules() const;  // §7.2 version matrix
    // §3.2 current version pointer: read the persistent manifest (the one
    // written on swap/rollback) so the control plane can load the latest known
    // healthy version on restart. Empty path = disabled (returns empty map).
    std::map<std::string, std::uint64_t> current_version_manifest() const;

    // ModuleReloaded broadcast (script-side onReload hook re-registers
    // subscriptions).
    void set_reload_listener(std::function<void(const char*, std::uint64_t)> listener);

    // §7.2 read-only state introspection (owning thread; no callable Lua
    // functions, no value mutation).
    [[nodiscard]] LuaGcState gc_state() const;
    // Hot-swap audit ring (including rejected loads; capped at
    // kReloadHistoryCap entries, oldest dropped on overflow).
    [[nodiscard]] const std::deque<LuaReloadRecord>& reload_history() const {
        return reload_history_;
    }
    // Snapshot of top-level module env values (max_entries = entry cap; 0
    // always returns not-found).
    [[nodiscard]] LuaEnvSnapshot env_snapshot(const char* module,
                                              std::size_t max_entries) const;

    // §7.3 attribution snapshot (returned by copy, keys in chunk-name
    // lexicographic order; call at owning-thread tick boundaries).
    // MetricRegistry / presentation aggregation belongs to a later observability
    // batch.
    [[nodiscard]] std::vector<ProfileBucket> profile_snapshot() const;
    // §7.3 over-budget event ring (capped at 64 entries, oldest dropped).
    [[nodiscard]] const std::deque<OverBudgetRecord>& over_budget_history() const {
        return over_budget_history_;
    }
    void profile_reset();

    // §5.1 attribute hook: register global function
    // onAttrChanged(entity, attr, old, new) -> integer (nil/non-integer = no
    // modification); returns false if the global name does not exist;
    // rehooking replaces the reference.
    bool set_attr_hook(const char* global_name);
    void clear_attr_hook();
    // §5.1/§5.2 hook window: skip-and-count for entries outside the whitelist;
    // skip the rest once the frame budget is exhausted (reset_attr_frame
    // restores it next frame); hook errors preserve the original value and
    // record a fault, state stays usable.
    void run_attr_hook_window(std::vector<AttrChange>& changes,
                              const std::vector<std::uint64_t>& whitelist,
                              std::uint64_t frame_instruction_budget);
    void reset_attr_frame();

    // Compile + execute (pcall isolation). Failures record a fault and return
    // false; the state stays usable.
    bool call_string(const char* chunk, const std::string& source);
    // Call an already-defined global function (no args, no return).
    bool call_global(const char* func);

    void set_global_string(const char* name, const std::string& value);
    std::string get_global_string(const char* name);  // returns "" if missing/not a string
    bool get_global_bool(const char* name);           // returns false if missing/not a boolean

    // Reset the per-frame budget (§6 frame semantics; idempotent under per-call
    // budgets).
    void reset_budget();

    // §6.1 module circuit breaker: the host feeds the current tick on every
    // tick (both breaker window and quarantine are measured in ticks).
    void set_tick(std::uint64_t tick) { tick_ = tick; }
    [[nodiscard]] std::uint64_t current_tick() const { return tick_; }
    // §3.2 Phase C canary observation surface: number of faults attributed to
    // this module since since_tick (recorded on the call_module path;
    // independent of the breaker sliding window - canary window N is a
    // control-plane parameter).
    [[nodiscard]] std::uint64_t module_faults_since(const std::string& module,
                                                    std::uint64_t since_tick) const;
    // Module handler call (no args, no return, faults attributed to the
    // module): during quarantine short-circuit and return false (no Lua
    // entry); at half-open expiry allow one probe - success clears the
    // account, another FAULT doubles quarantine (capped at max); hot reload /
    // rollback clear it automatically (new version, new account).
    bool call_module(const std::string& module, const char* func);
    // §7.2 state-surface subset: quarantine list and remaining ticks.
    [[nodiscard]] bool is_quarantined(const std::string& module) const;
    [[nodiscard]] std::uint64_t quarantine_remaining(const std::string& module) const;
    [[nodiscard]] std::map<std::string, std::uint64_t> quarantined_modules() const;

    // §6.1 persistence of breaker/debounce state (guards against the bad-version
    // crash loop: bad modules stay quarantined after restart, WARN debounce
    // windows continue across restarts). Export contains only quarantined
    // entries plus the debounce ledger; import swaps the surface atomically,
    // and a format mismatch (magic/version/truncation/trailing bytes) returns
    // false with state unchanged.
    [[nodiscard]] std::vector<std::uint8_t> export_breaker_state() const;
    bool import_breaker_state(const std::vector<std::uint8_t>& blob);

    // §3.4 contract table load (contract.lua, both server forms emitted by
    // apollo_gen in the same batch): compile -> structure check (routes
    // required) -> route integrity gate (reject the swap if bin has a handler
    // but Lua does not) -> atomically swap _G["contract"] and the C++ data
    // surface; any failure leaves the old table untouched.
    bool load_contract(const std::string& source);
    [[nodiscard]] std::uint64_t contract_version() const { return contract_version_; }
    [[nodiscard]] const std::map<std::uint32_t, std::string>& contract_routes() const {
        return contract_routes_;
    }
    // §3.4 data-driven write whitelist: feed directly to run_attr_hook_window
    // (replaces a host-supplied whitelist).
    [[nodiscard]] const std::vector<std::uint64_t>& contract_write_whitelist() const {
        return contract_whitelist_;
    }
    // Contract route dispatch: id -> handler (global function or module.func
    // dotted path). Unregistered id / unreachable handler / execution error
    // all return false.
    bool call_route(std::uint32_t msg_id);
    // Contract route dispatch with args: each value in args becomes a handler
    // argument (host -> script value-passing surface, the channel for client
    // messages entering the Lua consumer). Other semantics match call_route.
    bool call_route_args(std::uint32_t msg_id, const std::vector<LuaValue>& args);

    // §7.1 attach eval: submitted through the single admin entry point,
    // invoked by the host at an owning-thread tick boundary at its discretion.
    // Same sandbox surface (whitelist/budget/memory limit all enforced);
    // expressions first, statements as fallback; result string truncated
    // (debug_eval_result_max) and per-tick rate limited (to avoid flooding the
    // control channel). On failure result = raw error text (rate-limit /
    // syntax / runtime error - for receipt and audit consumption).
    bool eval_debug(const std::string& source, std::string& result);

    // ---- §8 async foundation (L1 handoff + L2 coroutine surface; L0 execution
    // layer = host-registered services) ----

    // Service registration (later registration with the same name overrides);
    // timeout_ms = 0 uses the config default.
    void register_async_service(const char* name, AsyncHandler handler,
                                std::uint64_t timeout_ms = 0);
    // Launch a business handler as a coroutine (§8.2 L2: synchronous appearance
    // on the script side); short-circuits during breaker quarantine like
    // call_module. Returns false = error at startup (missing module/handler or
    // error in the first segment); suspension (including await) returns true.
    bool call_coroutine(const std::string& module, const char* func);
    // Completion delivery (callable from any thread; once enqueued,
    // drain_async resumes uniformly at a tick boundary - §8.2 handoffs are
    // messages, not futures). fail_async = service-side failure.
    void complete_async(std::uint64_t request_id, const LuaValue& value);
    void fail_async(std::uint64_t request_id, std::string error);
    // Tick-boundary debug point (invoked at the host's discretion): timeout
    // sweep + completion delivery (validator -> resume). IO/DB threads never
    // touch lua_State (§8.3 rule 1).
    void drain_async();
    // Cooperative cancellation (§8.3 rule 3): pending coroutines terminate
    // with a cancellation error on the next drain; running ones are not killed
    // forcibly - after natural completion the effect takes hold at the next
    // suspend point.
    void cancel_pending(const char* reason);
    // Re-validate before resume injection (§8.3 rule 2; unset = always pass;
    // the scene-wiring batch attaches entity/session/scene checks, and a failed
    // check terminates with an error instead of injecting a zombie result).
    void set_async_validator(std::function<bool(const LuaCoroutineInfo&)> validator);
    // §7.2 coroutine listing (terminal entries are lazily swept; call at
    // owning-thread tick boundaries).
    [[nodiscard]] std::vector<LuaCoroutineInfo> coroutine_snapshot();

    std::size_t memory_used() const;
    const ScriptStats& stats() const { return stats_; }

    // For binding surfaces in later batches (attribute hook / contract table);
    // not relied on by this batch's tests.
    lua_State* raw() { return L_; }

    // alloc/hook callback bridges (do not call directly).
    void release_bytes(std::size_t n);
    void acquire_bytes(std::size_t n);
    bool exceeds_limit(std::size_t delta) const;
    std::uint64_t& fault_memory_counter();
    void tick_instructions(lua_State* L, lua_Integer step);

private:
    bool run_chunk(const char* chunk, const std::string& source);
    // §3.5 cache load surface: take the "b" branch only when all three manifest
    // fields (source hash / bytecode hash / format signature) pass; any failure
    // (including missing/corrupt file) falls back to source "t" compilation.
    // Read-only at runtime - artifacts are written exclusively by the build
    // pipeline (lua_precompile).
    int load_source(const char* chunk, const std::string& source, bool& used_cache);
    void fault(ScriptFaultEvent::Kind kind, const char* chunk, const std::string& msg);
    ScriptFaultEvent::Kind classify(int rc, const std::string& msg) const;
    void breaker_on_fault(const std::string& module, bool probing);
    void breaker_on_success(const std::string& module);
    // §6.1 clear accounting on hot reload / rollback (if quarantined, emit a
    // RECOVER event before erasing state).
    void breaker_clear(const std::string& module, const char* reason);

    // Single event exit point: fill structured fields
    // (wall/tick/consumed/budget) then hand to the sink; does not touch the
    // fault counter (shared by fault(), WARN and TRIP).
    void send(ScriptFaultEvent&& e);
    // §6.1 WARN: a single call uses >= 80% of budget without exceeding it;
    // debounced per chunk over 256 ticks.
    void warn_check(const char* chunk, std::uint64_t consumed);
    // §3.4 handler reachability check (global name or a one-level module.func
    // dotted path); on success leaves the function on top of the stack (caller
    // pops it), on failure returns false and restores the stack.
    bool resolve_handler(const std::string& handler);
    // §3.2 table-swap tail (top of stack = verified new table): registry ref +
    // atomic _G swap + frozen area + breaker accounting cleanup + reload audit
    // + broadcast + onReload hook. Shared by swap_module and commit_module
    // (the O(1) landing point of Phase B).
    bool finish_module_swap_(const ModuleSpec& spec, std::uint64_t prev_version);
    // §3.2 write-back of the current version pointer (whole-table
    // read-modify-write + atomic rename; empty path = disabled).
    void persist_current_version_(const std::string& name, std::uint64_t version);
    // §3.2 Phase A preparation sandbox (created lazily, separate lua_State with
    // the same config): module tables live in the preparation mirror for
    // prepare's dependency topological check. Control plane calls serially, no
    // internal locking.
    std::unique_ptr<ScriptRuntime> preparer_;

    // §6.1 little-endian encoding primitives for persistence (internal to this
    // class only).
    static void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v);
    static void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v);
    static void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v);
    static void put_str(std::vector<std::uint8_t>& out, const std::string& s);
    // §7.2 hot-swap audit recording (drops the oldest within the ring cap).
    void record_reload(const std::string& name, std::uint64_t from_version,
                       std::uint64_t to_version, bool success, std::string reason);
    // §7.3 call-boundary recording (chunk, this call's instruction consumption,
    // wall-clock us).
    void profile_record(const char* chunk, std::uint64_t instructions,
                        std::uint64_t wall_us);

    // ---- §8 async foundation internals ----
    // §8 service table + coroutine registry (exclusive to the owning thread).
    struct AsyncService {
        AsyncHandler handler;
        std::uint64_t timeout_ms = 0;
    };
    struct CoroutineEntry {
        lua_State* thread = nullptr;
        int thread_ref = LUA_NOREF;      // registry anchor
        std::string origin;
        std::string module;              // owning module (breaker attribution; empty for script-created)
        std::uint64_t born_tick = 0;
        bool started = false;
        bool awaiting = false;
        std::uint64_t request_id = 0;
        std::string reason;              // "await <service>"; empty = bare yield
        std::uint64_t timeout_ms = 0;
        std::uint64_t deadline_ms = 0;   // steady-ms (0 = unlimited)
    };
    enum class AsyncCause { kDone, kError, kTimeout, kCancelled, kInvalid };
    struct AsyncCompletion {
        std::uint64_t request_id = 0;
        AsyncCause cause = AsyncCause::kDone;
        std::string error;
        LuaValue value;
    };
    using CoroutineMap = std::map<std::uint64_t, CoroutineEntry>;

    // Coroutine registration (T must be on top of L_'s stack; hook + registry
    // anchor prevent GC from collecting suspended coroutines).
    std::uint64_t register_coroutine_(lua_State* T, std::string origin,
                                      std::string module);
    // Remove from the registry (unref + erase from the thread reverse map),
    // returns the next iterator position.
    CoroutineMap::iterator drop_coroutine_(CoroutineMap::iterator it);
    // Completion-injection resume (cont consumes async_delivered_; terminal
    // states are removed).
    void resume_with_completion_(std::uint64_t handle, AsyncCompletion&& comp);
    // Three resume final states (finished and removed / suspended again /
    // terminated with error). injected_error = host-injected error
    // (timeout/cancellation/invalidation) - the fault is still emitted but
    // does not count toward the module breaker.
    bool finalize_resume_(std::uint64_t handle, int rc, int nres,
                          bool injected_error = false);
    void install_async_surface_();

    static int async_call_impl_(lua_State* L);        // apollo.async.call
    // Acceptance sunk into one helper (§8.2): argument snapshot + accounting +
    // handler dispatch all stay in this helper frame; entry yields only after a
    // normal return - luaL_error/lua_yieldk longjmp must not cross any C++
    // frame holding RAII locals (same error-path discipline in this file: C
    // entry frames may hold only trivial locals).
    std::uint64_t async_call_submit_(lua_State* L, const char* svc,
                                     AsyncService& service, std::uint64_t handle,
                                     CoroutineEntry& e);
    static int async_cont_(lua_State* L, int status, lua_KContext ctx);
    static int coroutine_create_impl_(lua_State* L);  // coroutine.create replacement (registers)
    static int coroutine_wrap_impl_(lua_State* L);    // coroutine.wrap replacement (registers)
    static int coroutine_wrap_resume_(lua_State* L);  // wrap closure
    static int coroutine_resume_impl_(lua_State* L);  // coroutine.resume replacement (instrumented)

    std::map<std::string, AsyncService> async_services_;
    CoroutineMap coroutines_;
    std::map<lua_State*, std::uint64_t> coroutine_by_thread_;
    std::map<std::uint64_t, std::uint64_t> async_pending_;      // request_id -> handle
    std::map<std::uint64_t, AsyncCompletion> async_delivered_;  // handoff during resume
    std::deque<AsyncCompletion> completions_;                   // guarded by async_mtx_
    mutable std::mutex async_mtx_;
    std::function<bool(const LuaCoroutineInfo&)> async_validator_;
    std::uint64_t next_coroutine_handle_ = 1;
    std::uint64_t next_request_id_ = 1;

    ScriptConfig config_;
    lua_State* L_ = nullptr;
    std::function<void(const ScriptFaultEvent&)> sink_;
    ScriptStats stats_;
    // §3.5 bytecode cache surface (env-gated; exclusive to the owning thread -
    // loading and stats share the thread)
    std::string bytecode_cache_dir_;
    bool manifest_loaded_ = false;
    std::unique_ptr<std::vector<ManifestEntry>> manifest_;
    std::size_t allocated_ = 0;
    std::uint64_t used_instructions_ = 0;

    // §3.2 module registry: active tables + frozen area (old active tables for
    // rollback; only the most recent is kept). Registry refs are owned
    // exclusively by this class (not handed to the host) and released with
    // lua_close on destruction.
    std::map<std::string, int> module_refs_;
    struct FrozenModule {
        int ref;
        std::uint64_t version;
    };
    std::map<std::string, FrozenModule> module_frozen_;
    std::map<std::string, std::uint64_t> module_versions_;
    std::function<void(const char*, std::uint64_t)> reload_listener_;
    // §7.2 hot-swap audit ring (swap rejections/successes + rollback; version
    // drift is queryable in-process).
    std::deque<LuaReloadRecord> reload_history_;
    // §7.3 attribution buckets (exclusive to the owning thread, lock-free) +
    // over-budget event ring.
    std::map<std::string, ProfileBucket> profile_;
    std::deque<OverBudgetRecord> over_budget_history_;

    // §5.1 hook registry ref (released with lua_close) + §5.2 frame-level
    // budget used.
    int hook_ref_ = LUA_NOREF;
    std::string hook_name_;  // §7.3 attribution key (registered name; fault surface keeps "onAttrChanged")
    std::uint64_t frame_hook_used_ = 0;

    // §6.1 module breaker state: sliding-window FAULT timestamps + quarantine
    // (host feeds ticks).
    std::uint64_t tick_ = 0;
    struct ModuleBreaker {
        std::deque<std::uint64_t> fault_ticks;   // FAULT ticks inside the window (sliding window W)
        std::uint64_t quarantined_until = 0;     // 0 = not quarantined
        std::uint64_t quarantine_span = 0;       // current quarantine span (doubling base)
    };
    std::map<std::string, ModuleBreaker> breakers_;

    // §3.2 Phase C canary observation: per-module fault-tick log (recorded from
    // call_module attribution; the retention window covers any control-plane
    // canary window - pruned by tick, not cleared with breaker accounting).
    std::map<std::string, std::deque<std::uint64_t>> module_fault_log_;

    // §6.1 WARN debounce ledger (chunk -> last WARN tick).
    std::map<std::string, std::uint64_t> warn_ticks_;
    // §7.1 attach eval per-tick rate-limit ledger.
    std::uint64_t debug_eval_tick_ = 0;
    std::uint32_t debug_eval_count_ = 0;
    // §3.4 contract data surface (takes effect in the same beat as
    // _G["contract"] after a successful load).
    std::map<std::uint32_t, std::string> contract_routes_;
    std::vector<std::uint64_t> contract_whitelist_;
    std::uint64_t contract_version_ = 0;
};

}  // namespace script
}  // namespace apollo
