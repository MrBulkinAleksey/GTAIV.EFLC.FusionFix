"""Edit DXR lights and inspect existing reflection hits over the FusionFix debug tunnel.

Examples:
    python3 tools/dxr_editor.py view normals
    python3 tools/dxr_editor.py view sources
    python3 tools/dxr_editor.py set 0 rect -266 433 16 --axis 0 -1 0 --rgb 8 4 2 --size 2 1
    python3 tools/dxr_editor.py remove 0
    python3 tools/dxr_editor.py load street.json
    python3 tools/dxr_editor.py inspect 0.5 0.5
"""
import argparse
import json
from pathlib import Path
from frame_capture_watch import call

VIEWS = ("off", "albedo", "normals", "surface", "textures", "families", "sources", "lenses", "scene",
         "depth", "scene-albedo", "scene-normals", "scene-surface", "meshes", "scene-textures",
         "raster-static", "raster-depth", "raster-albedo", "raster-normals", "raster-surface",
         "raster-motion", "raster", "path", "raster-reduced")
SHAPES = ("off", "rect", "disk", "tube")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", type=int, default=5051)
    parser.add_argument("--file", type=Path, help="Record successful light edits in a local JSON preset")
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("record").add_argument("frames", type=int, help="Record 1-600 frames, 0 to stop and rearm")
    commands.add_parser("view").add_argument("mode", choices=VIEWS)
    commands.add_parser("load").add_argument("preset", type=Path)
    commands.add_parser("inspect").add_argument("uv", nargs=2, type=float)
    commands.add_parser("remove").add_argument("slot", type=int, choices=range(8))
    edit = commands.add_parser("set")
    edit.add_argument("slot", type=int, choices=range(8))
    edit.add_argument("shape", choices=SHAPES[1:])
    edit.add_argument("xyz", nargs=3, type=float)
    edit.add_argument("--axis", nargs=3, type=float, default=[0, 0, -1])
    edit.add_argument("--rgb", nargs=3, type=float, default=[4, 4, 4])
    edit.add_argument("--size", nargs=2, type=float, default=[1, 1], help="Half extents or radii in metres")
    edit.add_argument("--range", type=float, default=12)
    args = parser.parse_args()
    if args.action == "record":
        if not 0 <= args.frames <= 600:
            parser.error("record requires 0 to 600 frames")
        print(call(args.port, "dxr_record", frames=args.frames))
        return
    if args.action == "view":
        print(call(args.port, "dxr_view", mode=VIEWS.index(args.mode)))
        return
    if args.action == "inspect":
        print(call(args.port, "material_inspect", x=args.uv[0], y=args.uv[1]))
        return
    if args.action == "load":
        changes = json.loads(args.preset.read_text())
    elif args.action == "remove":
        changes = {str(args.slot): {"shape": 0}}
    else:
        changes = {str(args.slot): dict(shape=SHAPES.index(args.shape), x=args.xyz[0], y=args.xyz[1],
            z=args.xyz[2], dx=args.axis[0], dy=args.axis[1], dz=args.axis[2], r=args.rgb[0],
            g=args.rgb[1], b=args.rgb[2], width=args.size[0], height=args.size[1], range=args.range)}
    saved = json.loads(args.file.read_text()) if args.file and args.file.exists() else {}
    for key, light in changes.items():
        print(key, call(args.port, "dxr_light", slot=int(key), **light))
        saved[key] = light
        if args.file:
            args.file.write_text(json.dumps(saved, indent=2) + "\n")


if __name__ == "__main__":
    main()
