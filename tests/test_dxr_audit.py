"""Regression cases for camera census reports from logs and replay CSVs."""
import argparse
import csv
import struct
import tempfile
import unittest
from pathlib import Path

from tools.dxr_audit import PT_ENDS, cache_report
from tools.rr_compare import compare_plane
from tools.pt_suite import channels, diffuse_evidence, studies
from tools.pt_compare import Sampling, bracket_report, emitter_comparison, energy_report, motion_report, parse_sampling, series_report, stability_report


class EndpointReport(unittest.TestCase):
    def test_rate_reasons_only_include_complete_census_rows(self):
        row = dict(film_slots=0, rate_first=7, rate_jump=3, rate_edge=1)
        report, = cache_report([row, row, dict(row, census=0)])
        self.assertEqual((report["rate_first"], report["rate_jump"], report["rate_edge"]), (14, 6, 2))
        mixed, = cache_report([row, dict(film_slots=0)])
        for metric in ("rate_first", "rate_jump", "rate_edge"):
            self.assertNotIn(metric, mixed)

    def test_weight_by_attempts_and_exclude_refreshes(self):
        rows = [dict(film_slots="0", world_hits="4", eligible="5", refresh="2",
                     screen_hits="1", screen_attempt="1", endpoint_probe_hit="0", endpoint_probe="0"),
                dict(film_slots="0", world_hits="2", eligible="10", refresh="1",
                     screen_hits="0", screen_attempt="3", endpoint_probe_hit="1", endpoint_probe="2")]
        report, = cache_report(rows)
        self.assertEqual(report["world_saved"], 3)
        self.assertEqual(report["world_hits_pct"], 40)
        self.assertEqual(report["world_saved_pct"], 20)
        self.assertEqual(report["screen_hits_pct"], 25)
        self.assertEqual(report["endpoint_probe_hit_pct"], 50)

    def test_skip_missing_counters_and_zero_work(self):
        report, = cache_report([dict(film_slots=0, eligible=0, world_hits=0, screen_hits=0),
                                dict(film_slots=0, eligible=0, world_hits=0, refresh=0, screen_attempt=0)])
        for metric in ("world_saved", "world_saved_pct", "world_hits_pct", "screen_hits_pct", "bounce_p50_ms"):
            self.assertNotIn(metric, report)

    def test_separate_allocations_and_sum_passes_before_percentiles(self):
        rows = [dict(film_slots=0, world_cache_bytes=41943040, diffuse_or_unified_ms=a,
                     glossy_ms=b, second_ms=1, third_ms=2) for a, b in ((8, 1), (1, 7))]
        rows.append(dict(film_slots=0, world_cache_bytes=0))
        rows.append(dict(film_slots=0, world_cache_bytes=41943040, census=0))
        enabled, disabled = cache_report(rows)
        self.assertEqual(enabled["frames"], 2)
        self.assertEqual(enabled["bounce_p50_ms"], 11.5)
        self.assertEqual(enabled["bounce_p95_ms"], 12)
        self.assertEqual(disabled["frames"], 1)


class LinearReference(unittest.TestCase):
    def test_bottom_up_region_and_colour_shift(self):
        with tempfile.TemporaryDirectory() as folder:
            ref, src = Path(folder) / "ref.pfm", Path(folder) / "test.pfm"
            header = b"PF\n2 2\n-1.0\n"
            ref.write_bytes(header + struct.pack("<12f", *([0]*9), 2, 1, 1))
            src.write_bytes(header + struct.pack("<12f", *([0]*9), 1, 2, 1))
            region = energy_report(ref, src, (1, 0, 1, 1))
            self.assertEqual(region["delta_r"], -1)
            self.assertEqual(region["share_delta_g"], 0.25)
            self.assertAlmostEqual(region["rgb_rmse"], (2/3)**0.5)
            self.assertEqual(energy_report(ref, src)["mean_g"], 0.5)
            self.assertNotIn("share_delta_b", energy_report(ref, src, (0, 1, 2, 1)))
            with self.assertRaises(ValueError):
                energy_report(ref, src, (1, 1, 2, 1))

    def test_emitter_reference_uses_cosine_as_control_and_handles_no_hits(self):
        with tempfile.TemporaryDirectory() as folder:
            control, mis = Path(folder) / "control.pfm", Path(folder) / "mis.pfm"
            header = b"PF\n2 1\n-1.0\n"
            control.write_bytes(header + struct.pack("<6f", 0, 0, 0, 1, 2, 1))
            mis.write_bytes(header + struct.pack("<6f", 1, 1, 1, 2, 2, 2))
            references = {"emitter-mis": mis}
            self.assertEqual(emitter_comparison(references), [])
            references["emitter-cosine"] = control
            report, = emitter_comparison(references, (1, 0, 1, 1))
            self.assertEqual(report["rgb_sum_ratio"], 1.5)
            self.assertEqual(report["reference"], control.name)
            dark, = emitter_comparison(references, (0, 0, 1, 1))
            self.assertNotIn("rgb_sum_ratio", dark)

    def test_motion_compares_signed_residuals_and_skips_cuts(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            rows, refs = [], {}
            for i, error in enumerate((1, 1, -1, 0, 2), 1):
                header = b"PF\n1 1\n-1.0\n"
                refs[i] = root / f"ref-{i}.pfm"
                refs[i].write_bytes(header + struct.pack("<3f", *([10*i]*3)))
                (root / f"{i}.pfm").write_bytes(header + struct.pack("<3f", *([10*i+error]*3)))
                rows.append(dict(source=i, frame=i, width=1, height=1, history=int(i!=4),
                                 selection="95", camera_level=0, camera_budget_ms=0))
            a, b, c, d, e = motion_report(rows, root, refs)
            self.assertNotIn("residual_change_rmse", a)
            self.assertEqual(b["residual_change_rmse"], 0)
            self.assertEqual(b["residual_cosine"], 1)
            self.assertEqual(c["residual_change_rmse"], 2)
            self.assertEqual(c["residual_cosine"], -1)
            self.assertNotIn("residual_change_rmse", d)
            self.assertEqual(e["residual_change_rmse"], 2)
            self.assertNotIn("residual_cosine", e)
            rows[0]["width"] = 2
            with self.assertRaises(ValueError):
                list(motion_report(rows, root, refs))

    def test_reject_incomplete_nonfinite_and_mismatched_images(self):
        with tempfile.TemporaryDirectory() as folder:
            ref, src = Path(folder) / "ref.pfm", Path(folder) / "test.pfm"
            header = b"PF\n1 1\n-1.0\n"
            ref.write_bytes(header + bytes(12))
            for data in (header + bytes(11), header + bytes(13), header + struct.pack("<3f", 0, float("nan"), 1),
                         b"PF\n2 1\n-1.0\n" + bytes(24), b"Pf\n1 1\n-1.0\n" + bytes(4)):
                src.write_bytes(data)
                with self.assertRaises(ValueError):
                    energy_report(ref, src)


class PathReport(unittest.TestCase):
    def test_wavefront_costs_and_exit_conservation(self):
        row = dict.fromkeys(PT_ENDS, 0)
        row.update(mode="22", film_slots="0", gi_mode=str(1 << 24), pt_trace_one=10, pt_trace_two=6,
                   pt_trace_three=2, pt_clipped=1, pt_end_miss=3, pt_end_depth=2, pt_end_angle=1,
                   pt_diffuse_eligible=4, pt_diffuse_skipped=1, pt_third_eligible=5, pt_third_skipped=3,
                   diffuse_or_unified_ms=0.01, glossy_ms=0.02, second_ms=0.012, third_ms=0.01)
        other = dict(row, pt_trace_one=20, pt_end_miss=13, pt_diffuse_eligible=6, pt_diffuse_skipped=1)
        report, = cache_report([row, other, dict(row, census=0)])
        self.assertEqual(report["pt_exit_delta"], 0)
        self.assertEqual(report["pt_reach_two_pct"], 40)
        self.assertEqual(report["pt_reach_three_pct"], 13.33)
        self.assertEqual(report["pt_mean_segments"], 1.5333)
        self.assertEqual(report["pt_diffuse_survival_pct"], 80)
        self.assertEqual(report["pt_third_survival_pct"], 40)
        self.assertEqual(report["pt_clipped_pct"], 4.3478)
        self.assertEqual(report["pt_trace_one_ns"], 2000)
        self.assertEqual(report["pt_trace_two_ns"], 2000)
        self.assertEqual(report["pt_trace_three_ns"], 5000)

    def test_inline_missing_and_empty_data(self):
        row = dict(mode=22, film_slots=0, gi=0, pt_trace_one=8, pt_trace_two=0, pt_trace_three=0,
                   diffuse_or_unified_ms=1, glossy_ms=0, pt_third_eligible=0, pt_third_skipped=0)
        report, = cache_report([row])
        self.assertEqual(report["pt_mean_segments"], 1)
        for key in ("pt_trace_one_ns", "pt_exit_delta", "pt_third_survival_pct"):
            self.assertNotIn(key, report)
        partial, = cache_report([row, dict(row, pt_trace_one="")])
        self.assertNotIn("pt_mean_segments", partial)


class SamplingComparison(unittest.TestCase):
    def test_reconstruction_uses_rgb_only_and_preserves_signed_differences(self):
        with tempfile.TemporaryDirectory() as folder:
            a, b = Path(folder)/"a.bin", Path(folder)/"b.bin"
            a.write_bytes(struct.pack("<4e", 1, 0, 0, 21))
            b.write_bytes(struct.pack("<4e", 0, 0, 0, 2))
            self.assertAlmostEqual(compare_plane(a, b, False)["mean_delta"], -1/3)
            b.write_bytes(b"")
            with self.assertRaises(ValueError):
                compare_plane(a, b, False)
            a.write_bytes(bytes([0]))
            b.write_bytes(bytes([255]))
            self.assertEqual(compare_plane(a, b, True)["rmse"], 1)

    def test_domain_mask_validation_and_filenames(self):
        self.assertEqual(parse_sampling("95:7"), parse_sampling("95"))
        self.assertEqual(parse_sampling("536871007:64").tag, "536871007-d64")
        self.assertEqual(str(parse_sampling("2147483743:255")), "2147483743:255")
        for value in ("32:1", "95:-1", "95:256", "95:", ":0", "1:2:4", "4294967296"):
            with self.assertRaises(argparse.ArgumentTypeError):
                parse_sampling(value)

    def test_path_policy_roundtrip_and_grouping(self):
        for text in ("1048671+16384", "1048671+49152", "1048671:7:2+512", "1048671+256", "95+224", "67108959+16", "95+15", "95:7:3:75:90+4", "95:7:1", "95:7:2:100:0", "95:64:0:25:10", "31:7:3:0:100", "95:7:3:75:90"):
            self.assertEqual(str(parse_sampling(text)), text)
        for text in ("1048671+32768", "95+16384", "1048671+16640", "1048671:7:2+768", "1048671+512", "95+256", "95+16", "95+", "95++1", "95+16777216", "1+2", "0+4", "95:7:3:25", "95:7:3:24:0", "95:7:3:0:91", "31:7:3:50:0", "95:7:2:0:10",
                     "95:7:1:50:0", "95:7:0:101:10", "95:7:3:0:9", "95:7:3:0:0:0"):
            with self.assertRaises(argparse.ArgumentTypeError):
                parse_sampling(text)
        rows = [dict(film_slots=0, path_depth=d, rr_second=s, rr_third=t)
                for d, s, t in ((1, 0, 0), (3, 0, 0), (3, 50, 0), (3, 50, 25))]
        self.assertEqual(len(list(cache_report(rows))), 4)

    def test_lighting_suite_uses_distinct_reachable_policies(self):
        for mode in (21, 22):
            for name, options in studies(mode).items():
                masks = {parse_sampling(item) for item in options}
                self.assertEqual(len(masks), len(options), name)
                if mode == 21:
                    self.assertTrue(all(not s.path_depth for s in masks))

    def test_guided_transport_exports_both_emitter_controls_in_pt(self):
        self.assertEqual(channels("guiding", 22), ["beauty", "emitter-mis", "emitter-cosine"])
        self.assertEqual(channels("guiding", 21), ["beauty"])

    def test_glossy_suite_requires_actual_diffuse_reuse(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root/"tail").mkdir()
            energy = root/"tail"/"energy.csv"
            images = "channel,selection,reference,rgb_rmse,delta_r,delta_g,delta_b\n" + "".join(
                f"{channel},{mask},{channel}.pfm,0.2,0,0,0\n"
                for channel in ("beauty", "segment2") for mask in studies(22)["tail"])
            energy.write_text(images, encoding="utf-8")
            header = "sampling,study,path_depth,tail_accepted,tail_visible,tail_tested,second_ns_per_accepted\n"
            for accepted, cost in ((0, "4"), (4, "4"), (1, ""), (1, "nan"), (1, "4")):
                (root/"tail"/"census.csv").write_text(
                    header + f"1048671,512,2,{accepted},2,3,{cost}\n", encoding="utf-8")
                self.assertEqual(diffuse_evidence(root), accepted == 1 and cost == "4")
            for incomplete in (images.replace("segment2.pfm", "other.pfm", 1),
                               images.replace("0.2", "inf"), images.split("segment2,")[0]):
                energy.write_text(incomplete, encoding="utf-8")
                self.assertFalse(diffuse_evidence(root))

    def test_bracket_requires_the_same_camera_level(self):
        rows = [dict(source=2, mode=22, width=8, height=8, camera_budget_ms=20, camera_levels="2",
                     file=str(i), p50_ms=ms, p95_ms=ms+1) for i, ms in enumerate((20, 19, 22))]
        pair = next(bracket_report(rows, "95+1"))
        self.assertEqual(pair["drift_p50_ms"], 2)
        self.assertEqual(pair["delta_p95_ms"], -2)
        rows[1]["camera_levels"] = "2 3"
        self.assertIsNone(next(bracket_report(rows, "95+1"))["delta_p50_ms"])

    def test_trajectory_rejects_source_gaps_and_keeps_cuts(self):
        rows = [dict(stat="sample", source=i, frame=100+i, mode=22, width=64, height=32, sampling=95,
                     gi_mode=4 if i == 2 else 0, camera_budget_ms=0, camera_level=0, world_cache_bytes=0,
                     census=1, total_ms=2) for i in (1, 2, 3)]
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)/"trajectory.csv"

            def report():
                with path.open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
                    writer.writeheader()
                    writer.writerows(rows)
                return series_report(path, Sampling(95), 3, 22, 0, 1, True)

            self.assertEqual([r["history"] for r in report()], [0, 1, 0])
            rows[1]["source"] = 3
            with self.assertRaises(ValueError):
                report()

    def test_validate_stability_and_keep_lag_windows_separate(self):
        rows = []
        for i in range(128):
            row = dict(source=5, mode=21, path_depth=0, rr_second=0, rr_third=0, width=9, height=7, pixels=6, sampling=95, sampling_domains=128,
                       frame=(0xfffffff0 + i) % (1 << 32), camera_budget_ms=0, camera_level=0, mean_luma=1, log_variance=i/127, spikes=int(i == 16))
            for lag in (1, 4, 8, 64):
                row[f"log_rms_{lag}"] = "" if i < lag else int(i >= 96)
            rows.append(row)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "stability.csv"

            def report():
                with path.open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
                    writer.writeheader()
                    writer.writerows(rows)
                return stability_report(path, Sampling(95, 128), 5, 21, 0)

            result = report()
            self.assertEqual(result["log_variance"], 1)
            self.assertAlmostEqual(result["spikes_per_million"], 1e6/(112*6))
            self.assertIsNone(result["variance_per_ms"])
            self.assertAlmostEqual(result["log_rms_64"], 0.5**0.5)
            self.assertEqual(result["log_rms_64_p95"], 1)
            for key, changed in (("frame", 42), ("sampling_domains", 7), ("camera_budget_ms", 20),
                                 ("path_depth", 3), ("rr_second", 50), ("rr_third", 90),
                                 ("log_rms_1", "nan"), ("log_rms_64", 0), ("pixels", 5)):
                original = rows[4][key]
                rows[4][key] = changed
                with self.assertRaises(ValueError):
                    report()
                rows[4][key] = original

    def test_cache_reports_do_not_mix_domains(self):
        groups = list(cache_report([dict(film_slots=0, sampling_domains=d) for d in (1, 1, 2)]))
        self.assertEqual([r["frames"] for r in groups], [2, 1])
