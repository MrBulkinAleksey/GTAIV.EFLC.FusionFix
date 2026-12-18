"""Run frozen PT or Hybrid comparisons with the native Windows helper. Keep every input and result local."""
import argparse
import csv
import hashlib
import json
import math
import subprocess
from dataclasses import dataclass
from pathlib import Path
from statistics import median

if __package__:
    from .dxr_audit import cache_report, write
else:
    from dxr_audit import cache_report, write


@dataclass(frozen=True)
class Sampling:
    mask: int
    domains: int = 7
    path_depth: int = 0
    rr_second: int = 0
    rr_third: int = 0

    def __str__(self):
        if self.rr_second or self.rr_third:
            return f"{self.mask}:{self.domains}:{self.path_depth}:{self.rr_second}:{self.rr_third}"
        if self.path_depth:
            return f"{self.mask}:{self.domains}:{self.path_depth}"
        return str(self.mask) if self.domains == 7 else f"{self.mask}:{self.domains}"

    @property
    def tag(self):
        # Windows filenames cannot contain the command-line separator.
        return str(self).replace(":", "-d")


def parse_sampling(text):
    parts = text.split(":")
    if len(parts) not in (1, 2, 3, 5) or not all(p.isascii() and p.isdecimal() for p in parts):
        raise argparse.ArgumentTypeError("expected MASK[:DOMAINS[:DEPTH[:RR2:RR3]]]")
    selection = Sampling(*map(int, parts))
    if selection.mask >= (1 << 32) or selection.mask & 32 or selection.domains > 255:
        raise argparse.ArgumentTypeError("invalid interactive sampling mask or domain bits")
    depth, second, third = selection.path_depth, selection.rr_second, selection.rr_third
    if depth > 3 or (second and (depth == 1 or not selection.mask & 64 or not 25 <= second <= 100)) or (
            third and (depth in (1, 2) or not (10 <= third <= 90 or third == 100))):
        raise argparse.ArgumentTypeError("invalid or unreachable PT depth or roulette setting")
    return selection


def read_samples(path, stability=False):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if not reader.fieldnames or len(set(reader.fieldnames)) != len(reader.fieldnames):
            raise ValueError(f"{path}: missing or duplicate CSV fields")
        rows = [r for r in reader if stability or r["stat"] == "sample"]
    count = 128 if stability else 60
    if len(rows) != count or any(None in r or None in r.values() for r in rows):
        raise ValueError(f"{path}: expected {count} complete camera samples")
    return rows


def camera_metadata(rows, path, selection, frame, mode, budget, extra=()):
    metadata = {}
    for key in ("source", "mode", "width", "height", "sampling", *extra):
        values = {int(r[key]) for r in rows}
        if len(values) != 1:
            raise ValueError(f"{path}: {key} changed during measurement")
        metadata[key] = values.pop()
    if metadata["mode"] != mode or metadata["sampling"] != selection.mask or (frame and metadata["source"] != frame):
        raise ValueError(f"{path}: unexpected mode, frame or sampling mask")
    if any(int(r.get("sampling_domains", 7)) != selection.domains for r in rows):
        raise ValueError(f"{path}: unexpected sampling domains")
    metadata["sampling_domains"] = selection.domains
    for key in ("path_depth", "rr_second", "rr_third"):
        if any(int(r.get(key, 0)) != getattr(selection, key) for r in rows):
            raise ValueError(f"{path}: unexpected {key}")
        metadata[key] = getattr(selection, key)
    if budget is not None and any(int(r.get("camera_budget_ms", -1)) != budget for r in rows):
        raise ValueError(f"{path}: unexpected camera budget")
    return metadata


def measure(path, selection, frame, profile, mode=22, budget=None):
    rows = read_samples(path)
    metadata = camera_metadata(rows, path, selection, frame, mode, budget,
                               ("capacity_width", "capacity_height", "disable", "perf", "split_mask",
                                "hit_batches", "film_queue", "film_slots"))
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


def stability_report(path, selection, frame, mode, budget):
    rows = read_samples(path, stability=True)
    metadata = camera_metadata(rows, path, selection, frame, mode, budget, ("camera_budget_ms", "pixels"))
    expected = ((metadata["width"] + 3) // 4) * ((metadata["height"] + 3) // 4)
    if not expected or metadata["pixels"] != expected:
        raise ValueError(f"{path}: invalid sample grid")
    levels = sorted({int(row["camera_level"]) for row in rows})
    if levels[0] < 0 or levels[-1] > 8:
        raise ValueError(f"{path}: invalid camera level")
    first = int(rows[0]["frame"])
    if any(int(row["frame"]) != (first + i) % (1 << 32) for i, row in enumerate(rows)):
        raise ValueError(f"{path}: incomplete temporal sequence")
    result = dict(file=path.name, **metadata, camera_levels=" ".join(map(str, levels)), first_frame=first)
    for lag in (0, 1, 4, 8, 64):
        key = f"log_rms_{lag}" if lag else "mean_luma"
        if any(row[key] for row in rows[:lag]):
            raise ValueError(f"{path}: premature {key} observation")
        values = sorted(float(row[key]) for row in rows[lag:])
        if not all(math.isfinite(v) and v >= 0 for v in values):
            raise ValueError(f"{path}: invalid {key}")
        if lag:
            result[key] = math.sqrt(math.fsum(v * v for v in values) / len(values))
            result[key + "_p95"] = values[math.ceil(0.95 * len(values))-1]
        else:
            result[key] = math.fsum(values) / len(values)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("helper", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("output", type=Path, help="new directory for the raw CSVs and summary")
    parser.add_argument("--frame", type=int, default=0, help="one-based frame number, zero selects the last")
    parser.add_argument("--mode", type=int, choices=(21, 22), default=22)
    parser.add_argument("--budget", type=int, help="override timing and stability GPU target in ms, zero disables")
    parser.add_argument("--stability", action="store_true", help="add an untimed 128-frame luminance study")
    parser.add_argument("--base", type=parse_sampling, default=Sampling(95))
    parser.add_argument("--variants", type=parse_sampling, nargs="+", metavar="MASK[:DOMAINS[:DEPTH[:RR2:RR3]]]",
                        default=[Sampling(m) for m in (223, 351, 607, 8287)])
    parser.add_argument("--resubmit", type=int, choices=(0, 1), default=1)
    parser.add_argument("--channels", nargs="+", default=[], help="optional linear outputs, e.g. beauty sun-specular")
    parser.add_argument("--samples", type=int, default=128)
    parser.add_argument("--label", default="", help="commit, adapter and driver for this run")
    args = parser.parse_args()
    helper, scene = args.helper.resolve(strict=True), args.scene.resolve(strict=True)
    if not 0 <= args.frame <= 600 or not 1 <= args.samples <= 600:
        parser.error("frame must be 0..600 and samples 1..600")
    masks = [args.base, *args.variants]
    if args.budget is not None and not 0 <= args.budget <= 100:
        parser.error("camera budget must be 0..100")
    if args.mode == 21 and any(m.path_depth or m.rr_second or m.rr_third for m in masks):
        parser.error("depth and roulette settings require PT")
    if args.mode == 21 and any(c != "beauty" for c in args.channels):
        parser.error("Hybrid exports support only beauty")
    if len(set(masks)) != len(masks):
        parser.error("specify distinct interactive or diagnostic masks")
    if len(set(args.channels)) != len(args.channels) or any(
            not c.replace("-", "").isalnum() for c in args.channels):
        parser.error("specify distinct channel names")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    manifest = dict(helper=str(helper), sha256=hashlib.sha256(helper.read_bytes()).hexdigest(),
                    scene=str(scene), frame=args.frame, label=args.label, resubmit=args.resubmit,
                    masks=[m.mask if m == Sampling(m.mask) else str(m) for m in masks], mode=args.mode,
                    budget=args.budget, stability=args.stability)
    (output / "run.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    def run(command, name, *options):
        dest = output / name
        print(name, flush=True)
        subprocess.run([str(helper), "--scene-" + command, str(scene), str(dest), *map(str, options)],
                       cwd=helper.parent, check=True)
        if not dest.is_file() or not dest.stat().st_size:
            raise ValueError(f"missing helper output {dest}")
        return dest

    def capture(command, name, selection, profile):
        budget = [] if args.budget is None else [args.budget]
        return run(command, name, args.mode, args.frame, 0, profile, args.resubmit, selection, *budget)

    paths = []
    writer = None
    with (output / "summary.csv").open("x", encoding="utf-8", newline="") as stream:
        for variant in args.variants:
            for index, mask in enumerate((args.base, variant, args.base, variant, args.base, variant)):
                path = capture("benchmark", f"v{variant.tag}-{index}-{mask.tag}.csv", mask, 0)
                result = measure(path, mask, args.frame, 0, args.mode, args.budget)
                if writer is None:
                    writer = csv.DictWriter(stream, fieldnames=result.keys())
                    writer.writeheader()
                writer.writerow(result)
                stream.flush()
        for mask in masks:
            path = capture("benchmark", f"census-{mask.tag}.csv", mask, 1)
            writer.writerow(measure(path, mask, args.frame, 1, args.mode, args.budget))
            if args.mode == 22:
                for group in cache_report(read_samples(path)):
                    if "pt_trace_one" in group:
                        keys = ("sampling", "sampling_domains", "path_depth", "rr_second", "rr_third", "camera_level",
                                "camera_budget_ms", "frames", "split_mask", "bounce_p50_ms", "bounce_p95_ms")
                        paths.append({"file": path.name, **{k: v for k, v in group.items()
                                                           if k.startswith("pt_") or k in keys}})
    write(output / "paths.csv", paths)

    if args.stability:
        with (output / "stability.csv").open("x", encoding="utf-8", newline="") as stream:
            for index, mask in enumerate(masks):
                path = capture("stability", f"stability-{mask.tag}.csv", mask, 0)
                result = stability_report(path, mask, args.frame, args.mode, args.budget)
                if not index:
                    writer = csv.DictWriter(stream, fieldnames=result.keys())
                    writer.writeheader()
                writer.writerow(result)
                stream.flush()

    for channel in args.channels:
        suffix = [] if channel == "beauty" else [channel]
        run("reference", f"reference-{channel}.pfm", args.samples, args.frame, *suffix)
        for mask in masks:
            run("replay", f"{mask.tag}-{channel}.pfm", args.mode, args.frame, 8, "-", "-", mask, *suffix)


if __name__ == "__main__":
    main()
