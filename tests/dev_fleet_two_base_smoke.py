"""D12 fleet batch: dev_fleet two-Base formation orchestration real-machine
verification.

Closing out L132's remaining item "dev_fleet two-Base formation
orchestration": on the resident dev formation (machined brings up database
9200 + database-b 9202, base 9201 + base-b 9203, and a login directory at
9105 with --enable-test-users) we run the D22-style real chain — probe-login
admission activation via 9113 lands on base A (login worldStore stamps a
single endpoint) → fleetctl resolve returns the owning endpoint →
fleetctl migrate genuinely re-orchestrates to base B (933 freeze →
935/936 snapshot → 937 handover → directory re-point) → old-source writes
rejected → cross-migration replay dedup (same settlement ID is a duplicate,
not double-counted) → both databases converge (authoritative DB =
database-b).

Difference from the D22 drill (base_update_migration_drill.py): this
verification does not spawn processes itself; it verifies the **formation
orchestration surface** — machined brings up two Bases per the roster (each
with its own database and data-dir), migration runs between formation
members; formation up/down (including basename-based orphan reaping) and
no residue after down are also acceptance assertions.
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import time

dev_fleet_sh, probe_binary, fleetctl_binary, build_dir = map(str, sys.argv[1:])

PLAYER = 1001
SETTLE_1 = 0x6D220010
DIRECTORY_PORT = 9105
LOGIN_M1_PORT = 9113  # The default 9103 is occupied by this host's resident Docker published port (see dev_fleet.sh header note)
BASE_A_PORT = 9201
BASE_B_PORT = 9203
DB_A_PORT = 9200
DB_B_PORT = 9202


def run(args, timeout=30, env=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout, env=env)


def probe_raw(args):
    result = run([probe_binary, *args])
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    return result.returncode, (lines[-1] if lines else ""), result.stderr


def probe(args):
    rc, line, err = probe_raw(args)
    assert line, f"probe silent: rc={rc} {err}"
    return rc, line


def fleetctl(args):
    result = run([fleetctl_binary, *args])
    return result.returncode, (result.stdout + result.stderr).strip()


def fleet_env(fleet_dir):
    env = dict(os.environ)
    env["APOLLO_BUILD_DIR"] = build_dir
    env["APOLLO_FLEET_DIR"] = fleet_dir
    env["APOLLO_FLEET_INTERFACES"] = "0"  # The two-Base orchestration surface does not need interfaces
    return env


def fleet(argv, env, timeout=60):
    result = run([dev_fleet_sh, *argv], timeout=timeout, env=env)
    assert result.returncode == 0, \
        f"fleet {argv[0]}: rc={result.returncode} {result.stdout} {result.stderr}"
    return result.stdout


def wait_directory(env, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rc, _ = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                          str(DIRECTORY_PORT), "--player", str(PLAYER)])
        if rc in (0, 2):  # 0 = registered / 2 = directory present, player not registered (both prove the directory surface is ready)
            return
        time.sleep(0.5)
    raise AssertionError("login directory 9105 not ready")


def wait_base(port, timeout=30):
    # Base readiness criterion: credit for a player with no anchor is
    # explicitly rejected (accepted=0) — a dial failure is an empty echo.
    # Rejecting an unknown player changes no state, so this probe is
    # side-effect free.
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rc, line, _ = probe_raw(["--probe-base", str(port), "credit",
                                 "9999", "0", "0", "0"])
        if "accepted=0" in line:
            return
        time.sleep(0.5)
    raise AssertionError(f"base {port} not ready")


def seed_player(db_port, player, timeout=30):
    # The formation database starts empty: activation (avatar landing)
    # requires the profile to exist in the authoritative DB — seed the player
    # profile via --probe-seed first (same order as the D22 drill, drill
    # §133).
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rc, line, _ = probe_raw(["--probe-seed", str(db_port), str(player), "0"])
        if rc == 0 and f"PLAYER_SEED player={player}" in line:
            return
        time.sleep(0.5)
    raise AssertionError(f"seed player {player} into database {db_port} failed")


with tempfile.TemporaryDirectory(prefix="apollo_dev_fleet_two_base_") as directory:
    env = fleet_env(str(pathlib.Path(directory) / "fleet"))

    # ---- 1. Roster surface: both database + both base entries are in the formation and executable ----
    roster = fleet(["roster"], env)
    roster_names = {line.split("|")[0].strip() for line in roster.splitlines() if "|" in line}
    for name in ("database", "database-b", "base", "base-b", "login", "world", "gateway"):
        assert name in roster_names, f"roster missing {name!r}: {sorted(roster_names)}"

    # ---- 2. Formation up: machined brings up all members per the roster ----
    fleet(["up"], env, timeout=30)
    try:
        wait_directory(env)
        wait_base(BASE_A_PORT)
        wait_base(BASE_B_PORT)
        seed_player(DB_A_PORT, PLAYER)

        # ---- 3. player1 admission activation via 9113 → lands on base A (worldStore stamp) ----
        rc, line = probe(["--probe-login", str(LOGIN_M1_PORT), "player1", "pass1"])
        assert rc == 0 and f"ok=1 player={PLAYER}" in line, f"login: {line}"

        # ---- 4. Directory ownership = base A (login dials the landed endpoint) ----
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{BASE_A_PORT}" in out, \
            f"resolve pre: rc={rc} {out}"

        # ---- 5. Pre-migration settlement accepted (flushed to source DB on freeze, carried over with the snapshot) ----
        rc, line = probe(["--probe-base", str(BASE_A_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "11"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"credit: {line}"

        # ---- 6. fleetctl migrate real orchestration: migrate between formation members, reassign to base B ----
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER),
                            "--source-port", str(BASE_A_PORT),
                            "--target-port", str(BASE_B_PORT),
                            "--target-zone", "5"])
        assert rc == 0 and f"MIGRATE_OK player={PLAYER} zone=5" in out, \
            f"migrate: rc={rc} {out}"

        # ---- 7. Directory re-pointed to base B ----
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{BASE_B_PORT}" in out, \
            f"resolve post: rc={rc} {out}"

        # ---- 8. Old source rejected: business writes to the frozen source are denied ----
        rc, line = probe(["--probe-base", str(BASE_A_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "12"])
        assert rc != 0 and "accepted=0" in line, f"frozen source: {line}"

        # ---- 9. Cross-migration replay dedup: same settlement ID on B = duplicate, not double-counted ----
        rc, line = probe(["--probe-base", str(BASE_B_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "13"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, f"replay: {line}"

        # ---- 10. Both DBs converge: frozen DB (A backend) matches authoritative DB (B backend) ----
        rc, line = probe(["--probe-load", str(DB_A_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, f"frozen store: {line}"
        rc, line = probe(["--probe-load", str(DB_B_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, f"authoritative store: {line}"
    finally:
        fleet(["down"], env)

    # ---- 11. Formation teardown: after down, machined is not running and no residue remains ----
    status = run([dev_fleet_sh, "status"], env=env)
    assert "未运行" in status.stdout, f"fleet status: {status.stdout}"
