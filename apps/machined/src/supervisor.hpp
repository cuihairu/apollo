#pragma once

// Machined supervision face (P3-1 batch F -- the "spawn/restart" half of term-contract
// §1.3; §7 contract: process spawning belongs to machined, restart policy = formation
// configuration, the mgr only consumes events and does no process management).
//
// Minimal closed loop: roster (name | component_id | command args...) -> spawn all
// during startup -> main loop reaps deaths with WNOHANG -> automatic restart with
// cap + linear backoff (give up and record once over the limit). Death/respawn
// events are logged as line text; cross-process death reporting (DeathNotify,
// G-1 closeout batch increment (1)) is merged by the main loop -- entries with a
// non-zero component_id go on the wire, zero = not in a formation, logged only.
//
// Platform contract: POSIX only (fork/execvp/waitpid) -- the deployment target is
// Linux servers; on Windows this file compiles to a no-op (warn and give up at
// roster load, the process-discovery face works as usual).
// Roster contract: one entry per line, `name | component_id | zone_id | command args...`
// (the component_id column may be omitted = 0, not in a formation; the zone_id column
// may additionally be omitted = 0, no Zone assigned -- the test is: the third field
// counts as the zone column only if it is purely numeric, otherwise it stays part of
// the command, keeping the old two-column format compatible),
// `#` comments and blank lines skipped; no quote escaping (skeleton stage, keep the
// command face simple).
// Zone-column consumer (§6 death-row window handling): death events carry zone_id,
// and the manager domain looks up the Zone row to enter the keep-alive window
// (baseappmgr --suspend-window-ticks).

#include <cstdint>
#include <string>
#include <vector>

namespace machined {

struct RosterEntry {
    std::string name;
    std::uint64_t component_id = 0;   // formation component number (0 = not in a formation, death not put on the wire)
    std::uint32_t zone_id = 0;        // hosting Zone (0 = unassigned; carried by death reports)
    std::string command;              // raw command string (for logs / re-assembly)
    std::vector<std::string> args;    // argv after whitespace splitting
};

// Load the roster file; false = file unreadable (an empty file is legal = empty table)
[[nodiscard]] bool load_roster(const std::string& path, std::vector<RosterEntry>& out);

struct SupervisorEvent {
    enum class Kind {
        Born,      // spawned successfully
        Died,      // child process exited (with exit code)
        Restarted, // restarted after backoff
        GivenUp,   // restarts exceeded the limit, given up
    };
    Kind kind;
    std::string name;
    std::uint64_t component_id = 0;  // formation component number (declared in roster; 0 = not in a formation)
    std::uint32_t zone_id = 0;       // hosting Zone (declared in roster; 0 = unassigned)
    int exit_code = 0;        // Died: exit code translated from the waitpid status
    int restart_count = 0;    // restarts so far (Restarted/GivenUp semantics)
};

class Supervisor {
public:
    // roster: the roster (copied into the supervision table; spawn_all spawns everything at startup);
    // restart_limit: per-entry restart cap (give up once over); backoff_base_ms: linear-backoff
    // base (delay before the n-th restart = n x backoff_base_ms)
    // run_dir: where `.run/<name>.pid` files are written (read by the dashboard formation
    // block; empty = write nothing).
    explicit Supervisor(const std::vector<RosterEntry>& roster, int restart_limit = 5,
                        std::uint32_t backoff_base_ms = 1000,
                        std::string run_dir = {});

    // Spawn every roster entry (append events to out). Idempotently skips when live children already exist
    void spawn_all(std::uint64_t now_ms, std::vector<SupervisorEvent>& out);

    // Main-loop reaping: non-blocking poll of all children; a death triggers a policy restart
    // (no restart during backoff, automatic respawn when due). The caller feeds ticks at a
    // ~50ms cadence (same source as the main loop)
    void poll(std::uint64_t now_ms, std::vector<SupervisorEvent>& out);

    // Shutdown face: send SIGTERM to every live child (no waiting -- skeleton contract)
    void terminate_all() noexcept;

    [[nodiscard]] std::size_t alive_count() const noexcept;

private:
    struct Child {
        RosterEntry entry;
        bool alive = false;
        int pid = -1;
        int restart_count = 0;
        std::uint64_t respawn_at_ms = 0;  // backoff deadline (0 = no retry scheduled)
    };

    void spawn_one(Child& c, std::uint64_t now_ms,
                   std::vector<SupervisorEvent>& out);

    std::vector<Child> children_;
    int restart_limit_;
    std::uint32_t backoff_base_ms_;
    std::string run_dir_;  // directory for `.run/<name>.pid` files (empty = write nothing)
};

} // namespace machined
