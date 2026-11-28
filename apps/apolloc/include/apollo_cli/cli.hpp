#pragma once

// apolloc — the sole entry of the project-initialization CLI (P0.2 L36
// entry, L37 templates). The init subcommand generates a minimal project
// template in the target directory: configs, Lua entry, contract entry,
// directory guide, ignore rules and start/stop scripts. Template content is
// centralized in templates.hpp; this layer only validates, writes and
// dispatches. No per-service initializer copies: the whole repo has this one
// init implementation, and service binaries only manage their own runtime
// parameters.
//
// Exit codes follow fleetctl's three-state contract:
//   0 = success/help; 1 = usage error (no args / unknown subcommand / init
//   missing or extra arguments);
//   2 = target rejected (non-empty directory / existing file / empty path /
//   path traversal / unsafe project name / filesystem failure).
// A target that already exists non-empty is refused — never overwrite
// existing content; traversal paths (with .. components) are rejected
// before any write. Files are always binary + LF (no CRLF translation on
// Windows, so generated artifacts are byte-identical cross-platform).

#include "apollo_cli/templates.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace apollo_cli {

inline void print_usage(std::ostream& out) {
    out << "apolloc - project scaffold CLI\n"
        << "\n"
        << "Usage:\n"
        << "  apolloc init <path>   create a minimal project skeleton at <path>\n"
        << "  apolloc help          show this help\n"
        << "\n"
        << "init creates the minimal project template: configs, Lua entry,\n"
        << "contract entry, directory guide, ignore rules and start/stop\n"
        << "scripts. Pending pieces stay marked in the generated README.\n"
        << "CI belongs to the repository workflow, not to this tool.\n";
}

// Generate the template: five directory placeholders (run/ is the per-role
// run root, L38) plus every file in the templates.hpp manifest. True on
// success; false with err filled in on failure. The caller guarantees target
// already passed validation.
inline bool scaffold_project(const std::filesystem::path& target,
                             const std::string& project_name,
                             std::string& err) {
    std::error_code ec;
    for (const char* dir : {"config", "scripts", "lua", "contract", "run"}) {
        std::filesystem::create_directories(target / dir, ec);
        if (ec) {
            err = "cannot create directory '" + (target / dir).string() +
                  "': " + ec.message();
            return false;
        }
    }

    // Manifest-driven writes: template content and path mapping are
    // centralized in templates.hpp; this layer only does file IO.
    for (const auto& file : scaffold_files(project_name)) {
        const std::filesystem::path path = target / file.first;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            err = "cannot create directory '" + path.parent_path().string() +
                  "': " + ec.message();
            return false;
        }
        std::ofstream out(path, std::ios::binary);
        out << file.second;
        if (!out) {
            err = "cannot write '" + file.first + "' under '" + target.string() +
                  "'";
            return false;
        }
    }
    return true;
}

// The project name lands in the generated CMake project() and the doc's
// first line, so it must be a safe identifier: starts with a letter or
// underscore; digits, underscores, hyphens and dots afterwards. Spaces break
// CMake configure; semicolons/quotes could inject commands or strings;
// starting with a digit/dot is not a legal identifier. Unsafe = refused
// (exit 2) — never generate broken files.
inline bool is_safe_project_name(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    const auto head_ok = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    };
    const auto body_ok = [&head_ok](char c) {
        return head_ok(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
    };
    if (!head_ok(name.front())) {
        return false;
    }
    for (const char c : name) {
        if (!body_ok(c)) {
            return false;
        }
    }
    return true;
}

// Validate and accept the init target; on success calls scaffold_project.
// False with err filled in on failure.
inline bool init_project(const std::string& raw_target,
                         std::ostream& out, std::string& err) {
    if (raw_target.empty()) {
        err = "init: <path> must not be empty";
        return false;
    }
    // Traversal check runs before normalization: lexically_normal folds
    // "a/../b" into "b", so only the raw components can catch the intent.
    for (const auto& part : std::filesystem::path(raw_target)) {
        if (part == "..") {
            err = "init: path must not contain '..' components: '" + raw_target + "'";
            return false;
        }
    }
    const std::filesystem::path target =
        std::filesystem::path(raw_target).lexically_normal();

    std::error_code ec;
    const bool exists = std::filesystem::exists(target, ec);
    if (ec) {
        err = "init: cannot inspect '" + target.string() + "': " + ec.message();
        return false;
    }
    if (exists) {
        if (!std::filesystem::is_directory(target)) {
            err = "init: '" + raw_target + "' exists and is not a directory";
            return false;
        }
        const bool empty = std::filesystem::is_empty(target, ec);
        if (ec) {
            err = "init: cannot inspect '" + target.string() + "': " + ec.message();
            return false;
        }
        if (!empty) {
            err = "init: '" + raw_target + "' is not empty; refusing to overwrite";
            return false;
        }
    }

    const std::string project_name = target.filename().string();
    if (!is_safe_project_name(project_name)) {
        err = "init: project name '" + project_name +
              "' is not safe (use letters/digits/'_'/'-'/'.' and start with a "
              "letter or '_')";
        return false;
    }
    if (!scaffold_project(target, project_name, err)) {
        return false;
    }
    out << "created project skeleton at " << target.string() << "\n";
    return true;
}

// Subcommand dispatch (pure-function directly-testable face; main is only a
// thin shell). Return value is the process exit code.
inline int run(int argc, char* argv[], std::ostream& out, std::ostream& err) {
    if (argc < 2) {
        print_usage(err);
        return 1;
    }
    const std::string command = argv[1];
    if (command == "help" || command == "--help" || command == "-h") {
        print_usage(out);
        return 0;
    }
    if (command == "init") {
        if (argc == 2 || argc > 3) {
            err << "init: expected exactly one <path> argument\n";
            print_usage(err);
            return 1;
        }
        std::string reason;
        if (!init_project(argv[2], out, reason)) {
            err << reason << "\n";
            return 2;
        }
        return 0;
    }
    err << "unknown command '" << command << "'\n";
    print_usage(err);
    return 1;
}

} // namespace apollo_cli
