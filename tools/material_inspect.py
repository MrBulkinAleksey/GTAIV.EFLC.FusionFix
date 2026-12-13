#!/usr/bin/env python3
"""Inspect a pixel of the next scene frame through FusionFix's local debug server.

Set [DEBUG] DebugServerPort = 5051 and restart the game. Keep the camera still.
Use top-left screenshot pixels and the full uncropped screenshot size or fractions:
    python3 tools/material_inspect.py 960 540 --size 1920 1080
    python3 tools/material_inspect.py 0.5 0.5 --json

A capture can stall rendering. Only changes to colour target 0 are attributed to
draws. The G-buffer values are sampled at lighting time, before forward overlays.
Sun means a change in the output of a directional lighting shader, which can
also include ambient light. DXR matches compare model, mesh and placement in the
latest submitted packet, not ray hits. Model presets are candidates for the
draw. Actual PS and VS tags are hex, with the high bit indicating bytecode size
when no FusionShaders tag was found.
"""
import argparse
import json
from pathlib import Path
import re
import socket


def annotate(text, folder):
    """Match only FusionShaders signatures from the local shader checkout."""
    tag = re.compile(r'\b(ps|vs) ([0-9A-F]+)\b')
    wanted = {int(value, 16) for _, value in tag.findall(text)}
    names = {}
    if wanted and folder.is_dir():
        signature = re.compile(rb'def\s+c(?:219|230),\s*1\.8395173895e\+25[^\n]*?//\s*(\d+)')
        for path in folder.rglob("*.asm"):
            match = signature.search(path.read_bytes())
            if match and int(match[1]) in wanted:
                names.setdefault(int(match[1]), set()).add(path.stem)

    def label(match):
        shaders = names.get(int(match[2], 16), set())
        return match[0] + (" (" + ", ".join(sorted(shaders)) + ")" if shaders else "")

    return tag.sub(label, text)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("x")
    parser.add_argument("y")
    parser.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    parser.add_argument("--port", type=int, default=5051)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--shaders", type=Path, default=Path(__file__).resolve().parents[1] /
                        "shaders/GTAIV.EFLC.FusionShaders/win32_30_nv8")
    args = parser.parse_args()
    request = dict(id=1, cmd="material_inspect", x=args.x, y=args.y, timeout=60)
    if args.size:
        request["width"], request["height"] = args.size
    try:
        with socket.create_connection(("127.0.0.1", args.port), timeout=70) as sock, sock.makefile("rb") as stream:
            sock.sendall((json.dumps(request) + "\n").encode())
            reply = json.loads(stream.readline())
        if not reply.get("ok"):
            parser.error(reply.get("error", "inspection failed"))
        if args.json:
            print(json.dumps(reply, indent=2))
            return
        print(annotate(reply["summary"], args.shaders), end="")
        for model in reply["models"]:
            print(f'Model {model["index"]} ({model["hash"]}) shader candidates')
            for shader in model["model_shaders"]:
                print("  " + shader)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
