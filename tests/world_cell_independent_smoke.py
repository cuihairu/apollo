"""L156 verification: World/cell register and run independently without a co-located machined.
Verification points:
1. login (--service-register-port face) + world (--m1-port + dialing login to register) + cellServer
   (--m1-port + dialing world to register) all start independently, not launched via machined.
2. world registers directly to login via 964/965 (machined not involved).
3. cellServer registers directly to world via 960/961 (machined not involved).
4. Production cellServer module rollout (952/953 forwarding chain): healthy promote and fault rollback
   drive the real cell_main.cpp end to end (not the tests/cell_host.hpp parallel implementation).
5. machined is not started and takes part in no business registration; machined knows nothing of asset locations / cross-server destinations.
"""
import pathlib
import os
import re
import selectors
import socket
import struct
import subprocess
import sys
import tempfile
import time
import json

login_binary, world_binary, cell_binary, routes, fleetctl_binary = map(str, sys.argv[1:])
children = []


def crc32c(data):
    poly = 0x82F63B78
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ poly if crc & 1 else crc >> 1
    return crc ^ 0xFFFFFFFF


def append_frame(payload, seq, flags):
    header = struct.pack("<HBBIIIH", 0x5041, 1, flags, seq, len(payload), 0, 0)
    header = header[:14] + struct.pack("<H", crc32c(header[:14]) & 0xFFFF)
    return header + payload + struct.pack("<I", crc32c(payload))


class RolloutM1Client:
    """Covers only the M1 handshake + 952/953 flat contract surface this smoke needs."""

    def __init__(self, host, port, self_name, route_json, timeout=5.0):
        with open(route_json, encoding="utf-8") as file:
            schema_hash = json.load(file)["schema_hash"]
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.route_version = int(schema_hash[:16], 16)
        self.self_name = self_name
        self.seq = 1
        self.buffer = b""

    def _send(self, payload, flags):
        self.sock.sendall(append_frame(payload, self.seq, flags))
        self.seq += 1

    def _read_more(self):
        chunk = self.sock.recv(65536)
        if not chunk:
            raise EOFError("M1 link closed")
        self.buffer += chunk

    def _frame(self):
        while len(self.buffer) < 16:
            self._read_more()
        magic, version, flags, seq, length, _, header_crc = struct.unpack(
            "<HBBIIHH", self.buffer[:16])
        if magic != 0x5041 or version != 1:
            raise AssertionError("bad M1 frame header")
        if crc32c(self.buffer[:14]) & 0xFFFF != header_crc:
            raise AssertionError("bad M1 frame header crc")
        total = 20 + length
        while len(self.buffer) < total:
            self._read_more()
        payload = self.buffer[16:16 + length]
        payload_crc = struct.unpack("<I", self.buffer[16 + length:total])[0]
        if crc32c(payload) != payload_crc:
            raise AssertionError("bad M1 frame payload crc")
        self.buffer = self.buffer[total:]
        return flags, seq, payload

    def handshake(self):
        hello = (struct.pack("<I", 0x4C494E4B) + struct.pack("<QQ", self.route_version, 0)
                 + struct.pack("<I", len(self.self_name))
                 + self.self_name.encode("utf-8"))
        self._send(bytes([0]) + hello, 0x01)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            flags, _, payload = self._frame()
            if flags & 0x01 and payload and payload[0] == 0:
                return
        raise AssertionError("M1 handshake timeout")

    def close(self):
        self.sock.close()

    @staticmethod
    def _text(value):
        encoded = value.encode("utf-8")
        return struct.pack("<I", len(encoded)) + encoded

    def request(self, request_id, op, name, version, source="", observe_ticks=0,
                fault_threshold=0):
        body = (struct.pack("<Qi", request_id, op) + self._text(name)
                + struct.pack("<Q", version) + self._text("")
                + self._text(source)
                + struct.pack("<QQ", observe_ticks, fault_threshold))
        self._send(struct.pack("<H", 952) + body, 0x02)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            flags, _, payload = self._frame()
            if flags & 0x01:
                continue
            msg_id = struct.unpack("<H", payload[:2])[0]
            if msg_id != 953:
                continue
            body = payload[2:]
            offset = 0
            request_id = struct.unpack("<Q", body[offset:offset + 8])[0]
            offset += 8
            op = struct.unpack("<i", body[offset:offset + 4])[0]
            offset += 4
            ok = body[offset] != 0
            offset += 1
            state = struct.unpack("<i", body[offset:offset + 4])[0]
            offset += 4
            faults = struct.unpack("<Q", body[offset:offset + 8])[0]
            offset += 8
            version = struct.unpack("<Q", body[offset:offset + 8])[0]
            offset += 8
            length = struct.unpack("<I", body[offset:offset + 4])[0]
            offset += 4
            detail = body[offset:offset + length].decode("utf-8", "replace")
            return {"request_id": request_id, "op": op, "ok": ok, "state": state,
                    "faults": faults, "version": version, "detail": detail}
        raise AssertionError("module rollout reply timeout")


def running_machined_pids():
    """Return the pid set of current machined processes. None means pgrep unavailable (skip process-level check)."""
    try:
        out = subprocess.run(["pgrep", "-x", "machined"], capture_output=True,
                             text=True, check=False)
        if out.returncode not in (0, 1):
            return None
        return set(out.stdout.split())
    except (FileNotFoundError, OSError):
        return None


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
                if all(m in text for m in markers):
                    port = 0
                    if port_marker is not None:
                        match = re.search(
                            re.escape(port_marker) + r"\s+\S+:(\d+)", text)
                        if not match:
                            raise AssertionError(
                                f"{binary} port marker {port_marker!r} not found: "
                                f"{text[-2000:]}")
                        port = int(match.group(1))
                    return process, text, port
                if not chunk and process.poll() is not None:
                    break
        raise AssertionError(f"{binary} not ready: markers={markers} output={''.join(output)[-2000:]}")
    finally:
        selector.close()


def stop(process):
    process.terminate()
    try:
        process.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate(timeout=5)


try:
    with tempfile.TemporaryDirectory(prefix="apollo_independent_") as directory:
        root = pathlib.Path(directory)
        login_dir = root / "login"
        world_dir = root / "world"
        cell_dir = root / "cell"
        machined_before = running_machined_pids()
        for d in (login_dir, world_dir, cell_dir):
            d.mkdir()

        # ---- 1. login: port 0 kernel-assigned (no machined), read actual port back from log ----
        login_args = [
            "--host", "127.0.0.1",
            "--directory-port", "0",
            "--directory-epochs", str(login_dir / "epochs.json"),
            "--service-register-port", "0",
            "--m1-port", "0",
        ]
        login, login_out, login_sr_port = start(
            login_binary, login_args, login_dir,
            ["service register listening on"], port_marker="service register listening on",
            timeout=15)

        # ---- 2. world: --m1-port 0 kernel-assigned + dial login to register (no machined) ----
        world_args = [
            "--world-id", "1",
            "--m1-port", "0",
            "--service-register-host", "127.0.0.1",
            "--service-register-port", str(login_sr_port),
            "--assign-spaces", "401,402",
        ]
        world, world_out, world_m1_port = start(
            world_binary, world_args, world_dir,
            ["Service register: dialing", "Server is running"],
            port_marker="WorldApp M1 link listening on", timeout=15)

        # world registers to login: login log shows "service registered: kind=1 id=1"
        # poll login output
        world_registered = False
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if "service registered: kind=1" in login_out:
                world_registered = True
                break
            time.sleep(0.2)
            # keep reading login output
            import select as _sel
            if _sel.select([login.stdout], [], [], 0.1)[0]:
                chunk = os.read(login.stdout.fileno(), 65536).decode(errors="replace")
                login_out += chunk
                if "service registered: kind=1" in login_out:
                    world_registered = True
                    break
        assert world_registered, f"world did not register to login: {login_out[-2000:]}"

        # ---- 3. cellServer: --m1-port 0 kernel-assigned + dial world to register (no machined) ----
        cell_args = [
            "--world-id", "1",
            "--m1-port", "0",
            "--register-host", "127.0.0.1",
            "--register-port", str(world_m1_port),
            "--cell-id", "21",
            "--add-space", "501:arena",
            "--add-space", "502:lobby",
        ]
        cell, cell_out, cell_m1_port = start(
            cell_binary, cell_args, cell_dir,
            ["Cell registration: dialing", "Server is running"],
            port_marker="Cell M1 link listening on", timeout=15)

        # cell registers to world: world log shows "cell registered: id=21"
        cell_registered = False
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if "cell registered: id=21" in world_out:
                cell_registered = True
                break
            time.sleep(0.2)
            import select as _sel
            if _sel.select([world.stdout], [], [], 0.1)[0]:
                chunk = os.read(world.stdout.fileno(), 65536).decode(errors="replace")
                world_out += chunk
                if "cell registered: id=21" in world_out:
                    cell_registered = True
                    break
        assert cell_registered, f"cell did not register to world: {world_out[-2000:]}"

        # ---- 3b. 967 self-report reconciliation (proof surface of the independent cell's real link): after cell
        # is accepted on 961 it sends up a 967 cell_space_report (its own spaces), world reconciles the match and records a reconciled line.
        space_reconciled = False
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if "space report reconciled" in world_out:
                space_reconciled = True
                break
            time.sleep(0.2)
            import select as _sel
            if _sel.select([world.stdout], [], [], 0.1)[0]:
                chunk = os.read(world.stdout.fileno(), 65536).decode(errors="replace")
                world_out += chunk
                if "space report reconciled" in world_out:
                    space_reconciled = True
                    break
        assert space_reconciled, (
            f"cell 967 report not reconciled by world: {world_out[-2000:]}")

        # ---- 3c. Administrative command forwarding (slice 2 L104): fleetctl drains via 956 to world
        # M1, world (no embedded kernel) forwards to the independent cell, cell accepts and logs
        # "cell drain begun"; the 957 reply returns via world (fleetctl exit 0).
        drain = subprocess.Popen(
            [fleetctl_binary, "drain", "--target",
             f"127.0.0.1:{world_m1_port}", "--peer", "world",
             "--timeout", "5"],
            cwd=cell_dir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            bufsize=0)
        children.append(drain)
        drain_out = ""
        drain_deadline = time.monotonic() + 15
        while time.monotonic() < drain_deadline:
            import select as _sel
            if _sel.select([drain.stdout], [], [], 0.1)[0]:
                chunk = os.read(drain.stdout.fileno(), 65536).decode(errors="replace")
                drain_out += chunk
                if "DRAIN_DRAINED" in drain_out or "DRAIN_REJECTED" in drain_out:
                    break
            if drain.poll() is not None:
                break
        # fleetctl drain exit 0 = 957 reply returned via world successfully; cell log line
        # "cell drain begun" = world forwarded to the independent cell successfully.
        try:
            drain.wait(timeout=10)
        except subprocess.TimeoutExpired:
            drain.kill()
            drain.wait(timeout=5)
        assert drain.returncode == 0, (
            f"fleetctl drain failed rc={drain.returncode}: {drain_out[-2000:]}")
        cell_drained = False
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if "cell drain begun" in cell_out:
                cell_drained = True
                break
            time.sleep(0.2)
            import select as _sel
            if _sel.select([cell.stdout], [], [], 0.1)[0]:
                chunk = os.read(cell.stdout.fileno(), 65536).decode(errors="replace")
                cell_out += chunk
                if "cell drain begun" in cell_out:
                    cell_drained = True
                    break
        assert cell_drained, f"cell did not accept forwarded drain: {cell_out[-2000:]}"

        # ---- 3d. Production cellServer module rollout (audit finding 351: the ok-flag and drive-name
        # registration fix lacked a production-path test -- WorldAppM1LinkTests/UpdateContinuityTests only
        # drive the tests/cell_host.hpp parallel implementation). Here we drive one full round against the
        # real cellServer via world's 952/953 forwarding chain: prepare -> commit (kObserving, drive name
        # registered only after commit succeeds -- observation-window onTick hits only the activated version) -> self-driven
        # observation window -> kPromoted. Assert ok and terminal state in reply; cell log shows committed line (production branch).
        module_good = ("return { onTick = function() end, "
                       "smoke = function() return true end }")
        m1 = RolloutM1Client("127.0.0.1", world_m1_port, "smoke-rollout", routes)
        try:
            m1.handshake()
            # prepare: acceptance means kCanaryPending (version not activated).
            r = m1.request(91001, 1, "prodgreet", 7, module_good, 5, 0)
            assert r["ok"] and r["state"] == 2, f"prepare not kCanaryPending: {r}"
            assert r["version"] == 0, f"prepare must not activate: {r}"
            # Negative boundary (audit findings 3d/3e): during kCanaryPending the drive name must not yet be registered.
            # If it regresses to registering at prepare (the original bug shape), post_tick will
            # call_module(name,"onTick") and hit a "module not a table" fault, and that
            # fault is recorded at tick < begin_tick, excluded by module_faults_since --
            # the observation window still shows zero faults and promotes as usual. So wait a few ticks before commit and
            # assert the cell log has no "module not a table" fault line for this module.
            pre_commit_fault = False
            for _ in range(5):
                time.sleep(0.2)
                import select as _sel
                if _sel.select([cell.stdout], [], [], 0.1)[0]:
                    chunk = os.read(cell.stdout.fileno(), 65536).decode(errors="replace")
                    cell_out += chunk
                if ("script fault: module=prodgreet" in cell_out
                        and "module not a table" in cell_out):
                    pre_commit_fault = True
                    break
            assert not pre_commit_fault, \
                "kCanaryPending must not register drive name (module not a table " \
                f"fault observed): {cell_out[-2000:]}"
            # commit: kObserving, version activated, drive name registered (production cell_last_rollout_name).
            r = m1.request(91002, 2, "prodgreet", 7, "", 5, 0)
            assert r["ok"] and r["state"] == 3, f"commit not kObserving: {r}"
            assert r["version"] == 7, f"commit must activate version 7: {r}"
            # Observation window self-drives to kPromoted (healthy window, zero faults).
            promoted = False
            for _ in range(30):
                r = m1.request(91003, 4, "prodgreet", 7, "", 5, 0)
                if r["state"] == 6:
                    assert r["faults"] == 0, \
                        f"promoted module must have zero window faults: {r}"
                    promoted = True
                    break
                time.sleep(0.2)
            assert promoted, f"healthy module did not promote: {r}"
            # Terminal-phase discipline: under kPromoted the rollback op = reject (only meaningful in kRollingBack) --
            # production cellServer op3 non-kCanaryPending branch must judge by state==kRolledBack.
            r = m1.request(91004, 3, "prodgreet", 7, "", 5, 0)
            assert not r["ok"], f"rollback outside kRollingBack must be rejected: {r}"
        finally:
            m1.close()

        # Drive-name registration (production face): cell log committed line = registration only after commit succeeds,
        # post_tick calls onTick only on the activated version -- no "module not a table"
        # polluting the observation window. Healthy window zero faults (reply faults=0) proves it directly.
        committed = False
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if "cell module rollout committed: prodgreet v7" in cell_out:
                committed = True
                break
            time.sleep(0.2)
            import select as _sel
            if _sel.select([cell.stdout], [], [], 0.1)[0]:
                chunk = os.read(cell.stdout.fileno(), 65536).decode(errors="replace")
                cell_out += chunk
                if "cell module rollout committed: prodgreet v7" in cell_out:
                    committed = True
                    break
        assert committed, "cellServer did not log committed rollout (drive-name path): " \
                          f"{cell_out[-2000:]}"

        # ---- 3e. Fault rollback (production cellServer op3 ok-flag): v2 onTick must blow up -> observation window
        # early-fails and self-drives rollback -> kRolledBack + reply ok (production branch state==kRolledBack).
        module_bad = ("return { onTick = function() error('boom') end, "
                      "smoke = function() return true end }")
        m2 = RolloutM1Client("127.0.0.1", world_m1_port, "smoke-rollout-2", routes)
        try:
            m2.handshake()
            r = m2.request(91011, 1, "prodcalc", 8, module_bad, 600, 0)
            assert r["ok"] and r["state"] == 2, f"bad prepare not kCanaryPending: {r}"
            r = m2.request(91012, 2, "prodcalc", 8, "", 600, 0)
            assert r["ok"] and r["state"] == 3, f"bad commit not kObserving: {r}"
            rolled_back = False
            for _ in range(30):
                r = m2.request(91013, 4, "prodcalc", 8, "", 600, 0)
                if r["state"] == 7:
                    rolled_back = True
                    break
                time.sleep(0.2)
            assert rolled_back, f"bad module did not roll back: {r}"
            # Fault reply really carries window faults (backed by the fault-sink log):
            # production op4 status reply faults = sum of statuses window_faults, not constant zero.
            assert r["faults"] > 0, \
                f"failed module must report window faults: {r}"
            # fault sink has logged the "boom" runtime error to the cell log (observation face really works).
            fault_seen = False
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                import select as _sel
                if _sel.select([cell.stdout], [], [], 0.1)[0]:
                    chunk = os.read(cell.stdout.fileno(), 65536).decode(errors="replace")
                    cell_out += chunk
                if "script fault: module=prodcalc" in cell_out and "boom" in cell_out:
                    fault_seen = True
                    break
                time.sleep(0.1)
            assert fault_seen, f"fault sink did not log boom for prodcalc: {cell_out[-2000:]}"
        finally:
            m2.close()

        # ---- 4. machined not involved: process-level check ----
        # Checking captured output buffers alone is insufficient: if machined runs as a separate process, its output is in no
        # buffer. Use pgrep to compare the machined pid set before and after the test, proving no new machined process
        # (pre-existing local ones don't count). If pgrep is unavailable, fall back to output-text check and print a warning.
        machined_seen = "machined" in (world_out + cell_out + login_out).lower()
        machined_after = running_machined_pids()
        if machined_before is not None and machined_after is not None:
            new_machined = machined_after - machined_before
            assert not new_machined, f"machined process appeared during test: {sorted(new_machined)}"
        else:
            assert not machined_seen, \
                "machined should not participate in independent registration"
            print("WARN: pgrep unavailable; fell back to output-text machined check")

        print("PASS: World/cell independent registration without machined")
        print("  - world registered to login (kind=1 id=1 peer=world-1)")
        print("  - cell registered to world (id=21)")
        print("  - production cellServer module rollout: healthy promote + fault rollback")
        print("  - no machined process involved")

        stop(cell)
        stop(world)
        stop(login)
finally:
    for process in children:
        if process.poll() is None:
            process.kill()
            process.communicate(timeout=5)
