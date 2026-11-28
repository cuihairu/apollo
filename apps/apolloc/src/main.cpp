// apolloc — project scaffolding CLI shell entry (P0.2 L36): the sole host of
// the init subcommand. Dispatch logic lives in apollo_cli/cli.hpp
// (header-only, tests compile the same source directly); this file is only a
// thin shell. No crash capture wiring: it is a one-shot on-disk tool (not a
// long-running process), the crash banner would pollute the stdout query face
// and drop crashdumps/ into the caller's cwd, and stderr + exit code already
// localize failures — same terms as admin's explicit console-appender off.

#include "apollo_cli/cli.hpp"

#include <iostream>

int main(int argc, char* argv[]) {
    return apollo_cli::run(argc, argv, std::cout, std::cerr);
}
