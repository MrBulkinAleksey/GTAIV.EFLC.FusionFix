"""Run frozen PT or Hybrid comparisons with the native Windows helper. Keep every input and result local."""
import argparse
import csv
import hashlib
import json
import math
import struct
import subprocess
from contextlib import ExitStack
from dataclasses import dataclass
from pathlib import Path
from statistics import median

if __package__:
    from .dxr_audit import cache_report, queue_report, write
else:
    from dxr_audit import cache_report, queue_report, write


@dataclass(frozen=True)
class Sampling:
    mask: int
    domains: int = 7
    path_depth: int = 0
    rr_second: int = 0
    rr_third: int = 0
    study: int = 0

    def __str__(self):
        return self.mask_text() + (f"+{self.study}" if self.study else "")

    def mask_text(self):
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
    text, separator, suffix = text.partition("+")
    if separator and not (suffix.isascii() and suffix.isdecimal()):
        raise argparse.ArgumentTypeError("expected decimal study flags after +")
    parts = text.split(":")
    if len(parts) not in (1, 2, 3, 5) or not all(p.isascii() and p.isdecimal() for p in parts):
        raise argparse.ArgumentTypeError("expected MASK[:DOMAINS[:DEPTH[:RR2:RR3]]]")
    selection = Sampling(*map(int, parts), study=int(suffix or 0))
    flags = selection.study
    if (flags & ~1048575 or (flags & 524288 and not flags & 512) or
            (flags & (768 | 16384) and not selection.mask & (1 << 20)) or
            (flags & 32768 and not flags & 16384) or
            (flags & 16384 and (flags & 768 or selection.mask & ((1 << 16) | (3 << 27)))) or
            (flags & 512 and (selection.path_depth != 2 or flags & 256)) or
            (flags & 16 and not selection.mask & (1 << 26)) or
            (flags & 2 and not selection.mask & 4) or (flags & 6 and not selection.mask & 3)):
        raise argparse.ArgumentTypeError("invalid study flags or missing sampling prerequisite")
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
    for key in ("path_depth", "rr_second", "rr_third", "study"):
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


def stability_report(path, selection, frame, mode, budget, timings=()):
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
    if "log_variance" in rows[0]:
        variances = [float(row["log_variance"]) for row in rows]
        spikes = [int(row["spikes"]) for row in rows]
        if (any(not math.isfinite(v) or v < 0 for v in variances) or variances[0] or
                any(spikes[:16]) or any(s < 0 or s > expected for s in spikes)):
            raise ValueError(f"{path}: invalid running variance or spike count")
        result["log_variance"] = variances[-1]
        result["spikes_per_million"] = sum(spikes) * 1e6 / ((len(rows) - 16) * expected)
        # Readbacks stall the device. Join only independent uncensused timings.
        matching = [t["p50_ms"] for t in timings if not t["census"] and len(levels) == 1
                    and t["camera_levels"] == result["camera_levels"]
                    and all(t[k] == v for k, v in metadata.items() if k != "pixels")]
        ms = median(matching) if matching else None
        result.update(p50_ms=ms, variance_per_ms=variances[-1] / ms if ms else None,
                      variance_times_ms=variances[-1] * ms if ms else None)
    return result


def bracket_report(results, variant):
    """Use adjacent baselines to expose drift. Never normalize across quality changes."""
    for i in range(1, len(results)-1, 2):
        before, sample, after = results[i-1:i+2]
        same = all(before[k] == sample[k] == after[k] for k in
                   ("source", "mode", "width", "height", "camera_budget_ms", "camera_levels"))
        fixed = same and len(sample["camera_levels"].split()) == 1
        row = dict(variant=str(variant), file=sample["file"], before=before["file"], after=after["file"],
                   fixed_level=int(fixed), levels=sample["camera_levels"])
        for metric in ("p50_ms", "p95_ms"):
            base = (before[metric] + after[metric]) / 2
            row["base_" + metric] = base
            row["drift_" + metric] = after[metric] - before[metric]
            row["delta_" + metric] = sample[metric] - base if fixed else None
        yield row


def series_report(path, selection, frame, mode, budget, profile, trajectory):
    """Keep cold and moving samples separate from the steady benchmark."""
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = [r for r in csv.DictReader(stream) if r["stat"] == "sample"]
    if not rows or (not trajectory and len(rows) != 60):
        raise ValueError(f"{path}: incomplete series")
    if trajectory and frame and len(rows) != frame:
        raise ValueError(f"{path}: incomplete trajectory")
    results = []
    for i, row in enumerate(rows):
        metadata = camera_metadata([row], path, selection, i+1 if trajectory else frame, mode, budget,
                                   ("camera_level", "camera_budget_ms", "world_cache_bytes"))
        if profile and int(row["census"]) != 1:
            raise ValueError(f"{path}: missing census")
        if not trajectory and (int(row["frame"]) - int(rows[0]["frame"])) % (1 << 32) != i:
            raise ValueError(f"{path}: incorrect startup order")
        ms = float(row["total_ms"])
        if not math.isfinite(ms) or ms <= 0:
            raise ValueError(f"{path}: invalid timing")
        results.append(dict(file=path.name, selection=str(selection), **metadata, index=i, frame=row["frame"],
                            series="trajectory" if trajectory else "startup", profiling=profile,
                            census=row["census"], history=int(bool(int(row["gi_mode"]) & 4)), total_ms=ms,
                            **{k: row[k] for k in ("network_train", "network_reuse", "network_reset", "guide_trained",
                                                   "guide_sampled", "tail_accepted", "tail_tested") if k in row}))
    return results


def helper_pfm(stream):
    # Read the helper's exact RGB float format. Check length before allocating a row.
    if stream.readline(16) != b"PF\n":
        raise ValueError(f"{stream.name}: expected an RGB PFM")
    width, height = map(int, stream.readline(64).split())
    if width <= 0 or height <= 0 or stream.readline(16) != b"-1.0\n":
        raise ValueError(f"{stream.name}: invalid dimensions or scale")
    start = stream.tell()
    if stream.seek(0, 2) != start + width * height * 12:
        raise ValueError(f"{stream.name}: unexpected PFM payload length")
    return width, height, start


def energy_report(reference, image, region=None, previous=None):
    """Compare linear RGB. Optionally compare residuals at the same pixels one frame apart."""
    with ExitStack() as stack:
        paths = (reference, image) if previous is None else (reference, image, *previous)
        streams = [stack.enter_context(path.open("rb")) for path in paths]
        headers = [helper_pfm(stream) for stream in streams]
        width, height, _ = headers[0]
        if any(header[:2] != (width, height) for header in headers):
            raise ValueError(f"{image}: reference dimensions differ")
        x, y, w, h = region if region is not None else (0, 0, width, height)
        if min(x, y) < 0 or min(w, h) <= 0 or x+w > width or y+h > height:
            raise ValueError(f"{image}: region outside image")
        row = struct.Struct(f"<{3*w}f")
        rgb, target = [0.0]*3, [0.0]*3
        squared = peak = change = prior_squared = product = 0.0
        for line in range(height-y-h, height-y):
            offset = (line*width + x)*12
            rows = []
            for stream, (_, _, start) in zip(streams, headers):
                stream.seek(start + offset)
                rows.append(row.unpack(stream.read(row.size)))
            baseline, values = rows[:2]
            for i in range(3):
                rgb[i] += math.fsum(values[i::3])
                target[i] += math.fsum(baseline[i::3])
            errors = [a-b for a, b in zip(values, baseline)]
            squared += math.fsum(e*e for e in errors)
            peak = max(peak, max(map(abs, errors)))
            if previous is not None:
                prior = [a-b for a, b in zip(rows[3], rows[2])]
                change += math.fsum((a-b)**2 for a, b in zip(errors, prior))
                prior_squared += math.fsum(e*e for e in prior)
                product += math.fsum(a*b for a, b in zip(errors, prior))
        if not all(map(math.isfinite, (squared, change, prior_squared, product))):
            raise ValueError(f"{image}: non-finite RGB input")
        pixels = w*h
        result = dict(file=image.name, reference=reference.name, x=x, y=y, width=w, height=h,
                      rgb_rmse=math.sqrt(squared / (3*pixels)), max_abs_error=peak)
        if previous is not None:
            result["residual_change_rmse"] = math.sqrt(change / (3*pixels))
            if squared and prior_squared:
                result["residual_cosine"] = product / math.sqrt(squared * prior_squared)
        for key, actual, expected in zip("rgb", rgb, target):
            result["mean_" + key] = actual / pixels
            result["reference_" + key] = expected / pixels
            result["delta_" + key] = (actual - expected) / pixels
            # Differences in channel shares isolate tint from overall exposure.
            if sum(rgb) > 0 and sum(target) > 0:
                result["share_delta_" + key] = actual / sum(rgb) - expected / sum(target)
        return result


def motion_report(records, directory, references, region=None):
    previous = None
    size = None
    for row in records:
        source = row["source"]
        current = (row["width"], row["height"])
        if not row["history"] or size != current:
            previous = None
        image = directory / f"{source}.pfm"
        reference = references[source]
        with image.open("rb") as stream:
            if helper_pfm(stream)[:2] != current:
                raise ValueError(f"{image}: wrong camera dimensions")
        result = energy_report(reference, image, region, previous)
        yield dict(source=source, frame=row["frame"], selection=row["selection"], history=row["history"],
                   camera_level=row["camera_level"], camera_budget_ms=row["camera_budget_ms"],
                   **result)
        previous = reference, image
        size = current


def emitter_comparison(references, region=None):
    """Compare two averages with the same lobe sequence and camera."""
    if "emitter-mis" not in references or "emitter-cosine" not in references:
        return []
    report = energy_report(references["emitter-cosine"], references["emitter-mis"], region)
    # A rare source may have no cosine hits. Do not report a ratio then.
    baseline = sum(report["reference_" + c] for c in "rgb")
    if baseline > 0:
        report["rgb_sum_ratio"] = sum(report["mean_" + c] for c in "rgb") / baseline
    return [report]


def file_hash(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("helper", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("output", type=Path, help="new directory for the raw CSVs and summary")
    parser.add_argument("--frame", type=int, default=0, help="one-based frame number, zero selects the last")
    parser.add_argument("--mode", type=int, choices=(21, 22), default=22)
    parser.add_argument("--budget", type=int, help="override timing, stability and replay GPU target in ms, zero disables")
    parser.add_argument("--startup", action="store_true", help="capture the first 60 frozen frames separately")
    parser.add_argument("--trajectory", action="store_true", help="capture every recorded camera through --frame")
    parser.add_argument("--motion", type=int, default=0, help="compare the last 2..32 moving frames with PT references")
    parser.add_argument("--converged", action="store_true", help="use warmed frozen images for linear comparisons")
    parser.add_argument("--stability", action="store_true", help="add an untimed 128-frame luminance study")
    parser.add_argument("--base", type=parse_sampling, default=Sampling(95))
    parser.add_argument("--variants", type=parse_sampling, nargs="+", metavar="MASK[:DOMAINS[:DEPTH[:RR2:RR3]]][+STUDY]",
                        default=[Sampling(m) for m in (223, 351, 607, 8287)])
    parser.add_argument("--resubmit", type=int, choices=(0, 1), default=1)
    parser.add_argument("--channels", nargs="+", default=[], help="optional linear outputs, e.g. beauty sun-specular")
    parser.add_argument("--region", type=int, nargs=4, metavar=("X", "Y", "WIDTH", "HEIGHT"),
                        help="measure linear RGB in a rectangle, origin at the top left")
    parser.add_argument("--samples", type=int, default=128)
    parser.add_argument("--label", default="", help="commit, adapter and driver for this run")
    args = parser.parse_args()
    helper, scene = args.helper.resolve(strict=True), args.scene.resolve(strict=True)
    if not 0 <= args.frame <= 600 or not 1 <= args.samples <= 600:
        parser.error("frame must be 0..600 and samples 1..600")
    masks = [args.base, *args.variants]
    if args.budget is not None and not 0 <= args.budget <= 100:
        parser.error("camera budget must be 0..100")
    if args.motion and (args.budget is None or not 2 <= args.motion <= min(32, args.frame or 600)):
        parser.error("--motion requires --budget and 2..32 available frames")
    if args.converged and not args.resubmit:
        parser.error("--converged requires the same resubmission policy as the benchmark")
    if args.mode == 21 and any(m.path_depth or m.rr_second or m.rr_third for m in masks):
        parser.error("depth and roulette settings require PT")
    if args.mode == 21 and any(c != "beauty" for c in args.channels):
        parser.error("Hybrid exports support only beauty")
    if len(set(masks)) != len(masks):
        parser.error("specify distinct interactive or diagnostic masks")
    if args.region and (not (args.channels or args.motion) or min(args.region[:2]) < 0 or min(args.region[2:]) <= 0):
        parser.error("--region requires --channels or --motion, nonnegative coordinates and positive size")
    if len(set(args.channels)) != len(args.channels) or any(
            not c.replace("-", "").isalnum() for c in args.channels):
        parser.error("specify distinct channel names")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    manifest = dict(helper=str(helper), sha256=file_hash(helper), scene_sha256=file_hash(scene),
                    channels=args.channels, samples=args.samples, region=args.region,
                    scene=str(scene), frame=args.frame, label=args.label, resubmit=args.resubmit,
                    masks=[m.mask if m == Sampling(m.mask) else str(m) for m in masks], mode=args.mode,
                    budget=args.budget, stability=args.stability, startup=args.startup,
                    trajectory=args.trajectory, converged=args.converged, motion=args.motion)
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

    paths, timings, census, queues, pairs = [], [], [], [], []
    writer = None
    with (output / "summary.csv").open("x", encoding="utf-8", newline="") as stream:
        for variant in args.variants:
            for index, mask in enumerate((args.base, variant, args.base, variant, args.base, variant, args.base)):
                path = capture("benchmark", f"v{variant.tag}-{index}-{mask.tag}.csv", mask, 0)
                result = measure(path, mask, args.frame, 0, args.mode, args.budget)
                timings.append(result)
                if writer is None:
                    writer = csv.DictWriter(stream, fieldnames=result.keys())
                    writer.writeheader()
                writer.writerow(result)
                stream.flush()
            pairs.extend(bracket_report(timings[-7:], variant))
        for mask in masks:
            path = capture("benchmark", f"census-{mask.tag}.csv", mask, 1)
            writer.writerow(measure(path, mask, args.frame, 1, args.mode, args.budget))
            samples = read_samples(path)
            queues.extend({"file": path.name, **q} for q in queue_report(samples, {}))
            for group in cache_report(samples):
                census.append({"file": path.name, **group})
                if args.mode == 22 and "pt_trace_one" in group:
                    keys = ("sampling", "sampling_domains", "path_depth", "rr_second", "rr_third", "study", "camera_level",
                            "camera_budget_ms", "frames", "split_mask", "bounce_p50_ms", "bounce_p95_ms")
                    paths.append({"file": path.name, **{k: v for k, v in group.items()
                                                       if k.startswith("pt_") or k in keys}})
    write(output / "paths.csv", paths)
    write(output / "census.csv", census)
    write(output / "queues.csv", queues)
    write(output / "pairs.csv", pairs)

    if args.stability:
        with (output / "stability.csv").open("x", encoding="utf-8", newline="") as stream:
            for index, mask in enumerate(masks):
                path = capture("stability", f"stability-{mask.tag}.csv", mask, 0)
                result = stability_report(path, mask, args.frame, args.mode, args.budget, timings)
                if not index:
                    writer = csv.DictWriter(stream, fieldnames=result.keys())
                    writer.writeheader()
                writer.writerow(result)
                stream.flush()

    series = []
    for command, enabled in (("startup", args.startup), ("trajectory", args.trajectory)):
        if enabled:
            for mask in masks:
                for profile in (0, 1):
                    path = capture(command, f"{command}-{mask.tag}-{profile}.csv", mask, profile)
                    series.extend(series_report(path, mask, args.frame, args.mode, args.budget, profile,
                                                command == "trajectory"))
    write(output / "series.csv", series)

    energy = []
    references = {}
    for channel in args.channels:
        suffix = [] if channel == "beauty" else [channel]
        reference = run("reference", f"reference-{channel}.pfm", args.samples, args.frame, *suffix)
        references[channel] = reference
        if args.budget is not None:
            suffix = [channel, args.budget]
        for mask in masks:
            image = run("converged" if args.converged else "replay", f"{mask.tag}-{channel}.pfm",
                        args.mode, args.frame, 0 if args.converged else 8, "-", "-", mask, *suffix)
            energy.append(dict(channel=channel, selection=str(mask), **energy_report(reference, image, args.region)))
    write(output / "energy.csv", energy)
    write(output / "emitter-reference.csv", emitter_comparison(references, args.region))

    if args.motion:
        sequence_refs, motion = {}, []
        for mask in masks:
            path = run("trajectory", f"motion-{mask.tag}.csv", args.mode, args.frame, 0, 0, args.resubmit,
                       mask, args.budget, args.motion)
            records = series_report(path, mask, args.frame, args.mode, args.budget, 0, True)[-args.motion:]
            if len(records) != args.motion:
                raise ValueError(f"{path}: missing motion frames")
            sources = [r["source"] for r in records]
            if not sequence_refs:
                for source in sources:
                    if source == sources[-1] and "beauty" in references:
                        sequence_refs[source] = references["beauty"]
                    else:
                        sequence_refs[source] = run("reference", f"motion-ref-{source}.pfm", args.samples, source)
            elif list(sequence_refs) != sources:
                raise ValueError(f"{path}: mismatched motion frames")
            motion.extend(motion_report(records, path.with_suffix(".frames"), sequence_refs, args.region))
        write(output / "motion.csv", motion)


if __name__ == "__main__":
    main()
