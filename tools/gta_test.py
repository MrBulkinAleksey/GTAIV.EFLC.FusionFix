#!/usr/bin/env python3
"""Steam/Proton GTA IV test session. See gta-test.md. Python 3.9+, Linux."""
import argparse
import base64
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
    args = parser.parse_args()
    if args.action == "connect":
        return connect(args)
    if args.action == "bridge":
        return bridge()
    if args.action in ACTIONS:
        result = control(args.action)
    elif args.action == "wait":
        result = wait_scene(args.seconds)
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
