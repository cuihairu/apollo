"""L132 multi-Base real-process fleet drill: real processes + real M1 lines + real
on-disk persistence.

Full chain (no stubs):
  1. Two databases + two base processes with independent working directories;
     login hosts the directory (915/918 carrier faces) + the M1 admission face
     (LOGIN_REQUEST full chain: authentication -> base activation binding ->
     directory binding + placement stamped with the owning Base endpoint).
  2. fleetctl assign re-pointing (915 --base-host/--base-port) -> fleetctl resolve
     (918 replying with base=<host>:<port>), asserted per player.
  3. 958 credit per Base (stable settlement IDs): each Base accepts its own;
     replaying the same ID = accepted + duplicate (the dedup ring never double
     records); an anchor-less player or the wrong Base = rejected.
  4. Graceful shutdown flush -> on-disk profile assertions: per-Base exp and
     settledIds, zero cross-talk (player1 never lands on db_b; player2 on db_a has
     no score and no settlement ring).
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

SETTLE_A = 0x5A5A0001  # player1 settlement ID (non-zero)
SETTLE_B = 0x5A5A0002  # player2 settlement ID (non-zero)
SEED_A, SEED_B = 1000, 2000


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
                        # Two marker shapes: host:port (M1 face listening on) and
                        # ready port=N (database/base stdout markers)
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


def run(args, timeout=20):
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
    with tempfile.TemporaryDirectory(prefix="apollo_multi_base_drill_") as directory:
        root = pathlib.Path(directory)
        dirs = {name: root / name for name in
                ("db_a", "db_b", "base_a", "base_b", "login")}
        for path in dirs.values():
            path.mkdir()

        # ---- 1. Two database independent processes + login profile seeding ----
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
        probe(["--probe-seed", str(db_a_port), "1001", str(SEED_A)])
        probe(["--probe-seed", str(db_a_port), "1002", str(SEED_B)])
        probe(["--probe-seed", str(db_b_port), "1002", str(SEED_B)])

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

        # ---- 4. LOGIN_REQUEST full chain: player1 -> base A activation binding + directory placement ----
        rc, line = probe(["--probe-login", str(admission_port), "player1", "pass1"])
        assert rc == 0 and "ok=1 player=1001" in line, f"player1 login: {line}"
        rc, line = probe(["--probe-login", str(admission_port), "player2", "pass2"])
        assert rc == 0 and "ok=1 player=1002" in line, f"player2 login: {line}"

        # ---- 5. fleetctl assign re-pointing (915 stamps the owning Base endpoint) ----
        rc, out = fleetctl(["assign", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", "1001", "--base-host", "127.0.0.1",
                            "--base-port", str(base_a_port)])
        assert rc == 0 and "ASSIGN_OK player=1001" in out, f"assign 1001: rc={rc} {out}"
        rc, out = fleetctl(["assign", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", "1002", "--base-host", "127.0.0.1",
                            "--base-port", str(base_b_port)])
        assert rc == 0 and "ASSIGN_OK player=1002" in out, f"assign 1002: rc={rc} {out}"

        # ---- 6. fleetctl resolve (918 replying with base=<host>:<port>) ----
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", "1001"])
        assert rc == 0 and f"base=127.0.0.1:{base_a_port}" in out, f"resolve 1001: rc={rc} {out}"
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", "1002"])
        assert rc == 0 and f"base=127.0.0.1:{base_b_port}" in out, f"resolve 1002: rc={rc} {out}"

        # ---- 7. The directory's reply matches the real listening port (drill assertion:
        #         the endpoint is not an illusory value) ----
        assert base_a_port > 0 and base_b_port > 0 and base_a_port != base_b_port

        # ---- 8. player2's anchor lands on base B (activate loads the db_b profile) ----
        rc, line = probe(["--probe-base", str(base_b_port), "activate", "1002",
                          "0", "0", "1"])
        assert rc == 0 and "ok=1" in line, f"activate 1002 on B: {line}"

        # ---- 9. 958 credit per Base + stable settlement-ID replay dedup ----
        rc, line = probe(["--probe-base", str(base_a_port), "credit", "1001",
                          str(SETTLE_A), "120", "11"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"credit 1001: {line}"
        rc, line = probe(["--probe-base", str(base_a_port), "credit", "1001",
                          str(SETTLE_A), "120", "12"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, f"replay 1001: {line}"

        rc, line = probe(["--probe-base", str(base_b_port), "credit", "1002",
                          str(SETTLE_B), "90", "21"])
        assert rc == 0 and "accepted=1 duplicate=0" in line, f"credit 1002: {line}"
        rc, line = probe(["--probe-base", str(base_b_port), "credit", "1002",
                          str(SETTLE_B), "90", "22"])
        assert rc == 0 and "accepted=1 duplicate=1" in line, f"replay 1002: {line}"

        # ---- 10. Rejection faces: wrong Base (player1 has no anchor on B) + anchor-less player ----
        rc, line = probe(["--probe-base", str(base_b_port), "credit", "1001",
                          str(SETTLE_A), "120", "13"])
        assert rc != 0 and "accepted=0" in line, f"wrong-base credit: {line}"
        rc, line = probe(["--probe-base", str(base_a_port), "credit", "9999",
                          "0", "10", "14"])
        assert rc != 0 and "accepted=0" in line, f"unknown player credit: {line}"

        # ---- 11. resolve for an unbound player -> RESOLVE_FAILED ----
        rc, out = fleetctl(["resolve", "--host", "127.0.0.1", "--port", str(directory_port),
                            "--player", "9999"])
        assert rc == 2 and "RESOLVE_FAILED player=9999" in out, f"resolve 9999: rc={rc} {out}"

        # ---- 12. Graceful shutdown: the bases drop off first (flushing profiles while
        #          the databases are still up) ----
        stop(base_a, "base a")
        stop(base_b, "base b")

        # ---- 13. Load-face verification (probe reads back over the real database chain,
        #          after the shutdown flush) ----
        rc, line = probe(["--probe-load", str(db_a_port), "1001"])
        assert f"exp={SEED_A + 120} settled=1" in line, f"load 1001: {line}"
        rc, line = probe(["--probe-load", str(db_b_port), "1002"])
        assert f"exp={SEED_B + 90} settled=1" in line, f"load 1002: {line}"

        stop(login, "login")
        stop(db_a, "database a")
        stop(db_b, "database b")
        children.clear()

        # ---- 14. On-disk profile assertions: per-Base exp + settledIds, zero cross-talk ----
        profile_a1 = load_json(dirs["db_a"] / "players" / "player_1001.json")
        assert profile_a1["exp"] == SEED_A + 120, profile_a1
        assert SETTLE_A in profile_a1.get("settledIds", []), profile_a1

        profile_a2 = load_json(dirs["db_a"] / "players" / "player_1002.json")
        assert profile_a2["exp"] == SEED_B, profile_a2  # no score landed on A
        assert SETTLE_B not in profile_a2.get("settledIds", []), profile_a2

        profile_b2 = load_json(dirs["db_b"] / "players" / "player_1002.json")
        assert profile_b2["exp"] == SEED_B + 90, profile_b2
        assert SETTLE_B in profile_b2.get("settledIds", []), profile_b2

        assert not (dirs["db_b"] / "players" / "player_1001.json").exists(), \
            "player1 profile leaked onto database B"

        print("Multi-Base real-process settlement drill passed")
finally:
    for process in children:
        if process.poll() is None:
            process.kill()
            try:
                process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                pass
