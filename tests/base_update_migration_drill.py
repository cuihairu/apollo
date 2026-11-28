"""D22 Base update drill (single zone server, one player across two Bases): real
processes + real migration orchestration.

Decision contract (docs/review/2026-10-30-decisions.md D22 immediate execution
action): run an update drill with one player over two Bases, injecting a stale
Base late save and a restart; verify stale-write rejection and that reward
todos are not lost.

Full chain (no stubs):
  1. Two databases + two base processes, independent; login hosts the directory
     + M1 admission (player1 lands on base A, 915 stamps the owning endpoint).
  2. fleetctl migrate (942 -> 933 freeze -> 935/936 snapshot pull -> 937 handoff
     -> directory re-point + owning endpoint refresh) — real orchestration, real
     dialing.
  3. Assertion faces:
     - Route refresh: resolve (918) replies carrying the new owner base=<B>;
     - Stale rejection works: the frozen source rejects 958 business writes, the
       wire rejects a late DB archive write (old state must not be written back),
       and after restart the old Base rejects all anchor-less writes (no revival);
     - Reward todos not lost: settlements held during the freeze are redriven onto
       the new Base (exp lands in the profile); a settlement accepted before the
       migration replays across migration as duplicate (the dedup ring rides the
       snapshot, no double recording);
     - No second profile writer: the source DB profile stays frozen at the freeze
       instant (neither the late save nor the restart touches it), with the
       authoritative state in the new Base DB;
     - Update-phase boundaries (D25): unreachable source (caller-timeout shape +
       directory untouched), interrupted handoff (commit unknown: freeze already
       in effect, directory not re-pointed, source frozen), retry close-out after
       the target revives (freeze re-accepted idempotently -> handoff straight
       through -> re-point);
     - Replacement-end return to service (D26 C++ role-process replacement reuse
       face): the reverse migration hands the player back to the restarted old
       Base (snapshot pulled from the authoritative DB, directory re-pointed,
       replay deduped).
"""
import json
import pathlib
import re
import selectors
import socket
import subprocess
import sys
import tempfile
import time
import os

base_binary, database_binary, login_binary, fleetctl_binary, probe_binary, routes = map(str, sys.argv[1:])
children = []

PLAYER = 1001
SEED = 1000
SETTLE_1 = 0x6D220001  # Accepted before migration (crosses with the snapshot)
SETTLE_2 = 0x6D220002  # Held during the freeze (todo, redriven onto the new Base)


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def start(binary, args, cwd, markers, port_marker=None, timeout=15):
    process = subprocess.Popen([binary, *args], cwd=cwd, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    children.append(process)
    selector = selectors.DefaultSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    deadline = time.monotonic() + timeout
    output = []
    try:
        while time.monotonic() < deadline:
            if selector.select(0.1):
                chunk = os.read(process.stdout.fileno(), 65536).decode(errors="replace")
                output.append(chunk)
                text = ''.join(output)
                if all(marker in text for marker in markers):
                    port = 0
                    if port_marker is not None:
                        rest = text.split(port_marker, 1)[1]
                        match = re.search(r"\s+\S+:(\d+)", rest)
                        if match:
                            port = int(match.group(1))
                        else:
                            port = int(rest.strip().split("=", 1)[-1].split()[0])
                    return process, text, port
                if not chunk and process.poll() is not None:
                    break
        raise AssertionError(f"{binary} not ready: {''.join(output)[-2000:]}")
    finally:
        selector.close()


def stop(process, name="process"):
    process.terminate()
    try:
        process.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate(timeout=5)
    assert process.returncode == 0, f"{name} exit status {process.returncode}"


def run(args, timeout=30):
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout)


def probe(args):
    result = run([probe_binary, *args])
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    assert lines, f"probe silent: rc={result.returncode} {result.stderr}"
    return result.returncode, lines[-1]


def fleetctl(args):
    result = run([fleetctl_binary, *args])
    return result.returncode, result.stdout.strip()


def load_json(path):
    with open(path, encoding="utf-8") as file:
        return json.load(file)


try:
    with tempfile.TemporaryDirectory(prefix="apollo_base_update_drill_") as directory:
        root = pathlib.Path(directory)
        dirs = {name: root / name for name in
                ("db_a", "db_b", "base_a", "base_b", "login")}
        for path in dirs.values():
            path.mkdir()

        # ---- 1. Two database independent processes + profile seeding (source DB) ----
        def database_args(db_dir):
            return ["--port", "0", "--route-json", routes,
                    "--data-dir", str(db_dir / "players"),
                    "--journal", str(db_dir / "journal.log")]

        db_a, _, db_a_port = start(database_binary, database_args(dirs["db_a"]),
                                   dirs["db_a"], ["database ready port="],
                                   port_marker="database ready port=")
        db_b, _, db_b_port = start(database_binary, database_args(dirs["db_b"]),
                                   dirs["db_b"], ["database ready port="],
                                   port_marker="database ready port=")
        probe(["--probe-seed", str(db_a_port), str(PLAYER), str(SEED)])

        # ---- 2. Two base independent processes (each attached to its own database) ----
        def base_args(db_port):
            return ["--port", "0", "--database-port", str(db_port),
                    "--route-json", routes]

        base_a, _, base_a_port = start(base_binary, base_args(db_a_port),
                                       dirs["base_a"], ["base ready port="],
                                       port_marker="base ready port=")
        base_b, _, base_b_port = start(base_binary, base_args(db_b_port),
                                       dirs["base_b"], ["base ready port="],
                                       port_marker="base ready port=")

        # ---- 3. login hosts the directory + M1 admission (worldStore dials base A) ----
        admission_port = free_port()
        login, _, directory_port = start(
            login_binary,
            ["--host", "127.0.0.1", "--port", "0",
             "--directory-port", "0",
             "--directory-epochs", str(dirs["login"] / "epochs.json"),
             "--m1-port", str(admission_port),
             "--world-store-m1-port", str(base_a_port),
             "--gateway", "tcp://127.0.0.1:9999",
             "--enable-test-users"],
            dirs["login"],
            ["M1 admission listening on", "M1 control face listening on"],
            port_marker="M1 control face listening on")

        # ---- 4. player1 login -> activation on base A + directory placement; 915 stamps ownership as A ----
        rc, line = probe(["--probe-login", str(admission_port),
                          "player1", "pass1"])
        assert rc == 0 and f"ok=1 player={PLAYER}" in line, f"login: {line}"
        rc, out = fleetctl(["assign", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER), "--base-host", "127.0.0.1",
                            "--base-port", str(base_a_port)])
        assert rc == 0 and f"ASSIGN_OK player={PLAYER}" in out, f"assign: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_a_port}" in out, f"resolve pre: rc={rc} {out}"

        # ---- 5. Settlement 1 accepted before migration (lands in the source DB on the
        #         stop-write flush at freeze; crosses with the snapshot) ----
        rc, line = probe(["--probe-base", str(base_a_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "11"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"credit 1: {line}"

        # ---- 6a. Unreachable source (timeout shape): even a loopback refusal runs the
        #         full dial window (StoreDial waitUp 3s >= fleetctl RPC window 3s) —
        #         the caller sees MIGRATE_UNREACHABLE (the real boundary shape where the
        #         caller loses patience first); the post-hoc reconciliation = directory
        #         untouched, source anchors still accepted (freeze not in effect). ----
        dead_port = free_port()
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER),
                            "--source-port", str(dead_port),
                            "--target-port", str(base_b_port),
                            "--target-zone", "5"])
        assert rc != 0 and "MIGRATE" in out, f"unreachable source: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_a_port}" in out, \
            f"failed resolve disturbed projection: rc={rc} {out}"
        rc, line = probe(["--probe-base", str(base_a_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "18"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, \
            f"failed migrate disturbed source anchor: {line}"

        # ---- 6b. Interrupted handoff (commit unknown / irreversible transition): freeze
        #         already in effect with the target unreachable = the freeze lands first
        #         (source stops writing) and the handoff dial fails — the reply face, like
        #         6a, is the caller-timeout shape (the orchestration fails truthfully in
        #         the background); post-hoc reconciliation = directory not re-pointed +
        #         source anchors frozen (business writes rejected) — the irreversible face
        #         after step 3. ----
        stop(base_b, "base b before handoff")
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER),
                            "--source-port", str(base_a_port),
                            "--target-port", str(base_b_port),
                            "--target-zone", "5"])
        assert rc != 0 and "MIGRATE" in out, f"unreachable target: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_a_port}" in out, \
            f"partial migrate re-pointed projection: rc={rc} {out}"
        rc, line = probe(["--probe-base", str(base_a_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "19"])
        assert rc != 0 and "accepted=0" in line, \
            f"source not frozen after partial migrate: {line}"

        # ---- 6c. Rollback boundary (retry close-out): rerun the orchestration for the
        #         same player after the target revives = finish the handoff (freeze
        #         re-accepted idempotently, handoff straight through, re-point onto the
        #         new endpoint) ----
        base_b, _, base_b_port = start(base_binary, base_args(db_b_port),
                                       dirs["base_b"], ["base ready port="],
                                       port_marker="base ready port=")
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER),
                            "--source-port", str(base_a_port),
                            "--target-port", str(base_b_port),
                            "--target-zone", "5"])
        assert rc == 0 and f"MIGRATE_OK player={PLAYER} zone=5" in out, \
            f"retry migrate: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_b_port}" in out, \
            f"resolve not re-pointed after retry: rc={rc} {out}"

        # ---- 7. Route refresh: 918 replies carrying the new owning endpoint (D22 line 3:
        #         refresh the Base route) ----
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_b_port}" in out, \
            f"resolve post-migrate not re-pointed (A={base_a_port} " \
            f"B={base_b_port}): rc={rc} {out}"

        # ---- 8. Stale rejection (frozen source): 958 business writes rejected, and the
        #         pre-migration settlement replay is rejected too ----
        rc, line = probe(["--probe-base", str(base_a_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "12"])
        assert rc != 0 and "accepted=0" in line, f"frozen source credit: {line}"

        # ---- 9. Cross-migration replay dedup: the same settlement ID on the new Base =
        #         duplicate (no double recording) ----
        rc, line = probe(["--probe-base", str(base_b_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "13"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, \
            f"cross-migration replay: {line}"

        # ---- 10. Reward todos not lost: held during the freeze (old source rejects) ->
        #          redriven onto the new Base ----
        rc, line = probe(["--probe-base", str(base_a_port), "credit", str(PLAYER),
                          str(SETTLE_2), "50", "14"])
        assert rc != 0 and "accepted=0" in line, f"held pending on frozen: {line}"
        rc, line = probe(["--probe-base", str(base_b_port), "credit", str(PLAYER),
                          str(SETTLE_2), "50", "15"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"redrive: {line}"

        # ---- 11. Late-save injection: the old Base holds old state and dials the DB
        #          archive wire directly = rejected ----
        rc, line = probe(["--probe-base", str(base_a_port), "save", str(PLAYER),
                          str(SEED), "16"])
        assert rc != 0 and "saved=0" in line, f"late save accepted: {line}"

        # ---- 12. Old-Base restart injection: in-memory anchors cleared, all writes
        #          rejected, no revival ----
        stop(base_a, "base a")
        base_a2, _, base_a2_port = start(base_binary, base_args(db_a_port),
                                         dirs["base_a"], ["base ready port="],
                                         port_marker="base ready port=")
        rc, line = probe(["--probe-base", str(base_a2_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "17"])
        assert rc != 0 and "accepted=0" in line, f"revived base credit: {line}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_b_port}" in out, \
            f"resolve after restart regressed: rc={rc} {out}"

        # ---- 13. Replacement end first stopped -> verify the source DB's frozen state
        #          (zero writes after restart) ----
        stop(base_a2, "base a restarted")
        rc, line = probe(["--probe-load", str(db_a_port), str(PLAYER)])
        assert f"exp={SEED + 120} settled=1" in line, f"frozen profile: {line}"

        # ---- 14. Replacement end returns to service (reverse migration): the restarted
        #          old Base takes the player back — the anchor is on the current source
        #          (B holds it); snapshot pulled from the authoritative DB, handoff,
        #          directory re-pointed at the replacement end ----
        base_a3, _, base_a3_port = start(base_binary, base_args(db_a_port),
                                         dirs["base_a"], ["base ready port="],
                                         port_marker="base ready port=")
        rc, out = fleetctl(["migrate", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER),
                            "--source-port", str(base_b_port),
                            "--target-port", str(base_a3_port),
                            "--target-zone", "2"])
        assert rc == 0 and f"MIGRATE_OK player={PLAYER} zone=2" in out, \
            f"reverse migrate: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", str(PLAYER)])
        assert rc == 0 and f"base=127.0.0.1:{base_a3_port}" in out, \
            f"resolve not re-pointed to replacement: rc={rc} {out}"
        rc, line = probe(["--probe-base", str(base_a3_port), "credit", str(PLAYER),
                          str(SETTLE_1), "120", "20"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, \
            f"replay on replacement: {line}"

        # ---- 15. Final state of both DBs (replacement end authoritative, original end frozen
        #          at the reverse-freeze instant) ----
        stop(base_a3, "base a replacement")
        stop(base_b, "base b reverse source")
        rc, line = probe(["--probe-load", str(db_a_port), str(PLAYER)])
        assert f"exp={SEED + 120 + 50} settled=2" in line, \
            f"replacement authoritative profile: {line}"
        rc, line = probe(["--probe-load", str(db_b_port), str(PLAYER)])
        assert f"exp={SEED + 120 + 50} settled=2" in line, \
            f"reverse frozen profile: {line}"

        stop(login, "login")
        stop(db_a, "database a")
        stop(db_b, "database b")
        children.clear()

        # ---- 16. Profile on-disk assertion: the final state rode the reverse migration back
        #          to the replacement DB, and both DBs agree ----
        for db_dir in (dirs["db_a"], dirs["db_b"]):
            profile = load_json(db_dir / "players" / f"player_{PLAYER}.json")
            assert profile["exp"] == SEED + 120 + 50, (db_dir, profile)
            assert SETTLE_1 in profile.get("settledIds", []), (db_dir, profile)
            assert SETTLE_2 in profile.get("settledIds", []), (db_dir, profile)
            assert profile["username"] == f"drill-{PLAYER}", (db_dir, profile)

        print("Base update migration drill passed")
finally:
    for process in children:
        if process.poll() is None:
            process.kill()
            try:
                process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                pass
