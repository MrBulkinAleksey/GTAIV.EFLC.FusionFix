#!/usr/bin/env python3
"""Steam/Proton GTA IV test session. See gta-test.md. Python 3.9+, Linux."""
import argparse
import base64
import csv
import fcntl
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import subprocess
import sys
import time

ROOT = Path.home() / ".fusionfix-test"
CONTROL = ROOT / "control.sock"
REMOTE = "python3 -I /home/alexey/fusionfix-reflection-neutral-brightness/tools/gta_test.py bridge"
ACTIONS = ("status", "start", "stop")


def game_process(proc):
    try:
        if proc.stat().st_uid != os.getuid() or (proc / "comm").read_bytes().strip().lower() != b"gtaiv.exe":
            return False
        env = (proc / "environ").read_bytes().split(b"\0")
        return b"SteamAppId=12210" in env or b"SteamGameId=12210" in env
    except OSError:
        return False


def games():
    return [int(p.name) for p in Path("/proc").iterdir() if p.name.isdigit() and game_process(p)]


class Session:
    def __init__(self, args):
        self.allow_stop = args.allow_stop
        self.launch = (["flatpak", "run", "com.valvesoftware.Steam"] if args.flatpak else ["steam"])
        if not shutil.which(self.launch[0]):
            raise RuntimeError(f"Cannot find {self.launch[0]} in PATH")
        self.launch += ["-applaunch", "12210"]
        self.child = None
        self.last_start = -float("inf")

    def handle(self, action):
        pids = games()
        if action == "status":
            return {"game_pids": pids, "stop_enabled": self.allow_stop}
        if action == "start":
            if pids:
                return {"already_running": pids}
            if time.monotonic() - self.last_start < 90 or (self.child and self.child.poll() is None):
                raise RuntimeError("Steam launch still pending or within 90 s cooldown")
            self.child = subprocess.Popen(self.launch, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                          start_new_session=True)
            self.last_start = time.monotonic()
            return {"launch_requested": True}
        if action == "stop" and self.allow_stop:
            if len(pids) != 1:
                raise RuntimeError("Expected exactly one GTAIV.exe from Steam app 12210")
            pid = pids[0]
            fd = os.pidfd_open(pid)
            try:
                if not game_process(Path("/proc") / str(pid)):
                    raise RuntimeError("Game process changed")
                signal.pidfd_send_signal(fd, signal.SIGTERM)
            finally:
                os.close(fd)
            return {"termination_requested": pid}
        raise RuntimeError("Command disabled")


def connect(args):
    session = Session(args)
    cmd = ["ssh", "-T", "-S", "none", "-o", "ExitOnForwardFailure=yes", "-o", "ServerAliveInterval=20",
           "-o", "ServerAliveCountMax=3"]
    if args.reuse_forward:
        cmd.extend(["-o", "ClearAllForwardings=yes"])
    else:
        cmd.extend(["-R", "127.0.0.1:5051:127.0.0.1:5051"])
    if args.port is not None:
        cmd.extend(["-p", str(args.port)])
    cmd.extend(["--", args.host, REMOTE])
    ssh = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        for line in ssh.stdout:
            action = line.strip()
            if action not in ACTIONS:
                raise RuntimeError(f"Unexpected bridge output: {action!r}")
            try:
                result = session.handle(action)
            except (OSError, RuntimeError) as exc:
                result = {"error": str(exc)}
            print(action, result, flush=True)
            ssh.stdin.write(json.dumps(result) + "\n")
            ssh.stdin.flush()
        return ssh.wait()
    finally:
        if ssh.poll() is None:
            ssh.terminate()
            ssh.wait()


def bridge():
    # Only the SSH session can relay commands. Keep stdout exclusively for its protocol.
    ROOT.mkdir(mode=0o700, exist_ok=True)
    if ROOT.is_symlink() or ROOT.stat().st_uid != os.getuid() or ROOT.stat().st_mode & 0o077:
        raise RuntimeError(f"Expected a private directory at {ROOT}")
    with (ROOT / "lock").open("a") as lock, socket.socket(socket.AF_UNIX) as server:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if CONTROL.is_socket():
            CONTROL.unlink()
        server.bind(str(CONTROL))
        try:
            server.listen(4)
            print("FusionFix bridge ready. Keep this terminal open. Ctrl+C disconnects.", file=sys.stderr)
            while True:
                ready, _, _ = select.select([server, sys.stdin], [], [])
                if sys.stdin in ready:
                    return
                conn, _ = server.accept()
                with conn:
                    conn.settimeout(4)
                    try:
                        with conn.makefile("rb") as stream:
                            action = stream.readline(32).decode("ascii", "replace").strip()
                    except OSError:
                        continue
                    if action not in ACTIONS:
                        continue
                    print(action, flush=True)
                    if not select.select([sys.stdin], [], [], 10)[0]:
                        raise RuntimeError("No agent response")
                    response = sys.stdin.buffer.readline(4096)
                    if not response.endswith(b"\n"):
                        return
                    try:
                        conn.sendall(response)
                    except OSError:
                        pass
        finally:
            CONTROL.unlink(missing_ok=True)


def control(action):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(15)
        sock.connect(str(CONTROL))
        sock.sendall((action + "\n").encode())
        with sock.makefile("rb") as stream:
            reply = json.loads(stream.readline(4096))
    if "error" in reply:
        raise RuntimeError(reply["error"])
    return reply


def debug(command, timeout=15, **fields):
    # The profiler has a separate server-side deadline (30 s by default).
    if command == "profiler":
        fields["timeout"] = min(120, max(1, int(timeout) - 5))
    with socket.create_connection(("127.0.0.1", 5051), timeout) as sock:
        sock.sendall((json.dumps(dict(fields, cmd=command, id=1)) + "\n").encode())
        with sock.makefile("rb") as stream:
            reply = json.loads(stream.readline(64 << 20))
    if not reply.get("ok"):
        raise RuntimeError(reply.get("error", "Debug server error"))
    return reply


def wait_scene(seconds):
    deadline = time.monotonic() + seconds
    while True:
        try:
            return debug("scene", timeout=5)
        except (OSError, RuntimeError, ValueError) as exc:
            if time.monotonic() >= deadline:
                raise RuntimeError(f"No player scene after {seconds}s: {exc}") from exc
        time.sleep(2)


def helper_tail():
    # Short window only. Full per-source captures require the on-disk logs.
    return debug("log_tail", feature="UpscalerHelper", lines=1000)["lines"]


def frame_rows(lines):
    # Build submission precedes the corresponding fenced GPU readback.
    # A reused scene has no new build. Never carry the previous CPU cost over.
    builds = {}
    for line in lines:
        _, marker, payload = line.partition("DX12 ")
        if not marker or not payload.startswith(("frame=", "build_frame=", "group_frame=", "lod_frame=")):
            continue
        row = dict(field.split("=", 1) for field in payload.split() if "=" in field)
        if "epoch" not in row:
            continue
        if "lod_frame" in row:
            key = row["epoch"], row.pop("lod_frame")
            builds.setdefault(key, {}).update({"lod_" + k: v for k, v in row.items()
                                               if k not in ("epoch", "serial")})
        elif "build_frame" in row or "group_frame" in row:
            key = "build_frame" if "build_frame" in row else "group_frame"
            builds.setdefault((row["epoch"], row.pop(key)), {}).update(row)
        elif "frame" in row and "final_post_ms" in row:
            row.update(builds.pop((row["epoch"], row["frame"]), {}))
            yield row


def write_frames(path, rows):
    fields = list(dict.fromkeys(key for row in rows for key in row))
    with path.open("x", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def matching_timing(mode, line, mask):
    if not mode:
        return "DXR GPU (" in line
    return f"DX12 GPU mode {mode} " in line and f" disable {128 | mask} " in line


def wait_gpu(mode, before, mask):
    # Wait for completed GPU blocks from this run. Initial shader compilation
    # can leave the original image visible long after the mode request.
    deadline = time.monotonic() + 120
    seen = set()
    while time.monotonic() < deadline:
        time.sleep(2)
        lines = helper_tail()
        recent = [line for line in lines if line not in before]
        blocks = [line for line in recent if matching_timing(mode, line, mask)]
        seen.update(blocks)
        if blocks and len(seen) >= (2 if mode else 1):
            return blocks[-1]
    raise RuntimeError(f"No fresh GPU timing for mode {mode}. Check DXR and the helper log")


def capture(directory, frames):
    directory.mkdir(parents=True, exist_ok=False)
    scene = debug("scene")
    (directory / "scene.json").write_text(json.dumps(scene, indent=2))
    shot = debug("screenshot", max_width=3840, timeout=30)
    (directory / "frame.png").write_bytes(base64.b64decode(shot["data"], validate=True))
    profile = debug("profiler", timeout=90)
    (directory / "gpu.json").write_text(json.dumps(profile, indent=2))
    cpu = debug("cpu_scopes", timeout=40, frames=frames)
    (directory / "cpu.json").write_text(json.dumps(cpu, indent=2))
    return {"capture": str(directory), "frame_ms": cpu["frame_ms"], "p95_ms": cpu["p95_ms"],
            "frames": cpu["frames"], "width": shot["width"], "height": shot["height"]}


def compare(directory):
    def setting(key):
        return debug("ini_get", section="DEBUG", key=key)["value"].strip()

    def camera(value):
        saved = debug("ini_set", section="DEBUG", key="RayTracingIndependentCamera", value=value)
        if saved["value"].strip() != value:
            raise RuntimeError("Independent camera setting did not persist")

    original = setting("RayTracingIndependentCamera")
    mask = int(setting("RayTracingRasterDisable"))
    if original not in ("0", "1") or setting("RayTracingDebugView") != "0" or mask & ~(127 | 1792 | (2047 << 20)):
        raise RuntimeError("Expected view 0 and a valid user raster disable mask")
    raw_sampling = (setting("RayTracingCameraSampling") or "95").strip()
    sampling = int(raw_sampling, 16 if raw_sampling.lower().startswith("0x") else 10)
    if not 0 <= sampling < (1 << 32):
        raise RuntimeError("Expected an unsigned camera sampling mask")
    sampling &= ~32
    experiments = int(setting("RayTracingRasterExperiments") or "114")
    if experiments & ~511:
        raise RuntimeError("Unknown raster experiment")
    hardware = int(setting("RayTracingHardwarePrimary") or "1") != 0
    options = mask | ((experiments | (128 if hardware else 0)) << 11)
    debug("scene")
    directory.mkdir(parents=True, exist_ok=False)
    results = {}
    changed = False
    try:
        frozen = debug("freeze", on=True)
        frozen["original_independent_camera"] = original
        frozen["raster_disable"] = mask
        frozen["raster_experiments"] = experiments
        frozen["camera_sampling"] = sampling
        (directory / "camera.json").write_text(json.dumps(frozen, indent=2))
        for mode in (0, 21, 22):
            if mode == 21 and original == "0":
                changed = True
                camera("1")
                time.sleep(1)
            before = set(helper_tail())
            debug("dxr_view", mode=mode)
            print(f"Waiting for GPU samples in mode {mode}", flush=True)
            block = wait_gpu(mode, before, options)
            folder = directory / str(mode)
            result = capture(folder, 60)
            lines = helper_tail()
            (folder / "helper.json").write_text(json.dumps(lines, indent=2))
            # Only attach telemetry following the latest GPU window.
            window = next((i for i in reversed(range(len(lines)))
                           if "DX12 GPU mode " in lines[i] or "DXR GPU (" in lines[i]), None)
            latest = lines[window] if window is not None else ""
            if latest in before or not matching_timing(mode, latest, options):
                raise RuntimeError(f"Lost mode {mode} during capture")
            result["raster_disable"] = mask
            result["raster_experiments"] = experiments
            if mode:
                tag = f"DX12 bounce mode {mode} disable {128 | options} "
                telemetry = lines[window + 1:]
                result["hardware_primary"] = hardware
                result["camera_sampling"] = sampling
                result["shadow_film"] = next((x for x in telemetry if "DX12 shadow maps " in x), None)
                result["hybrid"] = next((x for x in telemetry if "DX12 Hybrid:" in x), None)
                result["passes"] = next((x for x in telemetry if "DX12 passes ms:" in x), None)
                result["first_segment"] = next((x for x in telemetry if "DX12 first segment ms:" in x), None)
                result["bounce"] = next((x for x in telemetry if tag in x), None)
                result["diagnostics"] = [line for line in telemetry if "DX12 " in line and
                                         not any(f"DX12 {key}=" in line for key in
                                                 ("frame", "build_frame", "group_frame", "lod_frame", "build_gpu_frame",
                                                  "light_frame", "helper_id", "gpu_id"))]
                rows = [row for row in frame_rows(line for line in lines if line not in before)
                        if row.get("mode") == str(mode) and row.get("disable") == str(128 | options)]
                if rows:
                    if any(row.get("sampling") != str(sampling) for row in rows):
                        raise RuntimeError(f"Unexpected camera sampling in mode {mode}, expected {sampling}")
                    write_frames(folder / "frames.csv", rows)
                    result["profiled_frames"] = len(rows)
            result["last_gpu_block"] = latest
            result["warmup"] = block
            results[mode] = result
            (directory / "summary.json").write_text(json.dumps(results, indent=2))
    finally:
        try:
            debug("dxr_view", mode=0)
        finally:
            try:
                if changed:
                    camera(original)
            finally:
                debug("freeze", on=False)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    client = commands.add_parser("connect", help="Run in the Steam desktop session")
    client.add_argument("host", help="SSH user@host or SSH config alias")
    client.add_argument("-p", "--port", type=int)
    client.add_argument("--reuse-forward", action="store_true", help="Keep a separate SSH tunnel for 5051")
    client.add_argument("--flatpak", action="store_true")
    client.add_argument("--allow-stop", action="store_true", help="Allow SIGTERM, unsaved progress may be lost")
    commands.add_parser("bridge", help="Internal SSH endpoint")
    for action in ACTIONS:
        commands.add_parser(action)
    commands.add_parser("wait").add_argument("--seconds", type=int, default=180)
    commands.add_parser("capture").add_argument("directory", type=Path)
    commands.add_parser("compare", help="Freeze the current shot and compare 0, 21 and 22").add_argument("directory", type=Path)
    export = commands.add_parser("frames", help="Export independent-camera counters from the helper log")
    export.add_argument("log", type=Path)
    export.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.action == "frames":
        with args.log.open(encoding="utf-8", errors="replace") as file:
            rows = list(frame_rows(file))
        if not rows:
            raise RuntimeError("No complete DX12 frame profiles in the log. Enable RayTracingRayCounters")
        write_frames(args.output, rows)
        return
    if args.action == "connect":
        return connect(args)
    if args.action == "bridge":
        return bridge()
    if args.action in ACTIONS:
        result = control(args.action)
    elif args.action == "wait":
        result = wait_scene(args.seconds)
    elif args.action == "compare":
        result = compare(args.directory)
    else:
        result = capture(args.directory, 240)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError, ValueError, KeyError) as error:
        sys.exit(str(error))
