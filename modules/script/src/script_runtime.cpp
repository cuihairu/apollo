// ScriptRuntime sandbox host implementation (scripting-lua.md §2/§4/§6 first batch).

#include "apollo/script/script_runtime.hpp"

#include "apollo/script/module_version_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>

namespace apollo {
namespace script {

namespace {

// Instruction hook coarse-check step (§6: coarse check every 10k instructions).
constexpr lua_Integer kHookStep = 10000;

// §6.1 WARN debounce window (at most one per chunk every 256 ticks).
constexpr std::uint64_t kWarnDebounceTicks = 256;

// §7.2 hot-swap audit ring cap (drop oldest when over — prevents unbounded
// growth during hot-reload loops).
constexpr std::size_t kReloadHistoryCap = 64;

// §7.2 env snapshot per-value byte cap (truncate when too long — top-level
// strings may be large blobs).
constexpr std::size_t kEnvValueCap = 512;

// §7.3 over-budget event ring cap (same as the reload audit ring — prevents
// unbounded growth during hot-reload loops).
constexpr std::size_t kOverBudgetCap = 64;

// §3.2 Phase C canary observation log retention cap (per module). The canary
// window N is a control-plane parameter (default 100 ticks) — 8192 covers the
// extreme "one fault per tick" window up to about 8k ticks; longer spans are
// truncated oldest-first so the log never grows unboundedly with fault rate.
constexpr std::size_t kModuleFaultLogCap = 8192;

// Raw read for structural probing on load paths: module/contract own fields are
// not inherited through metatables, and a bare lua_getfield would throw an
// __index error out of the protected region (crashing the process, violating
// §2 discipline) — same stack effect, so use raw reads instead; hostile tables
// with __index/__pairs/__tostring never reach metamethods.
void raw_getfield(lua_State* L, int idx, const char* k) {
    const int t = lua_absindex(L, idx);
    lua_pushstring(L, k);
    lua_rawget(L, t);
}

// Raw global read/write: _ENV can have __index/__newindex attached by the script
// at runtime (setmetatable can run inside any call_string), so all host-side
// global access is raw — hostile metatables can no longer throw errors out of
// the protected region (same stack effect as lua_getglobal/lua_setglobal;
// identical behavior when no metatable is present).
void raw_getglobal(lua_State* L, const char* name) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_GLOBALS);  // [globals]
    lua_pushstring(L, name);
    lua_rawget(L, -2);                                    // [globals, value]
    lua_remove(L, -2);                                    // [value]
}

void raw_setglobal(lua_State* L, const char* name) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, LUA_RIDX_GLOBALS);  // [value, globals]
    lua_pushstring(L, name);                              // [value, globals, key]
    lua_pushvalue(L, -3);                                 // [.., key, value]
    lua_rawset(L, -3);                                    // [value, globals]
    lua_pop(L, 2);  // [] — same as lua_setglobal, pop the value
}

// §7.2 read-only values: strings are copied, numbers are self-formatted (not
// via lua_tolstring — it converts the on-stack number in place, breaking the
// read-only discipline); everything else yields only the type name. Calls no
// Lua functions and touches no metamethods.
std::string read_plain_value(lua_State* L, int idx) {
    auto clipped = [](std::string v) -> std::string {
        if (v.size() > kEnvValueCap) {
            v.resize(kEnvValueCap);
            v += "...(truncated)";
        }
        return v;
    };
    switch (lua_type(L, idx)) {
        case LUA_TNIL:
            return "nil";
        case LUA_TBOOLEAN:
            return lua_toboolean(L, idx) ? "true" : "false";
        case LUA_TNUMBER: {
            char buf[64];
            if (lua_isinteger(L, idx)) {
                std::snprintf(buf, sizeof(buf), "%lld",
                              static_cast<long long>(lua_tointeger(L, idx)));
            } else {
                std::snprintf(buf, sizeof(buf), "%.14g", lua_tonumber(L, idx));
            }
            return std::string(buf);
        }
        case LUA_TSTRING: {
            std::size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);  // already a string, no conversion
            return clipped(std::string(s ? s : "", len));
        }
        default:
            return std::string("<") + lua_typename(L, lua_type(L, idx)) + ">";
    }
}

// §7.2 audit reason truncation (raw compile errors can be very long; keep the
// ledger readable).
std::string clip_reason(std::string reason) {
    if (reason.size() > 256) {
        reason.resize(256);
        reason += "...";
    }
    return reason;
}

std::uint64_t wall_now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

// §7.3 attribution wall clock (steady — monotonic, immune to system clock
// rollbacks; microsecond granularity).
std::uint64_t steady_now_us() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// §8.3 timeout sweep wall clock (steady-ms).
std::uint64_t steady_now_ms() {
    return steady_now_us() / 1000;
}

// §8.2 async handoff value extraction (read-only API, no metamethods; numeric
// and string typed, no in-place conversion — tolstring is used only when the
// stack slot is definitely a string).
LuaValue read_async_arg(lua_State* L, int idx) {
    switch (lua_type(L, idx)) {
        case LUA_TBOOLEAN:
            return LuaValue::of_bool(lua_toboolean(L, idx) != 0);
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) {
                return LuaValue::of_int(
                    static_cast<std::int64_t>(lua_tointeger(L, idx)));
            }
            return LuaValue::of_double(lua_tonumber(L, idx));
        case LUA_TSTRING: {
            std::size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            return LuaValue::of_string(std::string(s ? s : "", len));
        }
        default:
            return LuaValue::nil();  // nil/table/function etc. → nil (single-value semantics)
    }
}

// §8.2 completion injection (typed push).
void push_async_value(lua_State* L, const LuaValue& v) {
    switch (v.type) {
        case LuaValue::Type::kNil: lua_pushnil(L); break;
        case LuaValue::Type::kBool: lua_pushboolean(L, v.b ? 1 : 0); break;
        case LuaValue::Type::kInt:
            lua_pushinteger(L, static_cast<lua_Integer>(v.i));
            break;
        case LuaValue::Type::kDouble: lua_pushnumber(L, v.d); break;
        case LuaValue::Type::kString:
            lua_pushlstring(L, v.s.data(), v.s.size());
            break;
    }
}

// registry fixed key holding this (static address is unique).
const char kSelfKey = 0;

// Memory-limit allocator (§6: over limit → refuse new allocation requests).
void* script_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
    auto* self = static_cast<ScriptRuntime*>(ud);
    if (nsize == 0) {
        if (ptr) {
            self->release_bytes(osize);
            std::free(ptr);
        }
        return nullptr;
    }
    const std::size_t held = ptr ? osize : 0;
    if (nsize < held) {
        // Shrink: plain realloc, count decreases (unsigned difference is safe).
        void* p = std::realloc(ptr, nsize);
        if (p) {
            self->release_bytes(held - nsize);
        }
        return p;
    }
    if (self->exceeds_limit(nsize - held)) {
        ++self->fault_memory_counter();
        return nullptr;
    }
    void* p = std::realloc(ptr, nsize);
    if (!p) {
        return nullptr;
    }
    self->acquire_bytes(nsize - held);
    return p;
}

// Instruction budget hook (§6: over budget → abort the current script call).
void script_hook(lua_State* L, lua_Debug* /*ar*/) {
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return;
    }
    self->tick_instructions(L, kHookStep);
}

// base library load replacement (§2: all byte strings at runtime are treated
// as source; mode "t" rejects binary).
int sandbox_load(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    const char* name = luaL_optstring(L, 2, "chunk");
    if (luaL_loadbufferx(L, s, len, name, "t") != LUA_OK) {
        return lua_error(L);
    }
    return 1;
}

void disable_global(lua_State* L, const char* name) {
    lua_pushnil(L);
    raw_setglobal(L, name);  // raw: _ENV metatable discipline, uniformly applied
}

// §3.5 cached artifact read (read-only; the runtime never writes — artifacts
// belong to the build pipeline).
bool read_bytes_file(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string& s = buffer.str();
    out.assign(s.begin(), s.end());
    return true;
}

// Standard library whitelist (§2: base/string/table/math/bit32 → the 5.5 line
// landing point: bit32 has been folded into the language builtins, replaced by
// utf8; coroutine serves the §8 coroutine async model).
struct LibEntry {
    const char* name;
    lua_CFunction open;
};

constexpr LibEntry kWhitelist[] = {
    {"_G", luaopen_base},
    {"string", luaopen_string},
    {"table", luaopen_table},
    {"math", luaopen_math},
    {"utf8", luaopen_utf8},
    {"coroutine", luaopen_coroutine},
};

}  // namespace

ScriptRuntime::ScriptRuntime(ScriptConfig config) : config_(config) {
    // 5.5 signature: third param is the seed (default semantics 0)
    L_ = lua_newstate(script_alloc, this, 0);
    for (const auto& lib : kWhitelist) {
        luaL_requiref(L_, lib.name, lib.open, 1);
        lua_pop(L_, 1);
    }
    // Base dangerous-surface removal (§4.2 review hard line: scripts must not
    // touch the file system or GC control).
    disable_global(L_, "dofile");
    disable_global(L_, "loadfile");
    disable_global(L_, "collectgarbage");
    lua_pushcfunction(L_, sandbox_load);
    raw_setglobal(L_, "load");
    // this enters the registry (taken by the hook callback).
    lua_pushlightuserdata(L_, const_cast<char*>(&kSelfKey));
    lua_pushlightuserdata(L_, static_cast<void*>(this));
    lua_settable(L_, LUA_REGISTRYINDEX);
    lua_sethook(L_, script_hook, LUA_MASKCOUNT, static_cast<int>(kHookStep));

    // §3.5 bytecode cache (env-gated; empty/unset = disabled, the load face
    // always compiles from source)
    if (const char* dir = std::getenv(kBytecodeCacheEnv)) {
        if (*dir != '\0') {
            bytecode_cache_dir_ = dir;
        }
    }

    // §8 async base face: the apollo.async module plus coroutine.create/wrap
    // registration (the coroutine registry is the data source for the §7.2
    // coroutine listing).
    install_async_surface_();
}

ScriptRuntime::~ScriptRuntime() {
    if (L_) {
        lua_close(L_);
    }
}

void ScriptRuntime::set_fault_sink(std::function<void(const ScriptFaultEvent&)> sink) {
    sink_ = std::move(sink);
}

void ScriptRuntime::register_module(const char* name, const luaL_Reg* funcs) {
    luaL_newlib(L_, funcs);
    raw_setglobal(L_, name);
}

void ScriptRuntime::register_module_ctx(const char* name, const luaL_Reg* funcs, void* ctx) {
    // Same as register_module, but each function is wrapped in a lightuserdata
    // upvalue — module functions fetch the host handle via lua_upvalueindex(1),
    // with no process-level global state (the only §4.1 injection channel).
    lua_createtable(L_, 0, 0);
    for (; funcs->name != nullptr; ++funcs) {
        lua_pushlightuserdata(L_, ctx);
        lua_pushcclosure(L_, funcs->func, 1);
        lua_setfield(L_, -2, funcs->name);
    }
    raw_setglobal(L_, name);
}

// ---- §3.2 hot swap: compile + smoke test run on the shadow stack; only on
// success is _G[name] atomically replaced ----

namespace {

// §3.5 manifest, same contract (fnv1a64): used for prepared-artifact handover
// integrity checking.
std::uint64_t prepared_hash(const std::uint8_t* data, std::size_t size) {
    std::uint64_t h = 1469598103934665603ULL;
    for (std::size_t i = 0; i < size; ++i) {
        h ^= static_cast<std::uint64_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

struct DumpSink {
    std::vector<std::uint8_t> bytes;
};

int prepared_dump_writer(lua_State*, const void* data, std::size_t size, void* ud) {
    auto* sink = static_cast<DumpSink*>(ud);
    const auto* b = static_cast<const std::uint8_t*>(data);
    sink->bytes.insert(sink->bytes.end(), b, b + size);
    return 0;
}

}  // namespace

bool ScriptRuntime::swap_module(const ModuleSpec& spec, const std::string& source) {
    const std::uint64_t prev_version = module_version(spec.name);  // 0 = first install
    // Dependency check (the dependency graph's topological order is guaranteed
    // by the loader; this layer only checks what is already loaded).
    for (const auto& dep : spec.deps) {
        if (module_refs_.find(dep) == module_refs_.end()) {
            ++stats_.reload_failed;
            record_reload(spec.name, prev_version, spec.version, false,
                          "missing dependency: " + dep);
            return false;
        }
    }
    // Compile (§3.5 cache face: manifest-validated own artifacts go through "b",
    // the rest fall back to source "t"; the hard line is unchanged — the sandbox
    // `load` still rejects bytecode for runtime strings).
    bool swap_from_cache = false;
    if (load_source(spec.name.c_str(), source, swap_from_cache) != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(ScriptFaultEvent::Kind::kSyntax, spec.name.c_str(), msg);
        record_reload(spec.name, prev_version, spec.version, false,
                      "compile error: " + msg);
        return false;
    }
    // Evaluate (on failure → the old table stays untouched).
    const int rc = lua_pcall(L_, 0, 1, 0);
    stats_.instructions += used_instructions_;
    used_instructions_ = 0;
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(classify(rc, msg), spec.name.c_str(), msg);
        record_reload(spec.name, prev_version, spec.version, false,
                      "eval error: " + msg);
        return false;
    }
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(ScriptFaultEvent::Kind::kRuntime, spec.name.c_str(),
              "module did not return a table");
        record_reload(spec.name, prev_version, spec.version, false,
                      "module did not return a table");
        return false;
    }
    // Smoke gate: a new table carrying smoke() must return true (§3.2 Phase A
    // self-test case set).
    raw_getfield(L_, -1, "smoke");
    if (lua_isfunction(L_, -1)) {
        const int src = lua_pcall(L_, 0, 1, 0);
        const bool passed = src == LUA_OK && lua_toboolean(L_, -1) != 0;
        const std::string smsg =
            src == LUA_OK ? "module smoke check failed"
                          : (lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "smoke error");
        lua_pop(L_, 1);  // smoke result
        if (!passed) {
            lua_pop(L_, 1);  // new table (failed the gate, not promoted to active ref)
            ++stats_.reload_failed;
            fault(ScriptFaultEvent::Kind::kRuntime, spec.name.c_str(), smsg);
            record_reload(spec.name, prev_version, spec.version, false, smsg);
            return false;
        }
    } else {
        lua_pop(L_, 1);
    }
    return finish_module_swap_(spec, prev_version);
}

bool ScriptRuntime::finish_module_swap_(const ModuleSpec& spec,
                                        std::uint64_t prev_version) {
    // Input stack top = verified new table. registry ref (luaL_ref pops the top
    // itself) + atomic table swap.
    lua_pushvalue(L_, -1);
    const int new_ref = luaL_ref(L_, LUA_REGISTRYINDEX);  // [new table]
    raw_setglobal(L_, spec.name.c_str());                 // []
    // Old active table → cold zone (§3.2 cold-zone semantics: rollback depends
    // on it; only the most recent copy is kept).
    const auto it = module_refs_.find(spec.name);
    if (it != module_refs_.end()) {
        const auto fit = module_frozen_.find(spec.name);
        if (fit != module_frozen_.end()) {
            luaL_unref(L_, LUA_REGISTRYINDEX, fit->second.ref);
        }
        module_frozen_[spec.name] = FrozenModule{it->second, module_versions_[spec.name]};
    }
    module_refs_[spec.name] = new_ref;
    module_versions_[spec.name] = spec.version;
    breaker_clear(spec.name, "hot swap cleared quarantine");  // §6.1 hot-reload ledger entry
    ++stats_.reload_success;
    record_reload(spec.name, prev_version, spec.version, true, "");
    if (reload_listener_) {
        reload_listener_(spec.name.c_str(), spec.version);
    }
    // onReload hook (§3.2 Phase B event hook: script side re-attaches
    // subscriptions). Failure does not roll back (the table swap already
    // completed atomically; observation is handled by Phase C), just record a
    // fault.
    lua_rawgeti(L_, LUA_REGISTRYINDEX, new_ref);
    raw_getfield(L_, -1, "onReload");
    if (lua_isfunction(L_, -1)) {
        const auto fit = module_frozen_.find(spec.name);
        if (fit != module_frozen_.end()) {
            lua_rawgeti(L_, LUA_REGISTRYINDEX, fit->second.ref);
        } else {
            lua_pushnil(L_);
        }
        const int hrc = lua_pcall(L_, 1, 0, 0);
        if (hrc != LUA_OK) {
            const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
            lua_pop(L_, 1);
            fault(ScriptFaultEvent::Kind::kRuntime, spec.name.c_str(), msg);
        }
    } else {
        lua_pop(L_, 1);
    }
    lua_pop(L_, 1);  // new table
    // §3.2 current version pointer write-back (a successful table swap means
    // "latest known healthy version"; rollback takes the same path).
    persist_current_version_(spec.name, spec.version);
    return true;
}

PreparedModule ScriptRuntime::prepare_module(const ModuleSpec& spec,
                                             const std::string& source) {
    PreparedModule out;
    out.name = spec.name;
    out.version = spec.version;
    out.deps = spec.deps;
    if (!preparer_) {
        ScriptConfig pc = config_;
        pc.version_store_path.clear();  // prepare face does not persist (version not yet activated)
        preparer_ = std::make_unique<ScriptRuntime>(pc);
    }
    ScriptRuntime* p = preparer_.get();
    // Dependency topological order (§3.1): must already be installed in the
    // preparer mirror — the prepare face only mirrors modules that went through
    // prepare; modules swapped outside the prepare face are not in the mirror
    // (control-plane discipline, see docs/zh/modules/script.md).
    for (const auto& dep : spec.deps) {
        if (!p->has_module(dep.c_str())) {
            out.error = "missing dependency on preparer: " + dep;
            return out;
        }
    }
    // Compile + evaluate + smoke test: the preparer sandbox runs the full
    // table-swap protocol (install table → preparer mirror updates, feeding the
    // topological checks of later dependents). Failure reasons come from the
    // prepare-face audit ring.
    if (!p->swap_module(spec, source)) {
        const std::deque<LuaReloadRecord>& history = p->reload_history();
        out.error = history.empty() ? "prepare rejected"
                                    : history.back().reason;
        return out;
    }
    // Dump our own pipeline artifact (strip=0, same contract as lua_precompile).
    // The prepare face just validated the very same source, so a failure here is
    // an internal error.
    if (luaL_loadbufferx(p->L_, source.data(), source.size(), spec.name.c_str(),
                         "t") != LUA_OK) {
        lua_pop(p->L_, 1);
        out.error = "prepare recompile failed";
        return out;
    }
    DumpSink sink;
    const int drc = lua_dump(p->L_, prepared_dump_writer, &sink, 0);
    lua_pop(p->L_, 1);  // chunk
    if (drc != LUA_OK || sink.bytes.empty()) {
        out.error = "bytecode dump failed";
        return out;
    }
    out.bytecode = std::move(sink.bytes);
    out.bytecode_hash =
        prepared_hash(out.bytecode.data(), out.bytecode.size());
    return out;
}

bool ScriptRuntime::commit_module(const PreparedModule& prepared) {
    if (!prepared.ok()) {
        return false;  // prepare face did not pass: host should read error first
    }
    // Handover integrity: an artifact swapped out of place or tampered with is
    // rejected (any byte change necessarily changes the hash; Lua itself
    // separately checks the artifact header signature — two gates; failing
    // either rejects, no fallback to the source path).
    const std::string tampered = "prepared bytecode tampered";
    if (prepared.bytecode.empty() ||
        prepared_hash(prepared.bytecode.data(), prepared.bytecode.size()) !=
            prepared.bytecode_hash) {
        ++stats_.reload_failed;
        fault(ScriptFaultEvent::Kind::kRuntime, prepared.name.c_str(), tampered);
        record_reload(prepared.name, module_version(prepared.name), prepared.version,
                      false, tampered);
        return false;
    }
    const ModuleSpec spec{prepared.name, prepared.version, prepared.deps};
    const std::uint64_t prev_version = module_version(spec.name);
    for (const auto& dep : spec.deps) {
        if (module_refs_.find(dep) == module_refs_.end()) {
            ++stats_.reload_failed;
            fault(ScriptFaultEvent::Kind::kRuntime, spec.name.c_str(),
                  "missing dependency: " + dep);
            record_reload(spec.name, prev_version, spec.version, false,
                          "missing dependency: " + dep);
            return false;
        }
    }
    // Load the prepared artifact ("b": our own pipeline artifact, not routed
    // through the sandbox `load`; the §3.5 cache path serves only the build
    // pipeline, prepared artifacts do not count toward cache_hits/misses).
    if (luaL_loadbufferx(L_,
                         reinterpret_cast<const char*>(prepared.bytecode.data()),
                         prepared.bytecode.size(), spec.name.c_str(), "b") != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(ScriptFaultEvent::Kind::kSyntax, spec.name.c_str(), msg);
        record_reload(spec.name, prev_version, spec.version, false, "bytecode load error: " + msg);
        return false;
    }
    // Evaluate (on failure → the old table stays untouched).
    const int rc = lua_pcall(L_, 0, 1, 0);
    stats_.instructions += used_instructions_;
    used_instructions_ = 0;
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(classify(rc, msg), spec.name.c_str(), msg);
        record_reload(spec.name, prev_version, spec.version, false, "eval error: " + msg);
        return false;
    }
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        ++stats_.reload_failed;
        fault(ScriptFaultEvent::Kind::kRuntime, spec.name.c_str(),
              "module did not return a table");
        record_reload(spec.name, prev_version, spec.version, false,
                      "module did not return a table");
        return false;
    }
    // Smoke test not re-run: already validated on the prepare face (re-running
    // the self-check would move the cost Phase A saved back into Phase B, and
    // introduce a second-execution divergence face).
    return finish_module_swap_(spec, prev_version);
}

bool ScriptRuntime::rollback_module(const std::string& name) {
    const auto fit = module_frozen_.find(name);
    if (fit == module_frozen_.end()) {
        return false;
    }
    lua_rawgeti(L_, LUA_REGISTRYINDEX, fit->second.ref);
    if (lua_isnil(L_, -1)) {
        lua_pop(L_, 1);
        return false;
    }
    // Rollback = undo the most recent swap: the bad version's table is discarded
    // (unref, left to GC) and the cold zone is emptied.
    const int restored_ref = fit->second.ref;
    const std::uint64_t restored_version = fit->second.version;
    const auto it = module_refs_.find(name);
    if (it != module_refs_.end()) {
        luaL_unref(L_, LUA_REGISTRYINDEX, it->second);
    }
    module_frozen_.erase(name);
    module_refs_[name] = restored_ref;
    raw_setglobal(L_, name.c_str());
    const std::uint64_t from_version = module_version(name);
    module_versions_[name] = restored_version;
    // §6.1 rollback is like a hot reload: fresh ledger entry
    breaker_clear(name, "rollback cleared quarantine");
    record_reload(name, from_version, restored_version, true, "rollback");
    if (reload_listener_) {
        reload_listener_(name.c_str(), restored_version);  // §3.2 reload pseudo-event
    }
    // §3.2 current version pointer write-back: rollback resets the "latest
    // known healthy version" to the previous one — the landing point of crash-loop
    // protection (a crash before rollback would make the restart reload the
    // already-judged-bad version).
    persist_current_version_(name, restored_version);
    return true;
}

bool ScriptRuntime::has_module(const char* name) const {
    return module_refs_.count(name) != 0;
}

std::uint64_t ScriptRuntime::module_version(const std::string& name) const {
    const auto it = module_versions_.find(name);
    return it != module_versions_.end() ? it->second : 0;
}

std::map<std::string, std::uint64_t> ScriptRuntime::active_modules() const {
    return module_versions_;
}

// ---- §3.2 current version pointer persistence (crash-loop protection against
// bad versions) ----

std::map<std::string, std::uint64_t> ScriptRuntime::current_version_manifest() const {
    std::map<std::string, std::uint64_t> out;
    if (config_.version_store_path.empty()) {
        return out;  // empty path = disabled
    }
    for (const auto& e : load_version_manifest(config_.version_store_path)) {
        // later lines override earlier ones (duplicate entries take the last)
        out[e.name] = e.version;
    }
    return out;
}

void ScriptRuntime::persist_current_version_(const std::string& name,
                                            std::uint64_t version) {
    if (config_.version_store_path.empty()) {
        return;  // empty path = disabled
    }
    // Whole-table read-modify-write: preserve the current pointers of other
    // modules (this manifest is shared across modules, not a per-module file).
    std::vector<VersionEntry> entries;
    bool found = false;
    for (auto e : load_version_manifest(config_.version_store_path)) {
        if (e.name == name) {
            e.version = version;  // same-name override (later write wins)
            found = true;
        }
        entries.push_back(std::move(e));
    }
    if (!found) {
        entries.push_back(VersionEntry{name, version});
    }
    write_version_manifest(config_.version_store_path, entries);
}

void ScriptRuntime::set_reload_listener(
    std::function<void(const char*, std::uint64_t)> listener) {
    reload_listener_ = std::move(listener);
}

// ---- §7.2 read-only introspection of the Lua state face (owning thread; no
// calls through Lua-callable functions) ----

void ScriptRuntime::record_reload(const std::string& name, std::uint64_t from_version,
                                  std::uint64_t to_version, bool success,
                                  std::string reason) {
    if (reload_history_.size() == kReloadHistoryCap) {
        reload_history_.pop_front();  // ring cap: drop the oldest
    }
    reload_history_.push_back(LuaReloadRecord{name, from_version, to_version, tick_,
                                              success, clip_reason(std::move(reason))});
}

LuaGcState ScriptRuntime::gc_state() const {
    LuaGcState s;
    s.used_bytes = allocated_;                       // authoritative value enforced by allocf
    s.limit_bytes = config_.memory_limit_bytes;
    s.lua_gc_kib = static_cast<std::size_t>(lua_gc(L_, LUA_GCCOUNT));
    // LUA_GCPARAM: passing -1 for value = read-only return of the current
    // parameter value (percentile scale).
    s.gc_pause =
        static_cast<std::size_t>(lua_gc(L_, LUA_GCPARAM, LUA_GCPPAUSE, -1));
    s.gc_stepmul =
        static_cast<std::size_t>(lua_gc(L_, LUA_GCPARAM, LUA_GCPSTEPMUL, -1));
    s.gc_stepsize =
        static_cast<std::size_t>(lua_gc(L_, LUA_GCPARAM, LUA_GCPSTEPSIZE, -1));
    s.gc_is_running = lua_gc(L_, LUA_GCISRUNNING) != 0;
    return s;
}

LuaEnvSnapshot ScriptRuntime::env_snapshot(const char* module,
                                           std::size_t max_entries) const {
    LuaEnvSnapshot snap;
    if (module == nullptr || *module == '\0' || max_entries == 0) {
        return snap;  // found = false
    }
    // Read-only discipline: bare lua_next traversal (no __pairs/__index), values
    // typed via read_plain_value (no in-place lua_tolstring conversion, no
    // function calls).
    raw_getglobal(L_, module);
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        return snap;  // module name absent from the global face = not found
    }
    snap.found = true;
    lua_pushnil(L_);
    while (lua_next(L_, -2) != 0) {  // [module, key, value]
        if (snap.entries.size() >= max_entries) {
            snap.truncated = true;
            lua_pop(L_, 2);  // key, value
            break;
        }
        std::string k = read_plain_value(L_, -2);
        std::string v = read_plain_value(L_, -1);
        snap.entries.emplace_back(std::move(k), std::move(v));
        lua_pop(L_, 1);  // value (keep key for lua_next to continue)
    }
    lua_pop(L_, 1);  // module table
    return snap;
}

// ---- §7.3 attribution buckets: accounted at call boundaries (hook instruction
// counting has already paid the cost for bucketing) ----

void ScriptRuntime::profile_record(const char* chunk, std::uint64_t instructions,
                                   std::uint64_t wall_us) {
    auto& b = profile_[chunk];
    b.chunk = chunk;
    ++b.calls;
    b.instructions += instructions;
    b.wall_us += wall_us;
}

std::vector<ProfileBucket> ScriptRuntime::profile_snapshot() const {
    std::vector<ProfileBucket> out;
    out.reserve(profile_.size());
    for (const auto& kv : profile_) {
        out.push_back(kv.second);
    }
    return out;
}

void ScriptRuntime::profile_reset() {
    profile_.clear();
}

// ---- §5.1/§5.2 attribute hook window: values are revised synchronously after
// recomputation, before broadcast ----

bool ScriptRuntime::set_attr_hook(const char* global_name) {
    raw_getglobal(L_, global_name);
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 1);
        return false;
    }
    if (hook_ref_ != LUA_NOREF) {
        luaL_unref(L_, LUA_REGISTRYINDEX, hook_ref_);  // re-hook swaps the reference
    }
    hook_ref_ = luaL_ref(L_, LUA_REGISTRYINDEX);  // self-pops the stack top
    hook_name_ = global_name;                    // §7.3 attribution key
    return true;
}

void ScriptRuntime::clear_attr_hook() {
    if (hook_ref_ != LUA_NOREF) {
        luaL_unref(L_, LUA_REGISTRYINDEX, hook_ref_);
        hook_ref_ = LUA_NOREF;
    }
}

void ScriptRuntime::run_attr_hook_window(std::vector<AttrChange>& changes,
                                         const std::vector<std::uint64_t>& whitelist,
                                         std::uint64_t frame_instruction_budget) {
    if (hook_ref_ == LUA_NOREF) {
        return;  // §5.2 zero calls when idle (zero overhead with no hook window)
    }
    for (auto& ch : changes) {
        if (std::find(whitelist.begin(), whitelist.end(), ch.attr_id) ==
            whitelist.end()) {
            ++stats_.attr_hook_skipped_whitelist;
            continue;
        }
        if (frame_hook_used_ >= frame_instruction_budget) {
            ++stats_.attr_hook_skipped_budget;  // §5.2 frame-level budget: skip the remainder
            continue;
        }
        lua_rawgeti(L_, LUA_REGISTRYINDEX, hook_ref_);
        lua_pushinteger(L_, static_cast<lua_Integer>(ch.entity));
        lua_pushinteger(L_, static_cast<lua_Integer>(ch.attr_id));
        lua_pushinteger(L_, static_cast<lua_Integer>(ch.old_value));
        lua_pushinteger(L_, static_cast<lua_Integer>(ch.new_value));
        used_instructions_ = 0;
        const auto t0 = steady_now_us();
        const int rc = lua_pcall(L_, 4, 1, 0);
        frame_hook_used_ += used_instructions_;
        profile_record(hook_name_.c_str(), used_instructions_, steady_now_us() - t0);
        used_instructions_ = 0;
        if (rc != LUA_OK) {
            const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
            lua_pop(L_, 1);
            ++stats_.attr_hook_faults;
            fault(classify(rc, msg), "onAttrChanged", msg);  // original value kept
            continue;
        }
        ++stats_.attr_hook_calls;
        if (lua_isinteger(L_, -1)) {
            ch.new_value = static_cast<std::int64_t>(lua_tointeger(L_, -1));
        }
        lua_pop(L_, 1);  // nil = no modification, discard
    }
}

void ScriptRuntime::reset_attr_frame() { frame_hook_used_ = 0; }

// ---- §6.1 module circuit breaker: sliding window W counts FAULT → quarantine
// Q, half-open doubles the span, hot-reload ledger entries ----

bool ScriptRuntime::call_module(const std::string& module, const char* func) {
    auto bit = breakers_.find(module);
    if (bit != breakers_.end() && bit->second.quarantined_until != 0 &&
        tick_ < bit->second.quarantined_until) {
        // short-circuit during quarantine, never enters Lua (entity falls back
        // to default behavior)
        ++stats_.circuit_rejects;
        return false;
    }
    // Reaching here = a normal call, or a half-open probe once quarantine has
    // expired (its outcome settles the ledger or doubles the span).
    const bool probing = bit != breakers_.end() && bit->second.quarantined_until != 0;
    ++stats_.calls;
    used_instructions_ = 0;
    bool ok = false;
    raw_getglobal(L_, module.c_str());
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kRuntime, module.c_str(), "module not a table");
    } else {
        raw_getfield(L_, -1, func);
        if (!lua_isfunction(L_, -1)) {
            lua_pop(L_, 2);
            fault(ScriptFaultEvent::Kind::kRuntime, module.c_str(),
                  "handler not a function");
        } else {
            lua_remove(L_, -2);  // handler on top (module functions take no self)
            const auto t0 = steady_now_us();
            const int rc = lua_pcall(L_, 0, 0, 0);
            stats_.instructions += used_instructions_;
            profile_record(module.c_str(), used_instructions_, steady_now_us() - t0);
            if (rc == LUA_OK) {
                ok = true;
            } else {
                const std::string msg =
                    lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
                lua_pop(L_, 1);
                fault(classify(rc, msg), module.c_str(), msg);
            }
        }
    }
    if (ok) {
        warn_check(module.c_str(), used_instructions_);
        breaker_on_success(module);
    } else {
        breaker_on_fault(module, probing);
    }
    return ok;
}

void ScriptRuntime::breaker_on_fault(const std::string& module, bool probing) {
    // §3.2 Phase C: module-level faults enter the observation log first
    // (consumed by the canary face; independent of the breaker sliding window —
    // it is not cleared by later breaker resets, window semantics belong to the
    // observer). Capped, oldest entries truncated.
    auto& log = module_fault_log_[module];
    log.push_back(tick_);
    while (log.size() > kModuleFaultLogCap) {
        log.pop_front();
    }
    auto& br = breakers_[module];
    if (probing) {
        // §6.1 half-open probe faults again → quarantine span doubles (capped at
        // max).
        br.quarantine_span = std::min(br.quarantine_span * 2,
                                      config_.breaker_max_quarantine_ticks);
        br.quarantined_until = tick_ + br.quarantine_span;
        br.fault_ticks.clear();
        send(ScriptFaultEvent{ScriptFaultEvent::Kind::kCircuitTripped, module,
                              "module re-quarantined (half-open fault) for " +
                                  std::to_string(br.quarantine_span) + " ticks"});
        return;
    }
    // Sliding window W: pop expired out-of-window FAULT timestamps.
    while (!br.fault_ticks.empty() &&
           br.fault_ticks.front() + config_.breaker_window_ticks <= tick_) {
        br.fault_ticks.pop_front();
    }
    br.fault_ticks.push_back(tick_);
    if (br.fault_ticks.size() >= config_.breaker_fault_limit) {
        br.quarantine_span = config_.breaker_quarantine_ticks;
        br.quarantined_until = tick_ + br.quarantine_span;
        br.fault_ticks.clear();
        send(ScriptFaultEvent{ScriptFaultEvent::Kind::kCircuitTripped, module,
                              "module quarantined for " +
                                  std::to_string(br.quarantine_span) + " ticks"});
    }
}

void ScriptRuntime::breaker_on_success(const std::string& module) {
    auto bit = breakers_.find(module);
    if (bit != breakers_.end() && bit->second.quarantined_until != 0) {
        breakers_.erase(bit);  // §6.1 half-open probe succeeded → ledger settled and released
        send(ScriptFaultEvent{ScriptFaultEvent::Kind::kCircuitRecovered, module,
                              "half-open probe succeeded"});
    }
}

void ScriptRuntime::breaker_clear(const std::string& module, const char* reason) {
    auto bit = breakers_.find(module);
    if (bit == breakers_.end()) {
        return;
    }
    if (bit->second.quarantined_until != 0) {
        send(ScriptFaultEvent{ScriptFaultEvent::Kind::kCircuitRecovered, module,
                              std::string(reason)});
    }
    breakers_.erase(bit);
}

// §3.2 Phase C canary observation face: number of module-attributed faults in
// the observation log since since_tick.
std::uint64_t ScriptRuntime::module_faults_since(const std::string& module,
                                                 std::uint64_t since_tick) const {
    auto it = module_fault_log_.find(module);
    if (it == module_fault_log_.end()) {
        return 0;
    }
    std::uint64_t n = 0;
    for (const std::uint64_t t : it->second) {
        if (t >= since_tick) {
            ++n;
        }
    }
    return n;
}

bool ScriptRuntime::is_quarantined(const std::string& module) const {
    auto bit = breakers_.find(module);
    return bit != breakers_.end() && bit->second.quarantined_until != 0 &&
           tick_ < bit->second.quarantined_until;
}

std::uint64_t ScriptRuntime::quarantine_remaining(const std::string& module) const {
    auto bit = breakers_.find(module);
    if (bit == breakers_.end() || bit->second.quarantined_until == 0) {
        return 0;
    }
    return tick_ < bit->second.quarantined_until
               ? bit->second.quarantined_until - tick_
               : 0;
}

std::map<std::string, std::uint64_t> ScriptRuntime::quarantined_modules() const {
    std::map<std::string, std::uint64_t> out;
    for (const auto& [name, br] : breakers_) {
        if (br.quarantined_until != 0 && tick_ < br.quarantined_until) {
            out.emplace(name, br.quarantined_until - tick_);
        }
    }
    return out;
}

// §6.1 breaker/debounce state persistence: little-endian TLV (magic APLB +
// version + quarantine entries + debounce ledger). Only quarantined entries are
// persisted (non-quarantined sliding-window counters do not survive restarts).
namespace {
constexpr std::uint8_t kStateMagic[4] = {'A', 'P', 'L', 'B'};
constexpr std::uint8_t kStateVersion = 1;

struct BlobReader {
    const std::uint8_t* data;
    std::size_t size;
    std::size_t off = 0;

    bool bytes(std::size_t k, const std::uint8_t** out) {
        if (size < off + k) {
            return false;  // truncated
        }
        *out = data + off;
        off += k;
        return true;
    }
    bool u8(std::uint8_t& v) {
        const std::uint8_t* p = nullptr;
        if (!bytes(1, &p)) {
            return false;
        }
        v = p[0];
        return true;
    }
    bool u16(std::uint16_t& v) {
        const std::uint8_t* p = nullptr;
        if (!bytes(2, &p)) {
            return false;
        }
        v = static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
        return true;
    }
    bool u32(std::uint32_t& v) {
        const std::uint8_t* p = nullptr;
        if (!bytes(4, &p)) {
            return false;
        }
        v = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
            (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
        return true;
    }
    bool u64(std::uint64_t& v) {
        const std::uint8_t* p = nullptr;
        if (!bytes(8, &p)) {
            return false;
        }
        std::uint64_t acc = 0;
        for (int i = 0; i < 8; ++i) {
            acc |= static_cast<std::uint64_t>(p[i]) << (8u * static_cast<std::size_t>(i));
        }
        v = acc;
        return true;
    }
    bool str(std::string& s) {
        std::uint16_t len = 0;
        if (!u16(len)) {
            return false;
        }
        const std::uint8_t* p = nullptr;
        if (!bytes(len, &p)) {
            return false;
        }
        s.assign(reinterpret_cast<const char*>(p), len);
        return true;
    }
};
}  // namespace

void ScriptRuntime::put_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void ScriptRuntime::put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
}

void ScriptRuntime::put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (8u * static_cast<std::size_t>(i))) & 0xFF));
    }
}

void ScriptRuntime::put_str(std::vector<std::uint8_t>& out, const std::string& s) {
    if (s.size() > 0xFFFF) {
        return;  // encoded width is limited; module names / paths are far below this cap
    }
    put_u16(out, static_cast<std::uint16_t>(s.size()));
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    out.insert(out.end(), p, p + s.size());
}

std::vector<std::uint8_t> ScriptRuntime::export_breaker_state() const {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(kStateMagic[i]);
    }
    out.push_back(kStateVersion);

    std::uint32_t quarantined = 0;
    for (const auto& [name, br] : breakers_) {
        if (br.quarantined_until != 0) {
            ++quarantined;
        }
    }
    put_u32(out, quarantined);
    for (const auto& [name, br] : breakers_) {
        if (br.quarantined_until == 0) {
            continue;
        }
        put_str(out, name);
        put_u64(out, br.quarantined_until);
        put_u64(out, br.quarantine_span);
    }

    put_u32(out, static_cast<std::uint32_t>(warn_ticks_.size()));
    for (const auto& [chunk, stamp] : warn_ticks_) {
        put_str(out, chunk);
        put_u64(out, stamp);
    }
    return out;
}

bool ScriptRuntime::import_breaker_state(const std::vector<std::uint8_t>& blob) {
    BlobReader r{blob.data(), blob.size()};
    const std::uint8_t* magic = nullptr;
    std::uint8_t version = 0;
    if (!r.bytes(4, &magic) || magic[0] != kStateMagic[0] || magic[1] != kStateMagic[1] ||
        magic[2] != kStateMagic[2] || magic[3] != kStateMagic[3] || !r.u8(version) ||
        version != kStateVersion) {
        return false;
    }

    std::map<std::string, ModuleBreaker> breakers;
    std::uint32_t count = 0;
    if (!r.u32(count)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string name;
        std::uint64_t until = 0;
        std::uint64_t span = 0;
        if (!r.str(name) || !r.u64(until) || !r.u64(span)) {
            return false;
        }
        breakers.emplace(std::move(name),
                         ModuleBreaker{{}, until, span});
    }

    std::map<std::string, std::uint64_t> warns;
    if (!r.u32(count)) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        std::string chunk;
        std::uint64_t stamp = 0;
        if (!r.str(chunk) || !r.u64(stamp)) {
            return false;
        }
        warns.emplace(std::move(chunk), stamp);
    }

    if (r.off != r.size) {
        // trailing bytes = format mismatch (reject, guards against
        // truncation/splicing)
        return false;
    }

    // atomic face swap: takes effect only if parsing fully succeeded
    breakers_ = std::move(breakers);
    warn_ticks_ = std::move(warns);
    return true;
}

// ---- §3.4 contract table load: compile → structural validation → route
// integrity gate → atomic commit ----

bool ScriptRuntime::resolve_handler(const std::string& handler) {
    const std::size_t dot = handler.find('.');
    if (dot == std::string::npos) {
        raw_getglobal(L_, handler.c_str());
        if (lua_isfunction(L_, -1)) {
            return true;  // [func]
        }
        lua_pop(L_, 1);
        return false;
    }
    const std::string mod = handler.substr(0, dot);
    const std::string fn = handler.substr(dot + 1);
    if (fn.empty() || fn.find('.') != std::string::npos) {
        return false;  // only a single module.func dot path is supported
    }
    raw_getglobal(L_, mod.c_str());
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        return false;
    }
    raw_getfield(L_, -1, fn.c_str());
    if (lua_isfunction(L_, -1)) {
        lua_remove(L_, -2);  // [func]
        return true;
    }
    lua_pop(L_, 2);
    return false;
}

bool ScriptRuntime::load_contract(const std::string& source) {
    // Compile (same §3.5 cache face as swap_module) + evaluate; failure at any
    // step leaves the old table / old data face untouched (§3.4 follows the same
    // protocol as §3.2).
    bool contract_from_cache = false;
    if (load_source("contract", source, contract_from_cache) != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kSyntax, "contract", msg);
        return false;
    }
    if (lua_pcall(L_, 0, 1, 0) != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kRuntime, "contract", msg);
        return false;
    }
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kRuntime, "contract",
              "contract did not return a table");
        return false;
    }
    // routes is required: msg_id → handler name.
    raw_getfield(L_, -1, "routes");  // [table, routes]
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 2);
        fault(ScriptFaultEvent::Kind::kRuntime, "contract", "missing routes table");
        return false;
    }
    std::map<std::uint32_t, std::string> routes;
    lua_pushnil(L_);  // [table, routes, nil]
    while (lua_next(L_, -2) != 0) {  // [table, routes, key, value]
        const bool keyed = lua_isinteger(L_, -2) && lua_isstring(L_, -1);
        std::string handler = keyed ? lua_tostring(L_, -1) : "";
        // integrity gate: no Lua handler = reject swap
        bool ok = keyed && resolve_handler(handler);
        if (ok) {
            lua_pop(L_, 1);  // func
            routes.emplace(static_cast<std::uint32_t>(lua_tointeger(L_, -2)),
                           std::move(handler));
        } else {
            fault(ScriptFaultEvent::Kind::kRuntime, "contract",
                  "route handler missing: " +
                      (handler.empty() ? std::string("(malformed entry)") : handler));
        }
        lua_pop(L_, 1);  // value
        if (!ok) {
            lua_pop(L_, 3);  // key, routes, table
            return false;
        }
    }
    lua_pop(L_, 1);  // routes → [table]
    // write_whitelist is optional: array of attr ids (§3.4 whitelist as data).
    std::vector<std::uint64_t> whitelist;
    raw_getfield(L_, -1, "write_whitelist");  // [table, wl]
    if (!lua_isnil(L_, -1)) {
        if (!lua_istable(L_, -1)) {
            lua_pop(L_, 2);
            fault(ScriptFaultEvent::Kind::kRuntime, "contract",
                  "write_whitelist not a table");
            return false;
        }
        const lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L_, -1));
        for (lua_Integer i = 1; i <= n; ++i) {
            lua_rawgeti(L_, -1, i);  // raw array read (lua_geti also goes through __index)
            if (lua_isinteger(L_, -1)) {
                whitelist.push_back(static_cast<std::uint64_t>(lua_tointeger(L_, -1)));
            }
            lua_pop(L_, 1);
        }
    }
    lua_pop(L_, 1);  // wl → [table]
    // version is optional.
    std::uint64_t version = 0;
    raw_getfield(L_, -1, "version");
    if (lua_isinteger(L_, -1)) {
        version = static_cast<std::uint64_t>(lua_tointeger(L_, -1));
    }
    lua_pop(L_, 1);
    // Everything passed → atomic commit: table and C++ data face take effect in
    // the same beat.
    raw_setglobal(L_, "contract");  // []
    contract_routes_ = std::move(routes);
    contract_whitelist_ = std::move(whitelist);
    contract_version_ = version;
    return true;
}

bool ScriptRuntime::call_route(std::uint32_t msg_id) {
    return call_route_args(msg_id, {});
}

bool ScriptRuntime::call_route_args(std::uint32_t msg_id, const std::vector<LuaValue>& args) {
    const auto it = contract_routes_.find(msg_id);
    if (it == contract_routes_.end()) {
        return false;
    }
    if (!resolve_handler(it->second)) {
        // Handler lost after contract load due to a hot swap (not present in the
        // new version) → refuse the call and record a fault.
        fault(ScriptFaultEvent::Kind::kRuntime, "contract",
              "route handler missing: " + it->second);
        return false;
    }
    for (const auto& v : args) {
        switch (v.type) {
            case LuaValue::Type::kNil: lua_pushnil(L_); break;
            case LuaValue::Type::kBool: lua_pushboolean(L_, v.b ? 1 : 0); break;
            case LuaValue::Type::kInt: lua_pushinteger(L_, v.i); break;
            case LuaValue::Type::kDouble: lua_pushnumber(L_, v.d); break;
            case LuaValue::Type::kString:
                lua_pushlstring(L_, v.s.data(), v.s.size());
                break;
        }
    }
    ++stats_.calls;
    used_instructions_ = 0;
    const auto t0 = steady_now_us();
    const int rc = lua_pcall(L_, static_cast<int>(args.size()), 0, 0);
    stats_.instructions += used_instructions_;
    profile_record(it->second.c_str(), used_instructions_, steady_now_us() - t0);
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(classify(rc, msg), it->second.c_str(), msg);
        return false;
    }
    warn_check(it->second.c_str(), used_instructions_);
    return true;
}

// ---- §7.1 attach eval: sandboxed execution at tick boundaries, admin channel
// face retained by the host ----

bool ScriptRuntime::eval_debug(const std::string& source, std::string& result) {
    // Same-tick rate limiting (prevents accidental ops from flooding the control
    // channel; 0 = unlimited).
    if (tick_ != debug_eval_tick_) {
        debug_eval_tick_ = tick_;
        debug_eval_count_ = 0;
    }
    if (config_.debug_eval_max_per_tick != 0 &&
        debug_eval_count_ >= config_.debug_eval_max_per_tick) {
        result = "rate limited";  // on failure result = raw error text (consumed by receipts/audit)
        fault(ScriptFaultEvent::Kind::kRuntime, "debug_eval", "rate limited");
        return false;
    }
    ++debug_eval_count_;
    ++stats_.debug_evals;
    // Expression first (REPL convention), falling back to statement execution on
    // compile failure.
    ++stats_.calls;
    used_instructions_ = 0;
    const auto t0 = steady_now_us();
    int rc = LUA_ERRSYNTAX;
    const std::string expr = "return " + source;
    if (luaL_loadbufferx(L_, expr.data(), expr.size(), "debug_eval", "t") == LUA_OK) {
        rc = lua_pcall(L_, 0, 1, 0);
    } else {
        lua_pop(L_, 1);  // expression compile error → fall back
        if (luaL_loadbufferx(L_, source.data(), source.size(), "debug_eval", "t") !=
            LUA_OK) {
            const std::string msg =
                lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
            lua_pop(L_, 1);
            result = msg;  // on failure result = raw error text
            fault(ScriptFaultEvent::Kind::kSyntax, "debug_eval", msg);
            return false;
        }
        rc = lua_pcall(L_, 0, 0, 0);
    }
    stats_.instructions += used_instructions_;
    profile_record("debug_eval", used_instructions_, steady_now_us() - t0);
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        result = msg;  // on failure result = raw error text
        fault(classify(rc, msg), "debug_eval", msg);
        return false;
    }
    // Result serialization: only the expression path has a return value (nil/no
    // value = empty string; non-convertible values give the type name).
    if (lua_gettop(L_) > 0 && !lua_isnil(L_, -1)) {
        std::size_t len = 0;
        const char* s = lua_tolstring(L_, -1, &len);
        if (!s) {
            s = lua_typename(L_, lua_type(L_, -1));
            len = std::strlen(s);
        }
        result.assign(s, std::min(len, config_.debug_eval_result_max));
        lua_pop(L_, 1);
    } else {
        result.clear();
        if (lua_gettop(L_) > 0) {
            lua_pop(L_, 1);  // nil from the expression path
        }
    }
    warn_check("debug_eval", used_instructions_);
    return true;
}

bool ScriptRuntime::call_string(const char* chunk, const std::string& source) {
    ++stats_.calls;
    used_instructions_ = 0;
    return run_chunk(chunk, source);
}

bool ScriptRuntime::call_global(const char* func) {
    ++stats_.calls;
    used_instructions_ = 0;
    raw_getglobal(L_, func);
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kRuntime, func, "not a function");
        return false;
    }
    const auto t0 = steady_now_us();
    const int rc = lua_pcall(L_, 0, 0, 0);
    stats_.instructions += used_instructions_;
    profile_record(func, used_instructions_, steady_now_us() - t0);
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(classify(rc, msg), func, msg);
        return false;
    }
    warn_check(func, used_instructions_);
    return true;
}

// §3.5 cache load: the "b" branch is taken only when all three manifest-triple
// checks pass. Only three invalidation rules (Lua version change / source
// change / loader logic change) re-run the pipeline at build time; at runtime
// any failing check (artifact missing/corrupt, manifest miss) = fall back to
// source compilation, so loading never fails because of the cache.
int ScriptRuntime::load_source(const char* chunk, const std::string& source,
                               bool& used_cache) {
    // Miss face falls back uniformly: count a miss, then compile from source "t"
    // (counts only while the cache is enabled — stats reflect the cache face
    // itself).
    auto fallback = [&]() -> int {
        ++stats_.cache_misses;
        return luaL_loadbufferx(L_, source.data(), source.size(), chunk, "t");
    };
    used_cache = false;
    if (bytecode_cache_dir_.empty()) {
        return luaL_loadbufferx(L_, source.data(), source.size(), chunk, "t");
    }
    if (!manifest_loaded_) {
        manifest_ = std::make_unique<std::vector<ManifestEntry>>(
            load_manifest(bytecode_cache_dir_ + "/manifest"));
        manifest_loaded_ = true;
    }
    for (const auto& e : *manifest_) {
        if (e.name != chunk) {
            continue;
        }
        // Rule 1, source changed: manifest source hash differs from the current
        // source = fall back (the pipeline should re-run).
        if (e.source_hash !=
            fnv1a64(reinterpret_cast<const std::uint8_t*>(source.data()),
                    source.size())) {
            return fallback();
        }
        // Rule 3, version changed: format signature (version + size set)
        // mismatch = fall back to source compilation.
        if (e.format_sig != bytecode_format_signature()) {
            return fallback();
        }
        std::vector<std::uint8_t> bytes;
        if (!read_bytes_file(bytecode_cache_dir_ + "/" + std::string(chunk) + ".luac",
                             bytes)) {
            return fallback();
        }
        // Artifact corrupt (whole-block hash mismatch) = fall back; never load
        // suspicious bytecode.
        if (e.bytecode_hash != fnv1a64(bytes.data(), bytes.size())) {
            return fallback();
        }
        const int rc = luaL_loadbufferx(L_, reinterpret_cast<const char*>(bytes.data()),
                                        bytes.size(), chunk, "b");
        if (rc != LUA_OK) {
            lua_pop(L_, 1);
            return fallback();
        }
        used_cache = true;
        ++stats_.cache_hits;
        return rc;
    }
    return fallback();  // manifest has no entry for this chunk (not precompiled)
}

bool ScriptRuntime::run_chunk(const char* chunk, const std::string& source) {
    bool chunk_from_cache = false;
    if (load_source(chunk, source, chunk_from_cache) != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kSyntax, chunk, msg);
        return false;
    }
    const auto t0 = steady_now_us();
    const int rc = lua_pcall(L_, 0, 0, 0);
    stats_.instructions += used_instructions_;
    profile_record(chunk, used_instructions_, steady_now_us() - t0);
    if (rc != LUA_OK) {
        const std::string msg = lua_tostring(L_, -1) ? lua_tostring(L_, -1) : "";
        lua_pop(L_, 1);
        fault(classify(rc, msg), chunk, msg);
        return false;
    }
    warn_check(chunk, used_instructions_);  // §6.1 WARN: ≥80% of budget used
    return true;
}

void ScriptRuntime::set_global_string(const char* name, const std::string& value) {
    lua_pushlstring(L_, value.data(), value.size());
    raw_setglobal(L_, name);
}

std::string ScriptRuntime::get_global_string(const char* name) {
    raw_getglobal(L_, name);
    size_t len = 0;
    const char* s = lua_tolstring(L_, -1, &len);  // boolean conversion failure returns empty
    std::string out(s ? s : "", s ? len : 0u);
    lua_pop(L_, 1);
    return out;
}

bool ScriptRuntime::get_global_bool(const char* name) {
    raw_getglobal(L_, name);
    const bool out = lua_isboolean(L_, -1) && lua_toboolean(L_, -1) != 0;
    lua_pop(L_, 1);
    return out;
}

void ScriptRuntime::reset_budget() { used_instructions_ = 0; }

std::size_t ScriptRuntime::memory_used() const { return allocated_; }

ScriptFaultEvent::Kind ScriptRuntime::classify(int rc, const std::string& msg) const {
    if (rc == LUA_ERRMEM) {
        return ScriptFaultEvent::Kind::kMemoryLimit;
    }
    if (msg.find("instruction budget") != std::string::npos) {
        return ScriptFaultEvent::Kind::kInstructionBudget;
    }
    return ScriptFaultEvent::Kind::kRuntime;
}

void ScriptRuntime::fault(ScriptFaultEvent::Kind kind, const char* chunk,
                          const std::string& msg) {
    ++stats_.faults;
    if (kind == ScriptFaultEvent::Kind::kInstructionBudget) {
        // §7.3 over-budget events enter the state face (which chunk triggered,
        // this call's consumption; the event face still fires in the same beat).
        if (over_budget_history_.size() == kOverBudgetCap) {
            over_budget_history_.pop_front();
        }
        over_budget_history_.push_back(
            OverBudgetRecord{chunk, tick_, used_instructions_,
                             config_.instruction_budget});
    }
    switch (kind) {
        case ScriptFaultEvent::Kind::kSyntax:
            ++stats_.fault_syntax;
            break;
        case ScriptFaultEvent::Kind::kRuntime:
            ++stats_.fault_runtime;
            break;
        case ScriptFaultEvent::Kind::kMemoryLimit:
            ++stats_.fault_memory;
            break;
        case ScriptFaultEvent::Kind::kInstructionBudget:
            ++stats_.fault_budget;
            break;
        case ScriptFaultEvent::Kind::kWarnBudget:
        case ScriptFaultEvent::Kind::kCircuitTripped:
        case ScriptFaultEvent::Kind::kCircuitRecovered:
            break;  // not fault-level (emitted directly via send, not counted here)
    }
    send(ScriptFaultEvent{kind, chunk, msg});
}

void ScriptRuntime::send(ScriptFaultEvent&& e) {
    e.ts_wall_ms = wall_now_ms();
    e.tick = tick_;
    e.consumed = used_instructions_;
    e.budget = config_.instruction_budget;
    if (sink_) {
        sink_(e);
    }
}

void ScriptRuntime::warn_check(const char* chunk, std::uint64_t consumed) {
    const std::uint32_t pct = config_.warn_threshold_percent;
    if (pct == 0 || config_.instruction_budget == 0 ||
        consumed * 100 < config_.instruction_budget * pct) {
        return;  // under threshold / disabled / unlimited budget: silent
    }
    const auto it = warn_ticks_.find(chunk);
    // Store tick+1 (0 = never WARNed) so a first warning at tick 0 is not
    // misjudged as already warned.
    const std::uint64_t stamp = it != warn_ticks_.end() ? it->second : 0;
    if (stamp != 0 && tick_ - (stamp - 1) < kWarnDebounceTicks) {
        return;  // §6.1 debounce: at most one per chunk within 256 ticks
    }
    warn_ticks_[chunk] = tick_ + 1;
    ++stats_.budget_warns;
    send(ScriptFaultEvent{ScriptFaultEvent::Kind::kWarnBudget, chunk,
                          "instruction budget near limit"});
}

// ---- §8 async base (L1 handoff + L2 coroutine face) ----

void ScriptRuntime::install_async_surface_() {
    // coroutine.create/wrap/resume replacement: the stdlib originals do not
    // register — script-created coroutines must enter the registry (§7.2 listing
    // + instruction hook), and the first run must mark started (the lazy
    // terminal-sweep criterion), otherwise the listing has blind spots or
    // entries stuck ready forever. status/yield stay stdlib (the same thread
    // object; the host only adds registration). The stdlib table has no
    // metatable, so raw set is safe too.
    raw_getglobal(L_, "coroutine");                  // [coro]
    lua_pushstring(L_, "create");                    // [coro, "create"]
    lua_pushcfunction(L_, coroutine_create_impl_);   // [coro, "create", fn]
    lua_rawset(L_, -3);                              // coro.create = fn → [coro]
    lua_pushstring(L_, "wrap");
    lua_pushcfunction(L_, coroutine_wrap_impl_);
    lua_rawset(L_, -3);                              // [coro]
    lua_pushstring(L_, "resume");
    lua_pushcfunction(L_, coroutine_resume_impl_);
    lua_rawset(L_, -3);                              // [coro]
    lua_pop(L_, 1);                                  // []

    // apollo.async = { call = ... } (nested global table; apollo is created
    // first if absent — during the ctor no script is running, so raw
    // create/fetch is safe).
    lua_newtable(L_);                                // [async]
    lua_pushcfunction(L_, async_call_impl_);
    lua_setfield(L_, -2, "call");                    // [async]
    raw_getglobal(L_, "apollo");                     // [async, apollo?]
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);                              // [async]
        lua_newtable(L_);                            // [async, t]
        raw_setglobal(L_, "apollo");                 // [async]
        raw_getglobal(L_, "apollo");                 // [async, apollo]
    }
    lua_pushstring(L_, "async");                     // [async, apollo, "async"]
    lua_pushvalue(L_, -3);                           // [.., "async", async]
    lua_rawset(L_, -3);                              // apollo.async = async → [async, apollo]
    lua_pop(L_, 2);
}

void ScriptRuntime::register_async_service(const char* name, AsyncHandler handler,
                                           std::uint64_t timeout_ms) {
    async_services_[name] = AsyncService{std::move(handler), timeout_ms};
}

void ScriptRuntime::set_async_validator(
    std::function<bool(const LuaCoroutineInfo&)> validator) {
    async_validator_ = std::move(validator);
}

std::uint64_t ScriptRuntime::register_coroutine_(lua_State* T, std::string origin,
                                                 std::string module) {
    // T must be at the top of the L_ stack: registry anchor (a suspended
    // coroutine is then not GC'd), popped afterwards.
    const int ref = luaL_ref(L_, LUA_REGISTRYINDEX);
    const std::uint64_t handle = next_coroutine_handle_++;
    CoroutineEntry e;
    e.thread = T;
    e.thread_ref = ref;
    e.origin = std::move(origin);
    e.module = std::move(module);
    e.born_tick = tick_;
    coroutines_.emplace(handle, std::move(e));
    coroutine_by_thread_[T] = handle;
    return handle;
}

std::map<std::uint64_t, ScriptRuntime::CoroutineEntry>::iterator
ScriptRuntime::drop_coroutine_(CoroutineMap::iterator it) {
    luaL_unref(L_, LUA_REGISTRYINDEX, it->second.thread_ref);
    coroutine_by_thread_.erase(it->second.thread);
    return coroutines_.erase(it);
}

bool ScriptRuntime::call_coroutine(const std::string& module, const char* func) {
    auto bit = breakers_.find(module);
    if (bit != breakers_.end() && bit->second.quarantined_until != 0 &&
        tick_ < bit->second.quarantined_until) {
        ++stats_.circuit_rejects;  // short-circuit during quarantine, never enters Lua
        return false;
    }
    ++stats_.calls;
    used_instructions_ = 0;
    raw_getglobal(L_, module.c_str());
    if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        fault(ScriptFaultEvent::Kind::kRuntime, module.c_str(), "module not a table");
        return false;
    }
    raw_getfield(L_, -1, func);
    if (!lua_isfunction(L_, -1)) {
        lua_pop(L_, 2);
        fault(ScriptFaultEvent::Kind::kRuntime, module.c_str(),
              "handler not a function");
        return false;
    }
    // [module, func] → carried by a new coroutine thread (§8.2: business that
    // spans yields runs in coroutine form)
    lua_newthread(L_);                            // [module, func, T]
    lua_sethook(lua_tothread(L_, -1), script_hook, LUA_MASKCOUNT,
                static_cast<int>(kHookStep));
    lua_insert(L_, -2);                           // [module, T, func]
    lua_State* T = lua_tothread(L_, -2);
    lua_xmove(L_, T, 1);                          // func → T；L_: [module, T]
    const std::uint64_t handle =
        register_coroutine_(T, module + ":" + func, module);  // pops T → [module]
    lua_pop(L_, 1);
    auto& e = coroutines_[handle];
    e.started = true;
    const auto t0 = steady_now_us();
    int nres = 0;
    const int rc = lua_resume(T, L_, 0, &nres);
    stats_.instructions += used_instructions_;
    profile_record(e.origin.c_str(), used_instructions_, steady_now_us() - t0);
    return finalize_resume_(handle, rc, nres);
}

bool ScriptRuntime::finalize_resume_(std::uint64_t handle, int rc, int nres,
                                      bool injected_error) {
    auto eit = coroutines_.find(handle);
    if (eit == coroutines_.end()) {
        return rc == LUA_OK;
    }
    CoroutineEntry& e = eit->second;
    if (rc == LUA_OK) {
        // results delivered (wrap fetches them on the script side), stack face
        // cleared
        lua_settop(e.thread, 0);
        if (!e.module.empty()) {
            breaker_on_success(e.module);
        }
        warn_check(e.origin.c_str(), used_instructions_);
        drop_coroutine_(eit);
        return true;
    }
    if (rc == LUA_YIELD) {
        if (!e.awaiting) {
            // bare yield (script-managed suspension); await already recorded
            // its reason in the call impl
            e.reason = "yield";
        }
        return true;
    }
    // Execution error: the coroutine terminates (§8.3 rule 2 — catchable by a
    // script-side pcall; here it goes through §6 auditing).
    const std::string msg = lua_tostring(e.thread, -1) ? lua_tostring(e.thread, -1) : "";
    lua_settop(e.thread, 0);
    fault(classify(rc, msg), e.origin.c_str(), msg);
    // Injected errors (timeout/cancel/invalidated) are host-initiated
    // operational terminal states and do not count toward the module breaker —
    // otherwise a shutdown cancel would push every business module into
    // quarantine; only real execution errors are attributed to the breaker.
    if (!injected_error && !e.module.empty()) {
        breaker_on_fault(e.module, false);
    }
    drop_coroutine_(eit);
    return false;
}

void ScriptRuntime::resume_with_completion_(std::uint64_t handle,
                                            AsyncCompletion&& comp) {
    auto eit = coroutines_.find(handle);
    if (eit == coroutines_.end()) {
        return;
    }
    CoroutineEntry& e = eit->second;
    e.awaiting = false;
    e.request_id = 0;
    e.reason.clear();
    e.timeout_ms = 0;
    e.deadline_ms = 0;
    const bool injected = comp.cause != AsyncCause::kDone;
    const std::uint64_t rid = comp.request_id;
    async_delivered_[rid] = std::move(comp);
    ++stats_.calls;
    used_instructions_ = 0;
    const auto t0 = steady_now_us();
    int nres = 0;
    const int rc = lua_resume(e.thread, L_, 0, &nres);
    stats_.instructions += used_instructions_;
    profile_record(e.origin.c_str(), used_instructions_, steady_now_us() - t0);
    async_delivered_.erase(rid);  // cont consumed it; defensive cleanup of leftovers
    finalize_resume_(handle, rc, nres, injected);
}

int ScriptRuntime::async_call_impl_(lua_State* L) {
    // This function is a mandatory C++ frame on the luaL_error longjmp path —
    // only trivial locals (pointers/iterators) live on the frame, the same
    // discipline as the other error hosts in this file (sandbox_load,
    // coroutine_wrap_resume_, etc.); all RAII handoff objects sink into
    // submit_, and only after it returns normally do we yield. MSVC's longjmp
    // performs SEH unwinding by consulting the C++ EH state machine; sharing a
    // frame with vector/string destructor state crashes (observed 0xc0000005 in
    // Windows Release).
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    const char* svc = luaL_checkstring(L, 1);
    if (L == self->L_) {
        return luaL_error(L, "apollo.async.call outside coroutine");
    }
    auto sit = self->async_services_.find(svc);
    if (sit == self->async_services_.end()) {
        return luaL_error(L, "async service not registered: %s", svc);
    }
    auto tit = self->coroutine_by_thread_.find(L);
    if (tit == self->coroutine_by_thread_.end()) {
        return luaL_error(L, "async: untracked coroutine");
    }
    auto eit = self->coroutines_.find(tit->second);
    if (eit == self->coroutines_.end()) {
        return luaL_error(L, "async: untracked coroutine");
    }
    const std::uint64_t rid = self->async_call_submit_(
        L, svc, sit->second, tit->second, eit->second);
    return lua_yieldk(L, 0, static_cast<lua_KContext>(rid), async_cont_);
}

std::uint64_t ScriptRuntime::async_call_submit_(lua_State* L, const char* svc,
                                                AsyncService& service,
                                                std::uint64_t handle,
                                                CoroutineEntry& e) {
    std::vector<LuaValue> args;
    const int n = lua_gettop(L);
    args.reserve(static_cast<std::size_t>(n > 1 ? n - 1 : 0));
    for (int i = 2; i <= n; ++i) {
        args.push_back(read_async_arg(L, i));
    }
    const std::uint64_t rid = next_request_id_++;
    const std::uint64_t timeout =
        service.timeout_ms != 0 ? service.timeout_ms
                                : config_.async_default_timeout_ms;
    e.awaiting = true;
    e.request_id = rid;
    e.reason = std::string("await ") + svc;
    e.timeout_ms = timeout;
    e.deadline_ms = timeout != 0 ? steady_now_ms() + timeout : 0;
    async_pending_[rid] = handle;
    ++stats_.async_requests;
    {
        // Accept and return (L0 discipline: never block the owning thread).
        // This helper as a whole returns normally before the yield — the args
        // vector's destruction follows the regular C++ path on return, and the
        // suspension point (lua_yieldk skips the stack without C++ destruction)
        // never straddles any RAII frame.
        std::vector<LuaValue> handler_args = std::move(args);
        service.handler(rid, handler_args);
    }
    return rid;
}

int ScriptRuntime::async_cont_(lua_State* L, int /*status*/, lua_KContext ctx) {
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    const auto rid = static_cast<std::uint64_t>(ctx);
    auto it = self->async_delivered_.find(rid);
    if (it == self->async_delivered_.end()) {
        lua_pushliteral(L, "async internal: completion missing");
        return lua_error(L);
    }
    AsyncCompletion comp = std::move(it->second);
    self->async_delivered_.erase(it);
    if (comp.cause != AsyncCause::kDone) {
        // timeout/cancel/failure/invalidated → the coroutine terminates with an
        // error (§8.3 rules 2/3; caught by a script-side pcall, routed through
        // §6 error auditing). The error string is copied into Lua first, then
        // the host-side copy is released via swap — lua_error skips the stack
        // without C++ destruction, and string move-assign does not free the
        // left-hand heap buffer for an SSO rvalue, so it must be swapped out
        // explicitly.
        lua_pushlstring(L, comp.error.data(), comp.error.size());
        std::string().swap(comp.error);
        return lua_error(L);
    }
    push_async_value(L, comp.value);
    return 1;
}

int ScriptRuntime::coroutine_create_impl_(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    lua_newthread(L);                              // [f, T]
    lua_sethook(lua_tothread(L, -1), script_hook, LUA_MASKCOUNT,
                static_cast<int>(kHookStep));
    lua_insert(L, -2);                             // [T, f]
    lua_State* T = lua_tothread(L, -2);
    lua_xmove(L, T, 1);                            // f → T；L: [T]
    const std::uint64_t handle = self->register_coroutine_(T, "coroutine.create", "");
    lua_rawgeti(L, LUA_REGISTRYINDEX, self->coroutines_[handle].thread_ref);
    return 1;
}

int ScriptRuntime::coroutine_wrap_impl_(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    lua_newthread(L);                              // [f, T]
    lua_sethook(lua_tothread(L, -1), script_hook, LUA_MASKCOUNT,
                static_cast<int>(kHookStep));
    lua_insert(L, -2);                             // [T, f]
    lua_State* T = lua_tothread(L, -2);
    lua_xmove(L, T, 1);                            // f → T；L: [T]
    const std::uint64_t handle =
        self->register_coroutine_(T, "coroutine.wrap", "");  // pops T
    lua_rawgeti(L, LUA_REGISTRYINDEX,
                self->coroutines_[handle].thread_ref);   // re-push T
    lua_pushcclosure(L, coroutine_wrap_resume_, 1);  // T as upvalue
    return 1;
}

int ScriptRuntime::coroutine_wrap_resume_(lua_State* L) {
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    lua_State* T = lua_tothread(L, lua_upvalueindex(1));
    auto tit = self->coroutine_by_thread_.find(T);
    const std::uint64_t handle =
        tit != self->coroutine_by_thread_.end() ? tit->second : 0;
    // Take the pointer directly (string inside the map, valid for the function's
    // lifetime): lua_error skips the stack without C++ destruction, so the
    // error path must not straddle heap-string locals.
    const char* origin = "coroutine.wrap";
    if (handle != 0) {
        auto eit = self->coroutines_.find(handle);
        if (eit != self->coroutines_.end()) {
            eit->second.started = true;  // mark the first run (lazy-sweep criterion)
            origin = eit->second.origin.c_str();
        }
    }
    const int n = lua_gettop(L);
    lua_xmove(L, T, n);
    ++self->stats_.calls;
    self->used_instructions_ = 0;
    const auto t0 = steady_now_us();
    int nres = 0;
    const int rc = lua_resume(T, L, n, &nres);
    self->stats_.instructions += self->used_instructions_;
    self->profile_record(origin, self->used_instructions_,
                         steady_now_us() - t0);
    if (rc == LUA_OK || rc == LUA_YIELD) {
        if (rc == LUA_YIELD && handle != 0) {
            auto eit = self->coroutines_.find(handle);
            if (eit != self->coroutines_.end() && !eit->second.awaiting) {
                eit->second.reason = "yield";  // bare yield: record the reason
            }
        }
        lua_xmove(T, L, nres);
        return nres;
    }
    // wrap semantics: the error is thrown to the caller (pcall catch face);
    // terminal-state lazy sweeping belongs to snapshot.
    lua_xmove(T, L, 1);
    return lua_error(L);
}

int ScriptRuntime::coroutine_resume_impl_(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_pushlightuserdata(L, const_cast<char*>(&kSelfKey));
    lua_gettable(L, LUA_REGISTRYINDEX);
    auto* self = static_cast<ScriptRuntime*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    if (!self) {
        return luaL_error(L, "async: runtime missing");
    }
    lua_State* T = lua_tothread(L, 1);
    auto tit = self->coroutine_by_thread_.find(T);
    const std::uint64_t handle =
        tit != self->coroutine_by_thread_.end() ? tit->second : 0;
    if (handle != 0) {
        auto eit = self->coroutines_.find(handle);
        if (eit != self->coroutines_.end()) {
            eit->second.started = true;  // mark the first run (lazy-sweep criterion)
        }
    }
    const int n = lua_gettop(L) - 1;               // everything besides co is an argument
    for (int i = 2; i <= n + 1; ++i) {             // [co, a1..an]
        lua_pushvalue(L, i);
        lua_xmove(L, T, 1);
    }
    ++self->stats_.calls;
    self->used_instructions_ = 0;
    const auto t0 = steady_now_us();
    int nres = 0;
    const int rc = lua_resume(T, L, n, &nres);
    self->stats_.instructions += self->used_instructions_;
    if (handle != 0) {
        auto eit = self->coroutines_.find(handle);
        if (eit != self->coroutines_.end()) {
            self->profile_record(eit->second.origin.c_str(),
                                 self->used_instructions_, steady_now_us() - t0);
            if (rc == LUA_YIELD && !eit->second.awaiting) {
                eit->second.reason = "yield";
            }
        }
    }
    if (rc == LUA_OK || rc == LUA_YIELD) {
        lua_pushboolean(L, 1);                     // stdlib semantics: true + results
        lua_xmove(T, L, nres);
        return nres + 1;
    }
    lua_pushboolean(L, 0);                         // false + error object
    lua_xmove(T, L, 1);
    return 2;
}

void ScriptRuntime::complete_async(std::uint64_t request_id, const LuaValue& value) {
    std::lock_guard<std::mutex> guard(async_mtx_);
    completions_.push_back(AsyncCompletion{request_id, AsyncCause::kDone, "", value});
}

void ScriptRuntime::fail_async(std::uint64_t request_id, std::string error) {
    std::lock_guard<std::mutex> guard(async_mtx_);
    completions_.push_back(
        AsyncCompletion{request_id, AsyncCause::kError, std::move(error), {}});
}

void ScriptRuntime::cancel_pending(const char* reason) {
    std::lock_guard<std::mutex> guard(async_mtx_);
    for (auto& kv : coroutines_) {
        if (kv.second.awaiting) {
            completions_.push_back(AsyncCompletion{
                kv.second.request_id, AsyncCause::kCancelled,
                std::string("cancelled: ") + (reason ? reason : ""), {}});
        }
    }
}

void ScriptRuntime::drain_async() {
    // 1) Timeout sweep (§8.3 rule 3: a timeout arriving first resumes the
    // coroutine with the timeout error; the late result is dropped and counted).
    const std::uint64_t now = steady_now_ms();
    {
        std::lock_guard<std::mutex> guard(async_mtx_);
        for (auto& kv : coroutines_) {
            CoroutineEntry& e = kv.second;
            if (e.awaiting && e.deadline_ms != 0 && now >= e.deadline_ms) {
                completions_.push_back(AsyncCompletion{
                    e.request_id, AsyncCause::kTimeout, "timeout", {}});
            }
        }
    }
    // 2) Take the completion queue (including cancel-synthesized ones;
    // completions arriving during complete_async wait for the next beat).
    std::deque<AsyncCompletion> queue;
    {
        std::lock_guard<std::mutex> guard(async_mtx_);
        queue.swap(completions_);
    }
    // 3) Deliver one by one: ownerless completions are dropped and counted →
    // validator → resume.
    while (!queue.empty()) {
        AsyncCompletion comp = std::move(queue.front());
        queue.pop_front();
        auto pit = async_pending_.find(comp.request_id);
        if (pit == async_pending_.end()) {
            ++stats_.async_late;  // late/duplicate/ownerless completion: drop + count
            continue;
        }
        const std::uint64_t handle = pit->second;
        async_pending_.erase(pit);
        auto eit = coroutines_.find(handle);
        if (eit == coroutines_.end()) {
            ++stats_.async_late;
            continue;
        }
        CoroutineEntry& e = eit->second;
        if (comp.cause == AsyncCause::kDone && async_validator_) {
            LuaCoroutineInfo info;
            info.handle = handle;
            info.origin = e.origin;
            info.suspend_reason = e.reason;
            info.pending_request = e.request_id;
            if (!async_validator_(info)) {
                comp.cause = AsyncCause::kInvalid;
                comp.error = "context invalid (re-validate failed)";
            }
        }
        switch (comp.cause) {
            case AsyncCause::kDone: ++stats_.async_completed; break;
            case AsyncCause::kError: ++stats_.async_failed; break;
            case AsyncCause::kTimeout: ++stats_.async_timeouts; break;
            case AsyncCause::kCancelled: ++stats_.async_cancelled; break;
            case AsyncCause::kInvalid: ++stats_.async_invalid; break;
        }
        resume_with_completion_(handle, std::move(comp));
    }
}

std::vector<LuaCoroutineInfo> ScriptRuntime::coroutine_snapshot() {
    std::vector<LuaCoroutineInfo> out;
    for (auto it = coroutines_.begin(); it != coroutines_.end();) {
        CoroutineEntry& e = it->second;
        const int st = lua_status(e.thread);
        // Lazy sweep: started, not suspended, and finished (LUA_OK = ran to
        // completion; an error code = script-side resume wrap-up failed) — the
        // listing only shows live entries.
        if (e.started && !e.awaiting &&
            (st == LUA_OK || (st != LUA_OK && st != LUA_YIELD))) {
            it = drop_coroutine_(it);
            continue;
        }
        LuaCoroutineInfo info;
        info.handle = it->first;
        info.origin = e.origin;
        info.born_tick = e.born_tick;
        info.age_ticks = tick_ - e.born_tick;
        if (e.awaiting) {
            info.status = "suspended";
            info.suspend_reason = e.reason;
            info.pending_request = e.request_id;
            info.timeout_ms = e.timeout_ms;
        } else if (!e.started) {
            info.status = "ready";  // registered but never run (script created it without resuming)
        } else {
            info.status = "suspended";
            info.suspend_reason = e.reason.empty() ? "yield" : e.reason;
        }
        info.leaked = config_.async_leak_threshold_ticks != 0 &&
                      info.age_ticks >= config_.async_leak_threshold_ticks;
        out.push_back(std::move(info));
        ++it;
    }
    return out;  // map iteration = handles in ascending order
}

// ---- alloc/hook callback bridge (minimal friend face: single-field accessors) ----

void ScriptRuntime::release_bytes(std::size_t n) { allocated_ -= n; }

void ScriptRuntime::acquire_bytes(std::size_t n) { allocated_ += n; }

bool ScriptRuntime::exceeds_limit(std::size_t delta) const {
    return config_.memory_limit_bytes != 0 &&
           allocated_ + delta > config_.memory_limit_bytes;
}

std::uint64_t& ScriptRuntime::fault_memory_counter() { return stats_.fault_memory; }

void ScriptRuntime::tick_instructions(lua_State* L, lua_Integer step) {
    // L = the runtime that triggered the hook (main state or coroutine thread):
    // the over-budget error must be raised on the triggering state (the resume's
    // protected context lives on the coroutine thread; raising on a fixed L_
    // during coroutine execution would hit an unprotected longjmp → panic
    // abort).
    used_instructions_ += static_cast<std::uint64_t>(step);
    if (config_.instruction_budget != 0 &&
        used_instructions_ >= config_.instruction_budget) {
        luaL_error(L, "instruction budget exceeded");
    }
}

}  // namespace script
}  // namespace apollo
