"""Join one FusionFix game/helper log pair, or compare repeated scene benchmarks."""
import argparse
import csv
import math
import re
from collections import defaultdict
from pathlib import Path
from statistics import median

PAIR = re.compile(r"\b([a-z][a-z0-9_]*)=(-?[0-9]+(?:\.[0-9]+)?)\b")
KEYS = ("game_id", "helper_id", "present_id", "ready_id", "copy_id", "gpu_id",
        "build_frame", "build_gpu_frame", "group_frame", "lod_frame", "light_frame", "pane_frame", "frame")


def write(path, rows):
    if not rows:
        return
    with path.open("x", encoding="utf-8", newline="") as out:
        writer = csv.DictWriter(out, list(dict.fromkeys(k for row in rows for k in row)))
        writer.writeheader()
        writer.writerows(rows)


def read_logs(paths):
    data = defaultdict(dict)
    for path in paths:
        with path.open(encoding="utf-8-sig", errors="replace") as stream:
            for line in stream:
                match = re.search(r"\b(?:DX12|DXVK|D3D9) (\w+)=", line)
                if not match or match[1] not in KEYS:
                    continue
                tag = match[1]
                row = {k: float(v) if "." in v else int(v) for k, v in PAIR.findall(line)}
                if tag not in row:
                    continue
                key = row.pop(tag)
                if tag.endswith("frame"):
                    if "epoch" not in row:
                        continue
                    key = (row["epoch"], key)
                    if tag == "light_frame":
                        key += (row["id"],)
                    elif tag not in ("frame", "pane_frame"):
                        key += (row["serial"],)
                elif tag == "copy_id":
                    key = (key, row["direction"])
                if key in data[tag]:
                    raise ValueError(f"duplicate {tag} {key} in {path}, use one recording per log pair")
                data[tag][key] = row
    return data


def gpu(row, prefix, sample, origin, hz):
    if not sample:
        return
    row.update({prefix + k: v for k, v in sample.items()})
    if not sample.get("qpc_ref"):
        return
    if "mask" in sample:
        scale = sample["tick_ns"] / 1e6
    elif "gpu_hz" in sample:
        scale = 1000 / sample["gpu_hz"]
    else:
        scale = 1 / sample["ticks_ms"]
    for k in ("start_tick", "blas_tick", "end_tick", "wait_tick"):
        if not sample.get(k):
            continue
        dt = sample[k] - sample["gpu_ref"]
        if "mask" in sample:
            period = sample["mask"] + 1
            dt = (dt + period // 2) % period - period // 2
        row[prefix + k[:-5] + "_ms"] = round((sample["qpc_ref"] - origin) * 1000 / hz + dt * scale, 6)


def join(data):
    for exchange, helper in sorted(data["helper_id"].items()):
        scene = helper["epoch"], helper["frame"]
        build = scene + (helper["serial"],)
        game = data["game_id"].get(exchange, {})
        if game and any(game[k] != helper[k] for k in ("input", "output")):
            raise ValueError(f"fence mismatch for exchange {exchange}")
        row = dict(exchange=exchange, **helper)
        row.update(data["frame"].get(scene, {}))
        for tag in ("build_frame", "group_frame"):
            row.update(data[tag].get(build, {}))
        row.update({"lod_" + k: v for k, v in data["lod_frame"].get(build, {}).items()
                    if k not in ("epoch", "serial")})
        row.update(data["ready_id"].get(exchange, {}))
        row.update(data["present_id"].get(exchange, {}))
        if game:
            row.update({"game_" + k: v for k, v in game.items()})
            hz, origin = game["hz"], game["begin"]
            for prefix, sample in (("vk_in_", data["copy_id"].get((exchange, 0))),
                                   ("vk_out_", data["copy_id"].get((exchange, 1))),
                                   ("dx_", data["gpu_id"].get(exchange)),
                                   ("build_", data["build_gpu_frame"].get(build))):
                gpu(row, prefix, sample, origin, hz)
            for name, a, b in (("flush", "game_flush_begin", "game_flush_end"),
                               ("publish", "game_publish_begin", "game_publish_end"),
                               ("slot", "begin_slot", "acquired"),
                               ("record", "acquired", "submitting"),
                               ("present", "present_begin", "present_end"),
                               ("cpu_to_present", "game_begin", "present_end")):
                if row.get(a) and row.get(b):
                    row[name + "_ms"] = round((row[b] - row[a]) * 1000 / hz, 6)
        yield row


def summarize(rows, columns):
    for col in columns:
        values = sorted(float(row[col]) for row in rows if row.get(col) not in (None, ""))
        if values:
            print(f"{col:32s} n={len(values):5d} p50={median(values):9.3f} "
                  f"p95={values[math.ceil(0.95 * len(values))-1]:9.3f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--out", type=Path, help="new directory for joined CSV files")
    parser.add_argument("--benchmarks", action="store_true", help="read replay CSV files instead of logs")
    args = parser.parse_args()
    if args.benchmarks:
        for path in args.files:
            with path.open(encoding="utf-8-sig", newline="") as stream:
                rows = [r for r in csv.DictReader(stream) if r["stat"] == "sample"]
            if not rows:
                parser.error(f"no samples in {path}")
            print(path, "mode", rows[0]["mode"], "mask", rows[0]["disable"])
            for flag in ("0", "1"):
                batch = [r for r in rows if r["census"] == flag]
                if not batch:
                    continue
                print("census", flag)
                for r in batch:
                    r["lighting_ms"] = sum(float(r[k + "_ms"]) for k in
                                           ("shadow_maps", "direct", "diffuse_or_unified", "glossy", "second", "third"))
                summarize(batch, ("total_ms", "lighting_ms", "join_ms", "probes_ms", "film_ms"))
        return
    if not args.out:
        parser.error("--out is required with logs")
    data = read_logs(args.files)
    rows = list(join(data))
    if not rows:
        parser.error("no DX12 helper_id records in input")
    lights = []
    for key, values in data["light_frame"].items():
        lamp = dict(frame=key[1], **values)
        source = data["pane_frame"].get(key[:2])
        if source:
            lamp["candidate"] = int(bool(source[f"mask{key[2] // 32}"] & (1 << (key[2] % 32))))
            lamp["relative_z"] = round(lamp["z"] - source["eye_z"], 3)
        lights.append(lamp)
    args.out.mkdir(parents=True, exist_ok=False)
    write(args.out / "frames.csv", rows)
    write(args.out / "lights.csv", lights)
    print("helper frames", len(rows), "matched game", sum("game_hz" in r for r in rows),
          "matched camera", sum("gpu_ms" in r for r in rows))
    for mode in sorted({r["mode"] for r in rows if "mode" in r}):
        print("mode", mode)
        summarize([r for r in rows if r.get("mode") == mode],
                  ("cpu_to_present_ms", "present_ms", "flush_ms", "publish_ms", "build_ms",
                   "slot_ms", "vk_in_copy_ms", "dx_wait_span_ms", "gpu_ms", "dx_evaluate_ms",
                   "vk_out_copy_ms", "join_ms", "probes_ms", "direct_ms", "geometry_changes"))
        high = [r for r in lights if r["mode"] == mode and r.get("candidate")
                and r["relative_z"] - r["radius"] > 12]
        if high:
            print("high outdoor fill candidates", len(high), "without lit samples", sum(not r["lit"] for r in high),
                  "shadow queries", sum(r["queries"] for r in high))
        windows = [r for r in lights if r["mode"] == mode and r["flags"] & 32]
        print("window observations", len(windows), "without lit samples", sum(not r["lit"] for r in windows),
              "shadow queries", sum(r["queries"] for r in windows))


if __name__ == "__main__":
    main()
