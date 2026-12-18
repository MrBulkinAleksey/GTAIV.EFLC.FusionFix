"""Run frozen PT comparisons with the native Windows helper. Keep every input and result local."""
import argparse
import csv
import hashlib
import json
import math
import subprocess
from pathlib import Path
from statistics import median


def measure(path, mask, frame, profile):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if not reader.fieldnames or len(set(reader.fieldnames)) != len(reader.fieldnames):
            raise ValueError(f"{path}: missing or duplicate CSV fields")
        rows = [r for r in reader if r["stat"] == "sample"]
    if len(rows) != 60 or any(None in r or None in r.values() for r in rows):
        raise ValueError(f"{path}: expected 60 complete camera samples")
    metadata = {}
    for key in ("source", "mode", "width", "height", "capacity_width", "capacity_height", "disable",
                "perf", "sampling", "split_mask", "hit_batches", "film_queue", "film_slots"):
        values = {int(r[key]) for r in rows}
        if len(values) != 1:
            raise ValueError(f"{path}: {key} changed during measurement")
        metadata[key] = values.pop()
    if metadata["mode"] != 22 or metadata["sampling"] != mask or (frame and metadata["source"] != frame):
        raise ValueError(f"{path}: unexpected mode, frame or sampling mask")
    # Normal play collects a periodic census. Keep it out of the timing series.
    times = sorted(float(r["total_ms"]) for r in rows if int(r["census"]) == profile)
    if len(times) < (60 if profile else 58) or not all(math.isfinite(t) and t > 0 for t in times):
        raise ValueError(f"{path}: missing timings or unexpected census policy")
    # A faster pass may simply be running at a cheaper camera level.
    # Older captures lack both columns. Leave those fields blank.
    metadata["camera_budget_ms"] = metadata["camera_levels"] = ""
    if "camera_budget_ms" in rows[0] or "camera_level" in rows[0]:
        budgets = {int(r["camera_budget_ms"]) for r in rows}
        levels = sorted({int(r["camera_level"]) for r in rows if int(r["census"]) == profile})
        if len(budgets) != 1 or levels[0] < 0 or levels[-1] > 8:
            raise ValueError(f"{path}: inconsistent camera budget or invalid level")
        metadata["camera_budget_ms"] = budgets.pop()
        metadata["camera_levels"] = " ".join(map(str, levels))
    gi_modes = sorted({int(r["gi_mode"]) for r in rows})
    return dict(file=path.name, **metadata, gi_modes=" ".join(map(str, gi_modes)), census=profile, samples=len(times),
                p50_ms=median(times), p95_ms=times[math.ceil(0.95 * len(times))-1])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("helper", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("output", type=Path, help="new directory for the raw CSVs and summary")
    parser.add_argument("--frame", type=int, default=0, help="one-based frame number, zero selects the last")
    parser.add_argument("--base", type=int, default=95)
    parser.add_argument("--variants", type=int, nargs="+", default=[223, 351, 607, 8287])
    parser.add_argument("--resubmit", type=int, choices=(0, 1), default=1)
    parser.add_argument("--channels", nargs="+", default=[], help="optional linear outputs, e.g. beauty sun-specular")
    parser.add_argument("--samples", type=int, default=128)
    parser.add_argument("--label", default="", help="commit, adapter and driver for this run")
    args = parser.parse_args()
    helper, scene = args.helper.resolve(strict=True), args.scene.resolve(strict=True)
    if not 0 <= args.frame <= 600 or not 1 <= args.samples <= 600:
        parser.error("frame must be 0..600 and samples 1..600")
    masks = [args.base, *args.variants]
    if len(set(masks)) != len(masks) or any(m < 0 or m >= (1 << 32) or m & 32 for m in masks):
        parser.error("specify distinct interactive or diagnostic masks")
    if len(set(args.channels)) != len(args.channels) or any(
            not c.replace("-", "").isalnum() for c in args.channels):
        parser.error("specify distinct channel names")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    manifest = dict(helper=str(helper), sha256=hashlib.sha256(helper.read_bytes()).hexdigest(),
                    scene=str(scene), frame=args.frame, label=args.label, masks=masks, resubmit=args.resubmit)
    (output / "run.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    def run(command, name, *options):
        dest = output / name
        print(name, flush=True)
        subprocess.run([str(helper), "--scene-" + command, str(scene), str(dest), *map(str, options)],
                       cwd=helper.parent, check=True)
        if not dest.is_file() or not dest.stat().st_size:
            raise ValueError(f"missing helper output {dest}")
        return dest

    writer = None
    with (output / "summary.csv").open("x", encoding="utf-8", newline="") as stream:
        for variant in args.variants:
            for index, mask in enumerate((args.base, variant, args.base, variant, args.base, variant)):
                path = run("benchmark", f"v{variant}-{index}-{mask}.csv", 22, args.frame, 0, 0, args.resubmit, mask)
                result = measure(path, mask, args.frame, 0)
                if writer is None:
                    writer = csv.DictWriter(stream, fieldnames=result.keys())
                    writer.writeheader()
                writer.writerow(result)
                stream.flush()
        for mask in masks:
            path = run("benchmark", f"census-{mask}.csv", 22, args.frame, 0, 1, args.resubmit, mask)
            writer.writerow(measure(path, mask, args.frame, 1))

    for channel in args.channels:
        suffix = [] if channel == "beauty" else [channel]
        run("reference", f"reference-{channel}.pfm", args.samples, args.frame, *suffix)
        for mask in masks:
            run("replay", f"{mask}-{channel}.pfm", 22, args.frame, 8, "-", "-", mask, *suffix)


if __name__ == "__main__":
    main()
