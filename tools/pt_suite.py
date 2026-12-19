"""Schedule the lighting plan on a local Windows DXR replay host."""
import argparse
import csv
import json
import math
import subprocess
import sys
from pathlib import Path

if __package__:
    from .pt_compare import file_hash, parse_sampling
else:
    from pt_compare import file_hash, parse_sampling


def studies(mode):
    # Base first. Each subsequent value is tested individually against it.
    cases = {
        "visibility": ["95", "95+262144", "87", "8388703", "16777311", "25165919", "1119"],
        "direct": ["94", "94+8", "33554526"],
        "adaptive": ["95", "2097247", "67108959"],
        "checker": ["95", "95:128"],
        "proposals": ["95", "95+1", "95+2", "95+4"],
        "traversal": ["95", "8287", "351", "607", "2147483743"],
        "matte": ["8287", "8287+131072"],
        "unified": ["95+2048", "95+67584"],
        "reconstruction": ["95", "95+1024", "95+4096", "95+8192", "95+2048"],
        "fallback": ["95+2048", "95+3072"],
        "guiding": ["1048671", "1048671+256"],
        "network": ["1048671", "1048671+16384", "1048671+49152"],
    }
    for domain, name in enumerate(("diffuse", "glossy", "sun", "area", "di", "gi", "roulette")):
        if mode == 21 and name == "roulette":
            continue
        base = 94 if name in ("di", "area") else 95
        cases["sequence-" + name] = [str(base), *(f"{base | (1 << bit)}:{1 << domain}" for bit in (29, 30))]
    if mode == 22:
        cases.update({
            "depth": ["95:7:3", "95:7:1", "95:7:2"],
            "roulette": ["95:7:3", *(f"95:7:3:{v}" for v in ("25:0", "100:0", "0:25", "0:100", "100:100"))],
            "regularization": ["95", "4194399"],
            "emitters": ["95", "95+1", "8287", "524383"],
            "sorting": ["95", "95+32", "95+64", "95+128", "95+224", "223"],
            "tail": ["1048671:7:2", "1048671:7:2+512"],
            "tail-fresh": ["1081439:7:2", "1081439:7:2+512"],
            "glossy-prefix": ["1048671:7:2+512", "1048671:7:2+524800"],
        })
    else:
        cases["redistribute"] = ["67108959", "67108959+16"]
    return cases


def channels(name, mode):
    if mode == 21:
        return ["beauty"]
    if name == "guiding":
        return ["beauty", "emitter-mis", "emitter-cosine"]
    if name == "emitters":
        return ["beauty", "emitter-mis", "emitter-cosine", "emitter-glossy", "glass", "film"]
    if name in ("visibility", "direct", "proposals"):
        return ["beauty", "local", "fill", "sun-diffuse", "sun-specular"]
    if name in ("depth", "roulette", "regularization", "tail", "tail-fresh", "glossy-prefix"):
        return ["beauty", "segment1", "segment2", "segment3"]
    return ["beauty"]


def diffuse_evidence(root):
    """Require measured work and matched linear images before extending the path."""
    base, variant = studies(22)["tail"]
    selection = parse_sampling(variant)
    with (root/"tail"/"census.csv").open(newline="", encoding="utf-8") as stream:
        measured = any(int(row["study"]) == selection.study and int(row["path_depth"]) == selection.path_depth and
                       int(row["sampling"]) == selection.mask and
                       0 < int(row["tail_accepted"]) <= int(row["tail_visible"]) <= int(row["tail_tested"]) and
                       0 < float(row.get("second_ns_per_accepted") or 0) < math.inf
                       for row in csv.DictReader(stream))
    if not measured:
        return False
    # Compare both sides to the same reference for each channel. These checks
    # establish data availability, not an acceptable amount of bias or cost.
    with (root/"tail"/"energy.csv").open(newline="", encoding="utf-8") as stream:
        images = {(r["channel"], r["selection"]): r for r in csv.DictReader(stream)}
    for channel in ("beauty", "segment2"):
        a, b = (images.get((channel, key)) for key in (base, variant))
        if not a or not b or not a["reference"] or a["reference"] != b["reference"]:
            return False
        if not all(0 <= float(r["rgb_rmse"]) < math.inf and
                   all(math.isfinite(float(r["delta_" + c])) for c in "rgb") for r in (a, b)):
            return False
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("helper", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--adapter", required=True)
    parser.add_argument("--driver", required=True)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--mode", choices=(21, 22), type=int, required=True)
    parser.add_argument("--frame", type=int, default=0)
    parser.add_argument("--budget", type=int, required=True)
    parser.add_argument("--samples", type=int, default=128)
    parser.add_argument("--cases", nargs="+", help="default runs every applicable study")
    parser.add_argument("--trajectory", action="store_true")
    parser.add_argument("--motion", type=int, default=0, help="compare the last 2..32 moving frames in each case")
    parser.add_argument("--geometry", action="store_true")
    parser.add_argument("--size-queries", action="store_true")
    args = parser.parse_args()
    helper, scene = args.helper.resolve(strict=True), args.scene.resolve(strict=True)
    cases = studies(args.mode)
    selected = args.cases or list(cases)
    if len(set(selected)) != len(selected) or not set(selected) <= cases.keys():
        parser.error("select unique cases from " + ", ".join(cases))
    if not 0 <= args.budget <= 100 or not 1 <= args.samples <= 600 or not 0 <= args.frame <= 600:
        parser.error("invalid budget, reference sample count or source frame")
    if args.motion and not 2 <= args.motion <= min(32, args.frame or 600):
        parser.error("--motion requires 2..32 available frames")
    if "glossy-prefix" in selected:
        selected = [k for k in selected if k != "glossy-prefix"]
        if "tail" not in selected:
            selected.append("tail")
        selected.append("glossy-prefix")
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    label = " / ".join([args.revision, args.adapter, args.driver])
    meta = dict(adapter=args.adapter, driver=args.driver, revision=args.revision, mode=args.mode,
                budget=args.budget, frame=args.frame, helper=file_hash(helper), scene=file_hash(scene),
                upscaler="native", cases={k: cases[k] for k in selected}, trajectory=args.trajectory, motion=args.motion,
                samples=args.samples, geometry=args.geometry, size_queries=args.size_queries)
    (root/"manifest.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    if args.geometry or args.size_queries:
        commands = [("blas-study", "blas", 0), ("lod-sweep", "lod", 30)] if args.geometry else []
        if args.size_queries:
            commands.append(("blas-study", "compact-sizes", 1))
        for command, output, value in commands:
            subprocess.run([str(helper), "--scene-" + command, str(scene), str(root/(output + ".csv")),
                            str(args.mode), str(args.frame), str(value)], check=True, cwd=helper.parent)
    for name in selected:
        if name == "glossy-prefix" and not diffuse_evidence(root):
            (root/"glossy-prefix-skipped.txt").write_text(
                "Missing diffuse reuse, measured cost or matched reference errors. The glossy study was skipped.\n", encoding="utf-8")
            continue
        base, *variants = [str(parse_sampling(v)) for v in cases[name]]
        command = [sys.executable, str(Path(__file__).with_name("pt_compare.py")), str(helper), str(scene),
                   str(root/name), "--mode", str(args.mode), "--budget", str(args.budget), "--frame", str(args.frame),
                   "--samples", str(args.samples), "--label", label, "--base", base, "--variants", *variants,
                   "--channels", *channels(name, args.mode), "--stability", "--converged"]
        if args.motion:
            command.extend(["--motion", str(args.motion)])
        if args.trajectory:
            command.append("--trajectory")
        if name in ("guiding", "network", "tail", "tail-fresh", "glossy-prefix"):
            command.append("--startup")
        subprocess.run(command, check=True)
        run = json.loads((root/name/"run.json").read_text(encoding="utf-8"))
        if run["sha256"] != meta["helper"] or run["scene_sha256"] != meta["scene"]:
            raise ValueError(f"{name}: helper or scene changed during the suite")


if __name__ == "__main__":
    main()
