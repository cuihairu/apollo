#include "supervisor.hpp"

#include "apollo/core/log/log_manager.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <system_error>
#include <utility>

#if !defined(_WIN32)

#include <unistd.h>
#include <sys/wait.h>

namespace machined {

namespace {

// Library-facing logging outlet: use the default logger (the machined main
// already wires up the file sink; the test face lands on console)
apollo::core::log::Logger& mlog() {
    return *apollo::core::log::global_log_manager().getDefaultLogger();
}

// Whitespace split (baseline contract: quote escaping not supported)
std::vector<std::string> split_args(const std::string& cmd) {
    std::vector<std::string> out;
    std::istringstream iss(cmd);
    std::string tok;
    while (iss >> tok) {
        out.push_back(tok);
    }
    return out;
}

// Trim both ends (shared by the roster pipe-delimited fields)
std::string trim_copy(const std::string& s) {
    const auto begin = s.find_first_not_of(" \t");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = s.find_last_not_of(" \t");
    return s.substr(begin, end - begin + 1);
}

// All-decimal-digit test (for identifying the zone column): non-empty and
// entirely decimal digits. The zone column may be omitted and the command
// itself may contain '|' (a shell pipe), so when the third field is not all
// digits it is treated as part of the command (compatibility with the legacy
// two-column format, see the roster contract note in supervisor.hpp).
bool is_all_digits(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

} // namespace

bool load_roster(const std::string& path, std::vector<RosterEntry>& out) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (f == nullptr) {
        return false;
    }
    char line[4096];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        std::string s(line);
        // Strip trailing newline
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
            s.pop_back();
        }
        const auto hash = s.find('#');
        if (hash != std::string::npos) {
            s = s.substr(0, hash);  // Truncate at inline comment marker
        }
        const auto bar = s.find('|');
        if (bar == std::string::npos) {
            continue;  // Skip lines without a name|command separator
        }
        RosterEntry e;
        e.name = trim_copy(s.substr(0, bar));
        if (e.name.empty()) {
            continue;  // Skip empty names
        }
        e.command = s.substr(bar + 1);
        // Optional second column: component_id (G-1 death-report identity;
        // missing/invalid = 0, not enrolled in a company)
        const auto cmd_bar = e.command.find('|');
        if (cmd_bar != std::string::npos) {
            const auto comp = trim_copy(e.command.substr(0, cmd_bar));
            e.command = e.command.substr(cmd_bar + 1);
            const unsigned long long parsed = std::strtoull(comp.c_str(), nullptr, 10);
            e.component_id = parsed;  // strtoull yields 0 for non-numeric strings = not enrolled

            // Optional third column: zone_id (§6 death-row window disposition
            // identity; all-digit test — not all digits = the command itself
            // starts here, keeping the legacy two-column format compatible)
            const auto zone_bar = e.command.find('|');
            if (zone_bar != std::string::npos) {
                const auto zone_field = trim_copy(e.command.substr(0, zone_bar));
                if (is_all_digits(zone_field)) {
                    e.zone_id =
                        static_cast<std::uint32_t>(std::strtoul(zone_field.c_str(), nullptr, 10));
                    e.command = e.command.substr(zone_bar + 1);
                }
            }
        }
        const auto cmd_begin = e.command.find_first_not_of(" \t");
        if (cmd_begin == std::string::npos) {
            continue;  // Skip empty commands
        }
        e.command = e.command.substr(cmd_begin);
        e.args = split_args(e.command);
        if (e.args.empty()) {
            continue;
        }
        out.push_back(std::move(e));
    }
    std::fclose(f);
    return true;
}

namespace {

// Persist `.run/<name>.pid` (read by the dashboard company block; missing
// dir = create; write failure = log a warning, do not block spawn — the file
// face is best-effort observability, not a correctness dependency).
void write_pid_file(const std::string& run_dir, const std::string& name, pid_t pid) {
    if (run_dir.empty()) {
        return;
    }
    const std::string dir = run_dir + "/.run";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        mlog().warning("cannot create run dir " + dir + ": " + ec.message());
        return;
    }
    std::ofstream out(dir + "/" + name + ".pid", std::ios::trunc);
    if (!out) {
        mlog().warning("cannot write pid file " + dir + "/" + name + ".pid");
        return;
    }
    out << pid << '\n';
}

void remove_pid_file(const std::string& run_dir, const std::string& name) {
    if (run_dir.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(run_dir + "/.run/" + name + ".pid", ec);
}

}  // namespace

Supervisor::Supervisor(const std::vector<RosterEntry>& roster, int restart_limit,
                       std::uint32_t backoff_base_ms, std::string run_dir)
    : restart_limit_(restart_limit)
    , backoff_base_ms_(backoff_base_ms)
    , run_dir_(std::move(run_dir)) {
    children_.reserve(roster.size());
    for (const auto& e : roster) {
        Child c;
        c.entry = e;
        children_.push_back(std::move(c));
    }
}

void Supervisor::spawn_one(Child& c, std::uint64_t now_ms,
                           std::vector<SupervisorEvent>& out) {
    const pid_t pid = fork();
    if (pid < 0) {
        mlog().error(std::string("fork failed for ") + c.entry.name + ": "
                     + std::strerror(errno));
        // Spawn failures do not enter the event stream; retry after one
        // backoff unit (alive stays false and respawn_at has passed — the
        // poll respawn path picks it up as a backstop)
        if (c.respawn_at_ms == 0) {
            c.respawn_at_ms = now_ms + backoff_base_ms_;
        }
        return;
    }
    if (pid == 0) {
        // Child process: on execvp failure the only option is to exit
        // (127 convention); the supervisor treats it as a death
        std::vector<char*> argv;
        argv.reserve(c.entry.args.size() + 1);
        for (auto& a : c.entry.args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        // Post-fork pre-exec path keeps writing directly to stderr — the
        // logger face carries locks, and the fork snapshot may land in a
        // window where another thread holds one; touching it deadlocks the
        // child instantly
        std::cerr << "[machined-child] exec failed: " << c.entry.command
                  << ": " << std::strerror(errno) << std::endl;
        std::_Exit(127);
    }
    c.alive = true;
    c.pid = pid;
    write_pid_file(run_dir_, c.entry.name, pid);
    SupervisorEvent e;
    e.kind = SupervisorEvent::Kind::Born;
    e.name = c.entry.name;
    e.component_id = c.entry.component_id;
    e.zone_id = c.entry.zone_id;
    out.push_back(std::move(e));
}

void Supervisor::spawn_all(std::uint64_t now_ms,
                           std::vector<SupervisorEvent>& out) {
    for (auto& c : children_) {
        if (!c.alive) {
            spawn_one(c, now_ms, out);
        }
    }
}

void Supervisor::poll(std::uint64_t now_ms, std::vector<SupervisorEvent>& out) {
    // Reap: non-blocking poll over any child process
    for (;;) {
        int status = 0;
        const pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid <= 0) {
            break;  // No deaths (0) or interrupted by a signal (-1, EINTR — retry next round)
        }
        auto it = std::find_if(children_.begin(), children_.end(),
                               [pid](const Child& c) { return c.pid == pid; });
        if (it == children_.end()) {
            continue;  // Not a roster child (theoretically unreachable) — reaped is enough
        }
        it->alive = false;
        it->pid = -1;
        remove_pid_file(run_dir_, it->entry.name);
        SupervisorEvent e;
        e.kind = SupervisorEvent::Kind::Died;
        e.name = it->entry.name;
        e.component_id = it->entry.component_id;
        e.zone_id = it->entry.zone_id;
        // Exit code: normal exit takes WEXITSTATUS; termination by signal
        // takes 128+signo (shell convention — the death-report wire face is
        // uint32, negative values have no outlet)
        e.exit_code = WIFEXITED(status) ? WEXITSTATUS(status)
                                        : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1);
        out.push_back(e);

        // Restart ruling: under the limit → linear backoff then respawn
        // when due; over the limit → give up
        if (it->restart_count < restart_limit_) {
            ++it->restart_count;
            it->respawn_at_ms =
                now_ms + static_cast<std::uint64_t>(it->restart_count) * backoff_base_ms_;
        } else {
            SupervisorEvent g;
            g.kind = SupervisorEvent::Kind::GivenUp;
            g.name = it->entry.name;
            g.component_id = it->entry.component_id;
            g.zone_id = it->entry.zone_id;
            g.restart_count = it->restart_count;
            out.push_back(std::move(g));
        }
    }

    // Respawn when the backoff expires (rc>0 = the death-restart path,
    // emits a Restarted event; rc=0 = the fork-failure retry path, only
    // spawn_one's Born event)
    for (auto& c : children_) {
        if (!c.alive && c.respawn_at_ms != 0 && now_ms >= c.respawn_at_ms) {
            c.respawn_at_ms = 0;
            const int rc = c.restart_count;
            spawn_one(c, now_ms, out);
            if (rc > 0) {
                SupervisorEvent r;
                r.kind = SupervisorEvent::Kind::Restarted;
                r.name = c.entry.name;
                r.component_id = c.entry.component_id;
                r.zone_id = c.entry.zone_id;
                r.restart_count = rc;
                out.push_back(std::move(r));
            }
        }
    }
}

void Supervisor::terminate_all() noexcept {
    for (auto& c : children_) {
        if (c.alive && c.pid > 0) {
            kill(c.pid, SIGTERM);
        }
    }
}

std::size_t Supervisor::alive_count() const noexcept {
    std::size_t n = 0;
    for (const auto& c : children_) {
        if (c.alive) {
            ++n;
        }
    }
    return n;
}

} // namespace machined

#else // _WIN32

namespace machined {

bool load_roster(const std::string& path, std::vector<RosterEntry>& out) {
    (void)path;
    (void)out;
    apollo::core::log::global_log_manager()
        .getDefaultLogger()
        ->error("supervisor not supported on this platform; roster ignored");
    return true;  // Empty-roster semantics: the discovery face proceeds as usual
}

Supervisor::Supervisor(const std::vector<RosterEntry>&, int, std::uint32_t,
                       std::string) {}
void Supervisor::spawn_all(std::uint64_t, std::vector<SupervisorEvent>&) {}
void Supervisor::poll(std::uint64_t, std::vector<SupervisorEvent>&) {}
void Supervisor::terminate_all() noexcept {}
std::size_t Supervisor::alive_count() const noexcept { return 0; }

} // namespace machined

#endif
