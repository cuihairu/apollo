// Cell script host wiring batch test (admin attach transport batch A):
//   - boot source load: the chunk's side effects are visible to the scene's runtime (read back via the §7.1 eval channel)
//   - missing boot file: no downtime (the fault flows through the runtime event surface, the cell keeps serving)
//   - idempotent attach of unattached scenes (gameLoop attaches every tick, a new scene takes effect next tick)
//   - debug eval enqueued → executed at the fixed debug point on the first Scene tick → result returned by id
// Observation discipline: ScriptRuntime has the single writer gameThread_ (scripting-lua §2), so its
// pointer is not asserted; all cross-thread observation goes through the Scene §7.1 queue (both the
// enqueue and return paths carry their own mutex).
// No GTest; plain asserts with a summary in main (the convention for directly compiled cell targets).
#include "world_app/cell_app.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define TEST_ASSERT(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "             \
                      << __LINE__ << std::endl;                                    \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (0)

using world_app::WorldAppConfig;
using world_app::CellApp;

// Poll the predicate until it holds (sleep ≥2ms per loop — the discipline against bare-spin flakes on macOS).
template <typename Pred>
bool poll_until(Pred&& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

// Server: boot path as needed; CellApp is a standalone host (after slice 3 removed the embedded
// kernel, the execution kernel no longer goes through WorldApp, and the script-host surface is
// driven directly on CellApp).
struct ServerEnd {
    WorldAppConfig config;
    std::unique_ptr<CellApp> cell;

    bool start(int tick_rate_ms) {
        config.tickRateMs = tick_rate_ms;
        try {
            cell = std::make_unique<CellApp>(config);
            cell->start();
        } catch (const std::exception& e) {
            std::cout << "  server start failed: " << e.what() << std::endl;
            return false;
        }
        return cell->isRunning();
    }
    void stop() {
        if (cell) {
            cell->stop();
            cell.reset();
        }
    }
};

// Temporary script source (binary mode + close the handle before deleting — the discipline for the two Windows on-disk pitfalls).
struct BootFile {
    std::string path;
    BootFile(const std::string& source,
             const char* name = "world_script_host_boot.lua")
        : path(name) {
        std::ofstream out(path, std::ios::binary);
        out << source;
    }
    ~BootFile() {
        if (!path.empty()) {
            std::remove(path.c_str());
        }
    }
};

// The default scene (the world's first creation = id 1) has the script host attached.
bool default_scene_attached(CellApp& cell) {
    auto* scene = cell.find_scene(1);
    return scene != nullptr && scene->script_attached();
}

// Submit an eval and wait for the returned result (via the §7.1 queue: enqueue/return carry their own mutex, thread-safe).
bool eval_and_await(CellApp& cell, std::uint64_t id, const std::string& source,
                    apollo::game::world::Scene::DebugEvalResult& out) {
    auto* scene = cell.find_scene(1);
    if (scene == nullptr || !scene->enqueue_debug_eval(id, source)) {
        return false;
    }
    bool done = poll_until([&] {
        auto batch = scene->drain_debug_eval_results();
        for (auto& r : batch) {
            if (r.id == id) {
                out = std::move(r);
                return true;
            }
        }
        return false;
    }, 5000);
    return done;
}

// ---------- boot execution + idempotent attach of the default scene ----------

bool test_boot_executes_and_scenes_attached() {
    std::cout << "Running: test_boot_executes_and_scenes_attached..." << std::endl;
    BootFile boot("cell_boot_ok = true\n");

    ServerEnd s;
    s.config.scriptBootFile = boot.path;
    TEST_ASSERT(s.start(10), "server started");

    // The default scene attaches automatically next tick (attach_script_to_scenes idempotently re-attaches every tick)
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "default scene attached");

    // The boot chunk's side effects are visible to the same runtime (§2: the runtime is created at
    // the start of gameThread, boot runs before the first-tick attach, so it is readable right after attach)
    apollo::game::world::Scene::DebugEvalResult r{};
    TEST_ASSERT(eval_and_await(*s.cell, 1, "tostring(cell_boot_ok)", r),
                "boot chunk visible through eval channel");
    TEST_ASSERT(r.ok, "boot global read ok");
    TEST_ASSERT(r.result == "true", "boot chunk executed");

    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Missing boot does not stop the cell ----------

bool test_missing_boot_file_keeps_cell_alive() {
    std::cout << "Running: test_missing_boot_file_keeps_cell_alive..." << std::endl;

    ServerEnd s;
    s.config.scriptBootFile = "world_script_host_no_such_boot.lua";
    TEST_ASSERT(s.start(10), "server started with missing boot file");

    // The runtime is still created as usual (a boot load failure only emits a warning), the scene attaches as usual
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene still attached after boot load failure");
    TEST_ASSERT(s.cell->isRunning(), "cell alive after boot load failure");

    // Still running after several ticks (gameLoop did not exit due to the load failure)
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    TEST_ASSERT(s.cell->isRunning(), "cell still running after several ticks");

    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- debug eval returned through the host tick window ----------

bool test_eval_reaches_scene_tick_window() {
    std::cout << "Running: test_eval_reaches_scene_tick_window..." << std::endl;

    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene attached");

    apollo::game::world::Scene::DebugEvalResult r{};
    TEST_ASSERT(eval_and_await(*s.cell, 7, "1+1", r), "eval result drained");
    TEST_ASSERT(r.ok, "eval ok");
    TEST_ASSERT(r.result == "2", "eval result value");

    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- eval error surface: syntax/runtime errors return ok=false without interrupting the host ----------

bool test_eval_error_keeps_host_alive() {
    std::cout << "Running: test_eval_error_keeps_host_alive..." << std::endl;

    ServerEnd s;
    TEST_ASSERT(s.start(10), "server started");
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene attached");

    apollo::game::world::Scene::DebugEvalResult bad{};
    TEST_ASSERT(eval_and_await(*s.cell, 9, "error('boom')", bad),
                "failing eval still returns a result");
    TEST_ASSERT(!bad.ok, "failing eval reports not-ok");

    // After failure the host keeps serving (later evals still succeed)
    apollo::game::world::Scene::DebugEvalResult after{};
    TEST_ASSERT(eval_and_await(*s.cell, 10, "'alive'", after),
                "eval accepted after failure");
    TEST_ASSERT(after.ok && after.result == "alive", "host still serving");

    TEST_ASSERT(s.cell->isRunning(), "cell alive after eval failure");
    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Host startup loading (§3.4): handler surface → contract → boot source ----------

bool test_contract_loads_at_boot_with_handlers() {
    std::cout << "Running: test_contract_loads_at_boot_with_handlers..." << std::endl;
    // The startup-order assertion serves three purposes: the boot source can read the contract global
    // = the contract landed before boot; the contract passes the load gate = the handler surface landed
    // before the contract (globals referenced by routes must already be in place).
    BootFile handlers("alpha_probe = function() end\n"
                      "beta_probe = function() end\n",
                      "world_script_host_handlers.lua");
    BootFile contract(
        "return {\n"
        "  routes = {\n"
        "    [42001] = 'alpha_probe',\n"
        "    [42002] = 'beta_probe',\n"
        "  },\n"
        "  write_whitelist = {},\n"
        "  version = 7,\n"
        "}\n",
        "world_script_host_contract.lua");
    BootFile boot("boot_seen_contract = tostring(contract and contract.version)\n");

    ServerEnd s;
    s.config.scriptHandersFile = handlers.path;
    s.config.scriptContractFile = contract.path;
    s.config.scriptBootFile = boot.path;
    TEST_ASSERT(s.start(10), "server started");

    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene attached");

    apollo::game::world::Scene::DebugEvalResult r{};
    TEST_ASSERT(eval_and_await(*s.cell, 21, "boot_seen_contract", r),
                "boot source ran");
    TEST_ASSERT(r.ok && r.result == "7", "contract loaded before boot source");

    apollo::game::world::Scene::DebugEvalResult route{};
    TEST_ASSERT(eval_and_await(*s.cell, 22, "tostring(contract.routes[42001])", route),
                "route readable through eval");
    TEST_ASSERT(route.ok && route.result == "alpha_probe", "routes data face live");

    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Load gate: a missing handler rejects loading + the cell keeps running ----------

bool test_contract_gate_rejects_missing_handler() {
    std::cout << "Running: test_contract_gate_rejects_missing_handler..." << std::endl;
    // routes references an undefined handler → the gate rejects loading (no atomic commit happens) →
    // the contract global does not exist; the cell keeps serving (same discipline as the boot source).
    BootFile contract(
        "return { routes = { [42003] = 'gamma_probe' }, version = 1 }\n",
        "world_script_host_contract_bad.lua");

    ServerEnd s;
    s.config.scriptContractFile = contract.path;
    TEST_ASSERT(s.start(10), "server started");
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene still attached after contract rejection");

    apollo::game::world::Scene::DebugEvalResult r{};
    TEST_ASSERT(eval_and_await(*s.cell, 23, "tostring(contract)", r),
                "eval served after contract rejection");
    TEST_ASSERT(r.ok && r.result == "nil", "rejected contract not committed");

    TEST_ASSERT(s.cell->isRunning(), "cell alive after contract rejection");
    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Missing contract file: warn + continue ----------

bool test_missing_contract_file_keeps_cell_alive() {
    std::cout << "Running: test_missing_contract_file_keeps_cell_alive..." << std::endl;

    ServerEnd s;
    s.config.scriptContractFile = "world_script_host_no_such_contract.lua";
    TEST_ASSERT(s.start(10), "server started with missing contract file");
    TEST_ASSERT(poll_until([&] { return default_scene_attached(*s.cell); }, 5000),
                "scene attached after missing contract file");

    apollo::game::world::Scene::DebugEvalResult r{};
    TEST_ASSERT(eval_and_await(*s.cell, 24, "tostring(contract)", r),
                "eval served after missing contract file");
    TEST_ASSERT(r.ok && r.result == "nil", "no contract global");
    TEST_ASSERT(s.cell->isRunning(), "cell alive after missing contract file");

    s.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

int main() {
    int failed = 0;
    if (!test_boot_executes_and_scenes_attached()) ++failed;
    if (!test_missing_boot_file_keeps_cell_alive()) ++failed;
    if (!test_eval_reaches_scene_tick_window()) ++failed;
    if (!test_eval_error_keeps_host_alive()) ++failed;
    if (!test_contract_loads_at_boot_with_handlers()) ++failed;
    if (!test_contract_gate_rejects_missing_handler()) ++failed;
    if (!test_missing_contract_file_keeps_cell_alive()) ++failed;
    if (failed == 0) {
        std::cout << "ALL CELL SCRIPT HOST TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " cell script host test(s) failed" << std::endl;
    return 1;
}
