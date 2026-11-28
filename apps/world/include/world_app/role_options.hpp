#pragma once

// world management-side role (L104 close-out part one): manager is the only
// accepted role (default — with no argument or no role specified, the
// management side is used). The execution side is no longer delegated by this
// binary: `--role=cell` is handled by the separate cellServer entry, which is
// explicitly rejected here with a pointer to it (no dual-role compatibility
// branch remains). Parsing accepts only manager; unknown roles and missing
// values (`--role` with no argument or with an option-like next argument) are
// explicitly rejected — return false and fill err, and let the caller exit
// nonzero; never silently fall back.

#include <string>

namespace world_app {

// Pure parsing (directly testable): walk argv recognizing `--role <v>` and
// `--role=<v>`. manager is the only accepted value; cell and unknown values are
// rejected. Repeats do not stack — encountering cell returns failure; there is
// no "last one wins" semantics (cell has moved out of this entry, so any
// occurrence is an error).
inline bool parse_world_role(int argc, char* argv[], std::string& role,
                             std::string& err) {
    role = "manager";
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        std::string value;
        if (arg.rfind("--role=", 0) == 0) {
            value = arg.substr(7);
        } else if (arg == "--role") {
            if (i + 1 >= argc) {
                err = "--role requires a value (manager)";
                return false;
            }
            value = argv[++i];
        } else {
            continue;
        }
        if (value == "cell") {
            err = "role 'cell' moved to the cellServer entry";
            return false;
        }
        if (value != "manager") {
            err = "unknown role '" + value + "' (expected manager)";
            return false;
        }
        role = value;
    }
    return true;
}

} // namespace world_app
