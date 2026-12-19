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


# Timings for these child dispatches are included in the parent stage.
# Never add them to the frame total. Hardware CSInvocations includes padding.
QUEUES = (
    (1, "TraceSolarQueue", "ShadeQueuedSun", "sun_threads", ("sun_queue",), "sun_queue_ms", "direct_ms"),
    (2, "IntersectSecond", "ShadeSecond", "second_threads", ("second_surface", "second_miss"),
     "second_intersect_ms", "second_ms"),
    (4, "IntersectRasterFilm", "ResolveRasterFilm", "film_threads", ("film_surface", "film_water", "film_sky"),
     "film_intersect_ms", "film_ms"),
    (8, "IntersectFirstDiffuse", "ShadeFirstDiffuse", "first_diffuse_threads",
     ("first_diffuse_hit", "first_diffuse_miss"), "first_diffuse_intersect_ms", "diffuse_or_unified_ms"),
    (16, "IntersectFirstGlossy", "ShadeFirstGlossy", "first_glossy_threads",
     ("first_glossy_hit", "first_glossy_miss"), "first_glossy_intersect_ms", "glossy_ms"),
)


def read_registers(path):
    if not path:
        return {}
    result = {}
    with path.open(encoding="utf-8-sig", newline="") as stream:
        for record in csv.DictReader(stream):
            name = record["pipeline"].strip()
            source = record["source"].strip()
            if not name or not source or name in result:
                raise ValueError(f"{path}: expected one named row per pipeline with a capture source")
            values = {"source": source}
            for key in ("vgpr", "sgpr", "scratch_bytes", "occupancy_pct"):
                if not record.get(key):
                    continue
                value = float(record[key])
                if not math.isfinite(value) or value < 0 or (key == "occupancy_pct" and value > 100):
                    raise ValueError(f"{path}: invalid {key} for {name}")
                values[key] = value
            result[name] = values
    return result


def shadow_work(batch, result):
    """Report refresh cost per served map lookup, including zero-cost reuse frames."""
    for group in ("static_lamp", "moving_light", "window_light", "other_light"):
        fields = [group + "_" + suffix for suffix in
                  ("mapped", "queries", "blocked", "lit", "refreshes", "timed", "refresh_ns")]
        if not all(row.get(field) not in ("", None) for row in batch for field in fields):
            continue
        totals = {field: sum(int(row[field]) for row in batch) for field in fields}
        result.update(totals)
        mapped = totals[group + "_mapped"]
        if mapped and totals[group + "_timed"] == totals[group + "_refreshes"]:
            result[group + "_ns_per_map"] = round(totals[group + "_refresh_ns"] / mapped, 3)

    phases = [f"sun_c{i}_{kind}_ms" for kind in ("static", "moving") for i in range(5)]
    if result.get("sun_served") and all(r.get(k) not in ("", None) for r in batch for k in phases):
        ms = sum(float(r[k]) for r in batch for k in phases)
        result["sun_refresh_ms"] = round(ms, 6)
        result["sun_ns_per_map"] = round(ms * 1e6 / result["sun_served"], 3)
    for count, total in (("lamp_hint_hit", "lamp_hint_test"), ("lamp_retry", "lamp_pair"),
                         ("mesh_nee_lit", "mesh_nee_trace"), ("area_lit", "area_trace"), ("di_accepted", "di_taps"),
                         ("gi_failed", "gi_trace"), ("tail_visible", "tail_tested"),
                         ("tail_accepted", "tail_tested"), ("glossy_tail_hit", "glossy_tail_test"), ("guide_sampled", "guide_observed"),
                         ("network_reuse", "network_probe")):
        if result.get(total) and count in result:
            result[count + "_pct"] = round(100 * result[count] / result[total], 2)


def endpoint_work(batch, result):
    """Count accepted endpoint estimates separately from hits requiring fresh lighting."""
    if "world_hits" in result and "refresh" in result:
        result["world_saved"] = result["world_hits"] - result["refresh"]
    for count, total in (("world_hits", "eligible"), ("world_saved", "eligible"),
                         ("screen_hits", "screen_attempt"), ("endpoint_probe_hit", "endpoint_probe")):
        if result.get(total) and count in result:
            result[count + "_pct"] = round(100 * result[count] / result[total], 2)

    # These are inclusive pass times on census frames. The world cache is
    # queried inside the bounce passes and has no separate timestamp pair.
    for name, fields in (("bounce", ("diffuse_or_unified_ms", "glossy_ms", "second_ms", "third_ms")),
                         ("probes", ("probes_ms",)), ("async_probes", ("async_probes_ms",))):
        if all(r.get(k) not in ("", None) for r in batch for k in fields):
            values = sorted(sum(float(r[k]) for k in fields) for r in batch)
            result[name + "_p50_ms"] = round(median(values), 6)
            result[name + "_p95_ms"] = round(values[math.ceil(0.95 * len(values))-1], 6)


PT_TRACES = ("pt_trace_one", "pt_trace_two", "pt_trace_three")
PT_ENDS = tuple("pt_end_" + reason for reason in
                ("cover", "miss", "water", "ticker", "cache", "depth", "angle", "weight", "face", "packing", "signal"))
PT_WEIGHTS = ("pt_weak_weight", "pt_high_weight", "pt_clipped")
PT_ROULETTE = ("pt_diffuse_eligible", "pt_diffuse_skipped", "pt_third_eligible", "pt_third_skipped")


def path_work(batch, result):
    """Compare actual continuation rays with roulette decisions on census frames."""
    if str(result.get("mode")) != "22":
        return
    for metric in PT_TRACES + PT_ENDS + PT_WEIGHTS + PT_ROULETTE:
        if all(r.get(metric) not in ("", None) for r in batch):
            result[metric] = sum(int(r[metric]) for r in batch)
    for stage in ("diffuse", "third"):
        eligible = result.get(f"pt_{stage}_eligible")
        skipped = result.get(f"pt_{stage}_skipped")
        if eligible and skipped is not None:
            result[f"pt_{stage}_survival_pct"] = round(100 * (eligible - skipped) / eligible, 2)
    if not all(k in result for k in PT_TRACES):
        return
    first, second, third = (result[k] for k in PT_TRACES)
    total = first + second + third
    if first:
        result["pt_mean_segments"] = round(total / first, 4)
        result["pt_reach_two_pct"] = round(100 * second / first, 2)
        result["pt_reach_three_pct"] = round(100 * third / first, 2)
        for key in PT_WEIGHTS:
            if key in result:
                result[key + "_pct"] = round(100 * result[key] / total, 4)
    exits = PT_ENDS + ("pt_diffuse_skipped", "pt_third_skipped")
    if all(k in result for k in exits):
        result["pt_exit_delta"] = first - sum(result[k] for k in exits)

    # Inline transport includes every segment in one pass. Only wavefront
    # timestamps isolate the cost of each queue, including its launch cost.
    if not all(int(r.get("gi_mode", r.get("gi", 0)) or 0) & (1 << 24) for r in batch):
        return
    for key, fields in zip(PT_TRACES, (("diffuse_or_unified_ms", "glossy_ms"), ("second_ms",), ("third_ms",))):
        if result[key] and all(r.get(k) not in ("", None) for r in batch for k in fields):
            ms = math.fsum(float(r[k]) for r in batch for k in fields)
            if ms > 0:
                result[key + "_ns"] = round(ms * 1e6 / result[key], 3)


def cache_report(rows):
    """Keep write contention separate from acceptance on the following frame."""
    columns = ("mode", "width", "height", "path_depth", "rr_second", "rr_third", "study", "capacity_width", "capacity_height", "disable", "perf",
               "sampling", "sampling_domains", "split_mask", "hit_batches", "film_queue", "film_slots", "world_cache_bytes",
               "camera_budget_ms", "camera_level")
    groups = defaultdict(list)
    for row in rows:
        if row.get("film_slots") in ("", None) or str(row.get("census", 1)) == "0":
            continue
        groups[tuple(row.get(k, "") for k in columns)].append(row)
    for key, batch in groups.items():
        result = dict(zip(columns, key))
        result["frames"] = len(batch)
        for metric in ("ris_primary", "ris_secondary", "tree_receivers", "tree_draws", "scored_pair", "material_offers",
                       "film_guides", "film_collisions", "film_reused", "rain_queries",
                       "hiz_candidates", "hiz_oversize", "gi_fresh", "gi_above_legacy", "zero_hemisphere",
                       "zero_throughput", "zero_face", "zero_diffuse_avoided", "refresh_diffuse", "refresh_glossy",
                       "reflected_dominant", "reflected_tail", "glass_water", "world_empty", "world_other_key",
                       "quarter_skipped", "quarter_repaired", "short_path_one", "short_path_two",
                       "spatial_irradiance", "reduced_draws", "far_hemisphere",
                       "world_trusted", "world_uncertain", "world_changed",
                       "gi_taps", "gi_reduced", "gi_trace", "gi_failed", "gi_connected",
                       "regularized_glossy",
                       "lamp_hint_test", "lamp_hint_hit", "lamp_hint_store", "lamp_hint_expired",
                       "lamp_pair", "lamp_retry", "lamp_discount",
                       "di_taps", "di_accepted", "di_reduced", "di_remapped",
                       "rate_full", "rate_half", "rate_quarter", "rate_deferred", "rate_reassigned",
                       "rate_first", "rate_jump", "rate_edge",
                       "guide_observed", "guide_trained", "guide_sampled",
                       "tail_stored", "tail_tested", "glossy_tail_test", "glossy_tail_hit", "tail_visible", "tail_accepted", "alpha_candidate", "alpha_texture",
                       "network_probe", "network_reuse", "network_train", "network_reset", "network_collision",
                       "nrd_missing", "nrd_spec_fill", "nrd_diff_repaired", "nrd_spec_repaired",
                       "black_diffuse", "black_specular", "invalid_lengths", "virtual_motion", "forced_disocclusion",
                       "sun_served", "sun_queries", "primary_queries", "diffuse_queries", "glossy_queries",
                       "fill_queries", "mesh_nee_trace", "mesh_nee_lit",
                       "area_samples", "area_trace", "area_lit",
                       "guide_water_clip", "guide_thin_block", "guide_beyond", "cosine_beyond",
                       "world_second_probe", "world_second_hit", "world_second_write", "world_sparse_hit", "world_second_tag",
                       "world_2m", "world_4m", "world_parent_test", "world_parent_hit",
                       "sobol_path", "sobol_sun",
                       "blue_path", "blue_sun",
                       "sequence_area", "sequence_di", "sequence_gi", "sequence_short", "sequence_long",
                       "rough_parent_ray", "detailed_glossy_ray",
                       "screen_attempt", "screen_hits", "endpoint_probe", "endpoint_probe_hit",
                       "world_transient", "film_transient",
                       "world_hits", "eligible", "refresh", "terminated", "reuse", "interpolated", "lookup",
                       "world_stale", "tag_mismatch", "expired", "refresh_due", "refresh_age", "occupied", "written"):
            if all(row.get(metric) not in ("", None) for row in batch):
                result[metric] = sum(int(row[metric]) for row in batch)
        if result.get("tail_accepted") and all(r.get("second_ms") for r in batch):
            ms = math.fsum(float(r["second_ms"]) for r in batch)
            if ms:
                result["second_ns_per_accepted"] = round(ms * 1e6 / result["tail_accepted"], 3)
        path_work(batch, result)
        endpoint_work(batch, result)
        shadow_work(batch, result)
        if result.get("hiz_candidates") and "hiz_oversize" in result:
            result["hiz_oversize_pct"] = round(100 * result["hiz_oversize"] / result["hiz_candidates"], 2)
        if result.get("film_guides"):
            for count in ("film_collisions", "film_reused"):
                if count in result:
                    result[count + "_pct"] = round(100 * result[count] / result["film_guides"], 2)
        for metric in ("sun_rebuilt", "sun_changed_keys", "sun_rotated", "sun_late"):
            if all(row.get(metric) not in ("", None) for row in batch):
                for i in range(5):
                    result[f"{metric}_c{i}"] = sum((int(r[metric]) >> i) & 1 for r in batch)
        yield result


def queue_report(rows, registers):
    columns = ("mode", "width", "height", "disable", "perf", "sampling", "sampling_domains",
               "path_depth", "rr_second", "rr_third", "study", "split_mask", "camera_budget_ms", "camera_level")
    groups = defaultdict(list)
    for row in rows:
        if row.get("split_mask") in ("", None) or str(row.get("census", 1)) == "0":
            continue
        groups[tuple(row.get(k, "") for k in columns)].append(row)
    for key, batch in groups.items():
        settings = dict(zip(columns, key))
        mask, mode = settings["split_mask"], settings["mode"]
        for flag, pipeline, companion, threads, counters, part, total in QUEUES:
            if not int(mask) & flag:
                continue
            valid = [r for r in batch if all(r.get(k) not in ("", None) for k in (part, total, *counters))]
            if not valid:
                continue
            timed = [r for r in valid if 0 < float(r[part]) <= float(r[total])]
            measured = [r for r in valid if r.get(threads) not in (None, "") and int(r[threads]) > 0]
            active = sum(sum(int(r[k]) for k in counters) for r in measured)
            launched = sum(int(r[threads]) for r in measured)
            if active > launched:
                raise ValueError(f"{pipeline}: more active jobs than dispatched threads")
            # Rejected samples consumed a classification slot but never traced a ray.
            skip_key = {8: "first_diffuse_skip", 16: "first_glossy_skip"}.get(flag)
            skipped = None
            if skip_key and measured and all(r.get(skip_key) not in (None, "") for r in measured):
                skipped = sum(int(r[skip_key]) for r in measured)
                if active + skipped > launched:
                    raise ValueError(f"{pipeline}: more classified jobs than dispatched threads")
            if flag == 1 and int(mode) == 22:
                companion = "ShadePtSun"
            for name in (pipeline, companion):
                result = dict(settings, pipeline=name, frames=len(valid), timed=len(timed))
                if timed:
                    values = [float(r[part]) if name == pipeline else float(r[total])-float(r[part])
                              for r in timed]
                    result["p50_ms"] = round(median(values), 6)
                    result["p95_ms"] = round(sorted(values)[math.ceil(len(values)*0.95)-1], 6)
                if name == pipeline and launched:
                    result.update(active_jobs=active, cs_invocations=launched,
                                  useful_pct=round(100*active/launched, 2))
                    if skipped is not None:
                        result.update(skipped_jobs=skipped, padding_threads=launched-active-skipped,
                                      skipped_pct=round(100*skipped/max(1, active+skipped), 2))
                result.update(registers.get(name, {}))
                yield result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--out", type=Path, help="new directory for joined CSV files")
    parser.add_argument("--benchmarks", action="store_true", help="read replay CSV files instead of logs")
    parser.add_argument("--registers", type=Path, help="optional per-pipeline counters from a matching GPU capture")
    args = parser.parse_args()
    registers = read_registers(args.registers)
    if args.benchmarks:
        for path in args.files:
            with path.open(encoding="utf-8-sig", newline="") as stream:
                rows = [r for r in csv.DictReader(stream) if r["stat"] == "sample"]
            if not rows:
                parser.error(f"no samples in {path}")
            for entry in cache_report(rows):
                print(entry)
            for entry in queue_report(rows, registers):
                print(entry)
            print(path, "mode", rows[0]["mode"], "mask", rows[0]["disable"])
            for flag in ("0", "1"):
                batch = [r for r in rows if r["census"] == flag]
                if not batch:
                    continue
                print("census", flag)
                if "camera_level" in batch[0]:
                    print("target ms", batch[0]["camera_budget_ms"], "levels",
                          sorted({int(r["camera_level"]) for r in batch}))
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
    write(args.out / "queues.csv", list(queue_report(rows, registers)))
    write(args.out / "caches.csv", list(cache_report(rows)))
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
