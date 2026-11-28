"""D31 final topology same-volume reconnection drill (L177;
docs/review/2026-10-30-actions/06 §10).

All five elements on one volume: a single-zone machined formation (roster of
two database/base pairs + 1 World + 2 cellServers + a real gateway +
recoverable directory epochs + world journal) re-connects every delivered
capability surface — contract/real network (probe-login admission activation
via 9113 landing on base A → 958 settlement), persistence
(probe-seed/credit/load final state across both DBs), Base update drill
(fleetctl migrate real orchestration A→B + old-source rejection +
cross-migration dedup), gateway drain (954/955 ops control plane dialed for
real), simulation surface (963 real dial to retire cell-22 + cell-21 crash
and machined restart/re-registration), admin surface (world crash/restart
journal replay + cells resurrect and re-register), data surface (base-b
crash/restart with no-anchor rejection = no second writer), directory D05
surface (epochs watermark retained after fleet down/up, ownership projection
unregistered per in-memory semantics).

Difference from docs/06 §10's per-capability independent evidence: this
drill does not spawn processes itself; all surfaces occur on **one topology**
(crashes are genuinely restarted by machined with 1s backoff). Undecided /
unimplemented surfaces assert the status quo honestly (no pretending): the
ownership projection is not rebuilt on restart (resolve rc=2 = D05 in-memory
semantics; re-login activation re-stamping follows the D22 single-endpoint
ruling); activity-level migration / no TCP disconnect are not in this
volume.
"""
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time

dev_fleet_sh, probe_binary, ops_probe_binary, fleetctl_binary, build_dir = \
    map(str, sys.argv[1:])

PLAYER = 1001
SETTLE_1 = 0x6D310001
DIRECTORY_PORT = 9105
LOGIN_M1_PORT = 9113
BASE_A_PORT = 9201
BASE_B_PORT = 9203
DB_A_PORT = 9200
DB_B_PORT = 9202
WORLD_M1_PORT = 9101
GW_CONTROL_PORT = 9116


def run(args, timeout=30, env=None):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout,
                          env=env)


def probe_raw(args):
    result = run([probe_binary, *args])
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    return result.returncode, (lines[-1] if lines else ""), result.stderr


def probe(args):
    rc, line, err = probe_raw(args)
    assert line, f"probe silent: rc={rc} {err}"
    return rc, line


def ops_probe(args):
    result = run([ops_probe_binary, *args], timeout=20)
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    return result.returncode, (lines[-1] if lines else "")


def fleetctl(args):
    result = run([fleetctl_binary, *args])
    return result.returncode, (result.stdout + result.stderr).strip()


def fleet_env(fleet_dir):
    env = dict(os.environ)
    env["APOLLO_BUILD_DIR"] = build_dir
    env["APOLLO_FLEET_DIR"] = fleet_dir
    env["APOLLO_FLEET_INTERFACES"] = "0"
    env["APOLLO_FLEET_CELLS"] = "2"  # Five elements: 2 independent cellServers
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
        if rc in (0, 2):
            return
        time.sleep(0.5)
    raise AssertionError("login directory 9105 not ready")


def wait_base(port, timeout=30):
    # Same as dev_fleet_two_base_smoke: explicit credit rejection for an unknown player = base ready.
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rc, line, _ = probe_raw(["--probe-base", str(port), "credit",
                                 "9999", "0", "0", "0"])
        if "accepted=0" in line:
            return
        time.sleep(0.5)
    raise AssertionError(f"base {port} not ready")


def seed_player(db_port, player, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rc, line, _ = probe_raw(["--probe-seed", str(db_port), str(player), "0"])
        if rc == 0 and f"PLAYER_SEED player={player}" in line:
            return
        time.sleep(0.5)
    raise AssertionError(f"seed player {player} into database {db_port} failed")


def log_path(env):
    return pathlib.Path(env["APOLLO_FLEET_DIR"]) / "machined.log"


def log_size(env):
    path = log_path(env)
    return path.stat().st_size if path.exists() else 0


def wait_log(env, marker, from_pos, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if log_path(env).exists():
            with log_path(env).open("rb") as handle:
                handle.seek(from_pos)
                text = handle.read().decode("utf-8", "replace")
            if marker in text:
                return
        time.sleep(0.5)
    raise AssertionError(f"log marker not found after restart: {marker!r}")


def fleet_child_pid(env, pattern):
    """Find a member pid among machined children via a cmdline regex (live
    lookup after crash/restart)."""
    pidfile = pathlib.Path(env["APOLLO_FLEET_DIR"]) / "machined.pid"
    with pidfile.open() as handle:
        machined_pid = handle.read().strip()
    children = run(["pgrep", "-P", machined_pid]).stdout.split()
    for child in children:
        args = run(["ps", "-o", "args=", "-p", child]).stdout
        if pattern in args:
            return int(child)
    return None


def kill_member(env, pattern, timeout=20):
    """SIGKILL a member and confirm machined brings up a new process
    (D23/D22 crash-injection surface)."""
    old_pid = fleet_child_pid(env, pattern)
    assert old_pid, f"member not found for kill: {pattern}"
    deadline = time.monotonic() + timeout
    os.kill(old_pid, signal.SIGKILL)
    while time.monotonic() < deadline:
        new_pid = fleet_child_pid(env, pattern)
        if new_pid and new_pid != old_pid:
            return old_pid, new_pid
        time.sleep(0.5)
    raise AssertionError(f"machined did not restart member: {pattern}")


with tempfile.TemporaryDirectory(prefix="apollo_d31_final_topology_") as directory:
    env = fleet_env(str(pathlib.Path(directory) / "fleet"))

    # ---- 0. Five-element roster: two database/base pairs + world + 2 cell + gateway ----
    roster = fleet(["roster"], env)
    roster_names = {line.split("|")[0].strip()
                    for line in roster.splitlines() if "|" in line}
    for name in ("database", "database-b", "base", "base-b", "login",
                 "world", "gateway", "cell-21", "cell-22"):
        assert name in roster_names, f"roster missing {name!r}: {sorted(roster_names)}"

    # ---- 1. Formation up on the same volume (machined brings up all members per roster) ----
    fleet(["up"], env, timeout=30)
    try:
        wait_directory(env)
        wait_base(BASE_A_PORT)
        wait_base(BASE_B_PORT)
        seed_player(DB_A_PORT, PLAYER)

        # ---- 1b. Allocation-surface liveness: after pre-creating an empty
        # journal, a virgin load must not trigger "freeze the whole pool with
        # no tombstones" (a missing boot file = journalMissingAtBoot_
        # conservative placeholder, the first dial freezes all claims);
        # cell-21 claiming 501/502 and cell-22 claiming 503 must surface
        # (no claim markers = the allocation surface silently froze).
        whole_log = log_path(env).read_text(errors="replace")
        assert "missing journal evidence" not in whole_log, \
            "assignment freeze fired on virgin fleet"
        wait_log(env, "space assigned: space=501", 0)
        wait_log(env, "space assigned: space=503", 0)

        # ---- 2. Contract / real network / persistence: admission activation lands on A + 958 settlement ----
        rc, line = probe(["--probe-login", str(LOGIN_M1_PORT), "player1", "pass1"])
        assert rc == 0 and f"ok=1 player={PLAYER}" in line, f"login: {line}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{BASE_A_PORT}" in out, \
            f"resolve pre: rc={rc} {out}"
        rc, line = probe(["--probe-base", str(BASE_A_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "11"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"credit: {line}"

        # ---- 3. Base update drill (same volume): migrate real orchestration reassigns B + old-source rejection + dedup ----
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER),
                            "--source-port", str(BASE_A_PORT),
                            "--target-port", str(BASE_B_PORT),
                            "--target-zone", "5"])
        assert rc == 0 and f"MIGRATE_OK player={PLAYER} zone=5" in out, \
            f"migrate: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{BASE_B_PORT}" in out, \
            f"resolve post: rc={rc} {out}"
        rc, line = probe(["--probe-base", str(BASE_A_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "12"])
        assert rc != 0 and "accepted=0" in line, f"frozen source: {line}"
        rc, line = probe(["--probe-base", str(BASE_B_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "13"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, f"replay: {line}"
        rc, line = probe(["--probe-load", str(DB_A_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, f"frozen store: {line}"
        rc, line = probe(["--probe-load", str(DB_B_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, f"authoritative store: {line}"

        # ---- 4. Gateway drain (954/955 ops control plane dialed for real): begin + status ----
        rc, line = ops_probe(["--probe-gateway-drain", str(GW_CONTROL_PORT), "1", "0"])
        assert rc == 0 and "GW_DRAIN ok=1" in line \
            and ("state=1" in line or "state=2" in line), f"drain begin: {line}"
        rc, line = ops_probe(["--probe-gateway-drain", str(GW_CONTROL_PORT), "2", "0"])
        assert rc == 0 and "GW_DRAIN ok=1" in line \
            and ("state=1" in line or "state=2" in line), f"drain status: {line}"

        # ---- 5. Simulation surface: 963 real dial to retire cell-22 + cell-21 crash/restart/re-register ----
        rc, line = ops_probe(["--probe-cell-retire", str(WORLD_M1_PORT), "1", "22"])
        assert rc == 0 and "CELL_RETIRE accepted=1" in line, f"retire: {line}"
        pos = log_size(env)
        _, new_pid = kill_member(env, "cell-id 21")
        assert new_pid, "cell-21 not restarted"
        wait_log(env, "Cell registration: dialing 127.0.0.1:9101 as cell-21", pos)

        # ---- 6. Admin surface: world crash/restart journal replay + cell resurrection and re-registration ----
        pos = log_size(env)
        kill_member(env, "world --world-id 1")
        wait_log(env, "world journal loaded", pos)
        # The cell-side startup marker is emitted only on the first process
        # start; after a restart, re-dialing is surfaced by the world
        # accepting side (both "cell registered" and "cell re-registered"
        # carry "id=21 epoch=").
        wait_log(env, "id=21 epoch=", pos, timeout=30)
        # Admin-surface reply: a retire request for an unknown cell still
        # gets a 966 receipt (explicit rejection, not silence)
        rc, line = ops_probe(["--probe-cell-retire", str(WORLD_M1_PORT), "1", "9999"])
        assert line.startswith("CELL_RETIRE accepted=0"), f"world reply: {line!r}"

        # ---- 7. Data surface: base-b crash/restart rejects no-anchor players (no second writer resurrected) ----
        kill_member(env, "base --port 9203")
        wait_base(BASE_B_PORT, timeout=30)
        rc, line = probe(["--probe-base", str(BASE_B_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "14"])
        assert rc != 0 and "accepted=0" in line, f"no anchor after restart: {line}"
        rc, line = probe(["--probe-base", str(BASE_A_PORT), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "15"])
        assert rc != 0 and "accepted=0" in line, f"frozen A still rejects: {line}"
        rc, line = probe(["--probe-load", str(DB_B_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, \
            f"archive survives base restart: {line}"
    finally:
        fleet(["down"], env)

    # ---- 8. Directory D05 surface: epochs watermark retained after down/up, projection unregistered per in-memory semantics ----
    epochs = pathlib.Path(env["APOLLO_FLEET_DIR"]) / "data" / "login" / "epochs.json"
    assert epochs.exists(), f"epochs file missing: {epochs}"
    before = epochs.read_text().strip()

    fleet(["up"], env, timeout=30)
    try:
        wait_directory(env)
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port",
                            str(DIRECTORY_PORT), "--player", str(PLAYER)])
        # The ownership projection is in-memory (D05 semantics: epochs
        # restore only the generation watermark, not the projection) —
        # rc=2 = unregistered after restart is the status quo; re-stamping on
        # re-login activation follows the D22 single-endpoint ruling and is
        # outside this volume.
        assert rc == 2, f"projection must be in-memory after restart: rc={rc} {out}"
        assert epochs.read_text().strip() == before, "epoch watermark rewound"
        rc, line = probe(["--probe-load", str(DB_B_PORT), str(PLAYER)])
        assert rc == 0 and "exp=120 settled=1" in line, \
            f"authoritative archive survives fleet restart: {line}"
    finally:
        fleet(["down"], env)

    status = run([dev_fleet_sh, "status"], env=env)
    assert "未运行" in status.stdout, f"fleet status: {status.stdout}"

    print("D31_FINAL_TOPOLOGY_DRILL_OK")
