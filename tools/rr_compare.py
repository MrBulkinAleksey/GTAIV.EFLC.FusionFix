"""Validate a native replay export and compare optional reconstruction adapters with NRD."""
import argparse
import csv
import json
import math
import struct
import subprocess
from pathlib import Path

if __package__:
    from .pt_compare import file_hash, write
else:
    from pt_compare import file_hash, write

# DXGI format number, bytes per texel. All planes are top-down, tightly packed.
PLANES = {
    "motion": (34, 4), "normal_roughness": (10, 8), "view_z": (41, 4),
    "diffuse_hit": (10, 8), "specular_hit": (10, 8), "penumbra": (54, 2),
    "diffuse_albedo": (10, 8), "specular_albedo": (10, 8),
    "surface_motion": (34, 4), "device_depth": (41, 4),
    "relax_diffuse": (10, 8), "relax_specular": (10, 8), "sigma_shadow": (61, 1),
}
OUTPUTS = {"diffuse": "relax_diffuse", "specular": "relax_specular", "shadow": "sigma_shadow"}


def read_sequence(root):
    frames = []
    for path in sorted(root.glob("*/guides.csv"), key=lambda p: int(p.parent.name)):
        with path.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        if len(rows) != len(PLANES) or {r["channel"] for r in rows} != PLANES.keys():
            raise ValueError(f"{path}: incomplete or duplicate planes")
        metadata = {k: v for k, v in rows[0].items() if k not in ("channel", "bytes", "format")}
        if any(any(r[k] != v for k, v in metadata.items()) for r in rows):
            raise ValueError(f"{path}: mixed frame metadata")
        source, width, height = (int(metadata[k]) for k in ("source", "width", "height"))
        if source != int(path.parent.name) or (frames and source != frames[-1]["source"] + 1):
            raise ValueError(f"{path}: missing or mismatched source")
        if min(width, height) <= 0 or not int(metadata["gi_mode"]) & (1 << 23):
            raise ValueError(f"{path}: invalid rectangle or missing NRD")
        planes = {}
        for row in rows:
            name = row["channel"]
            fmt, stride = PLANES[name]
            plane = path.parent / (name + ".bin")
            if (int(row["format"]) != fmt or int(row["bytes"]) != width*height*stride
                    or plane.stat().st_size != width*height*stride):
                raise ValueError(f"{plane}: unexpected format or size")
            if name not in OUTPUTS.values():
                planes[name] = dict(file=str(plane.resolve()), format=fmt, sha256=file_hash(plane))
        frames.append(dict(source=source, metadata=metadata, inputs=planes))
    if not frames:
        raise ValueError("no guide frames")
    return frames


def compare_plane(baseline, result, shadow):
    size = baseline.stat().st_size
    stride = 1 if shadow else 8
    if not size or size % stride or result.stat().st_size != size:
        raise ValueError(f"{result}: invalid result size")
    total = delta = peak = 0.0
    count = 0
    with baseline.open("rb") as a, result.open("rb") as b:
        for chunk in iter(lambda: a.read(65536), b""):
            other = b.read(len(chunk))
            if shadow:
                errors = [(x-y)/255 for x, y in zip(other, chunk)]
            else:
                errors = [x-y for x, y in zip(struct.unpack(f"<{len(chunk)//2}e", other),
                                              struct.unpack(f"<{len(chunk)//2}e", chunk))]
                del errors[3::4]  # The fourth RELAX component is not radiance.
            total += math.fsum(e*e for e in errors)
            delta += math.fsum(errors)
            peak = max(peak, max(map(abs, errors)))
            count += len(errors)
    if not math.isfinite(total):
        raise ValueError(f"{result}: non-finite radiance")
    return dict(rmse=math.sqrt(total/count), mean_delta=delta/count, max_error=peak)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("guides", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--backend", action="append", type=Path, default=[])
    args = parser.parse_args()
    frames = read_sequence(args.guides)
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    manifest = root / "inputs.json"
    manifest.write_text(json.dumps(frames, indent=2), encoding="utf-8")
    def baseline_hashes():
        return [file_hash(args.guides / str(f["source"]) / (name + ".bin"))
                for f in frames for name in OUTPUTS.values()]

    originals = baseline_hashes()
    rows = []
    for i, backend in enumerate(args.backend):
        exe = backend.resolve(strict=True)
        digest = file_hash(exe)
        dest = root / str(i)
        dest.mkdir()
        subprocess.run([str(exe), str(manifest), str(dest)], cwd=exe.parent, check=True)
        if (read_sequence(args.guides) != frames or baseline_hashes() != originals or
                json.loads(manifest.read_text(encoding="utf-8")) != frames):
            raise ValueError("adapter changed shared inputs")
        for frame in frames:
            source = str(frame["source"])
            for channel, reference in OUTPUTS.items():
                target = dest / source / (channel + ".bin")
                baseline = args.guides / source / (reference + ".bin")
                rows.append(dict(backend=str(exe), sha256=digest, source=source, channel=channel,
                                 **compare_plane(baseline, target, channel == "shadow")))
    write(root / "differences.csv", rows)


if __name__ == "__main__":
    main()
