"""Convert a trusted local static glTF 2.0 scene using the RenderScene helper."""
import argparse
import base64
import io
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from urllib.parse import unquote, urlsplit

try:
    import numpy as np
except ImportError:
    sys.exit("Install NumPy and Pillow to import glTF models.")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def resource(root, uri):
    if uri.startswith("data:"):
        tag, payload = uri.split(",", 1)
        require(tag.endswith(";base64"), "Only base64 data URIs are supported")
        return base64.b64decode(payload, validate=True)
    parsed = urlsplit(uri)
    require(not (parsed.scheme or parsed.netloc or parsed.query or parsed.fragment), "Expected a local URI")
    relative = Path(unquote(parsed.path).replace(chr(92), "/"))
    path = (root / relative).resolve()
    require(not relative.anchor and root in path.parents, "Resource outside the model folder")
    return path.read_bytes()


class Model:
    def __init__(self, path):
        self.root = path.parent
        data = path.read_bytes()
        binary = None
        if data[:4] == b"glTF":
            version, size = struct.unpack_from("<II", data, 4)
            require(version == 2 and size == len(data), "Invalid GLB header")
            offset = 12
            chunks = {}
            while offset < size:
                length, kind = struct.unpack_from("<I4s", data, offset)
                offset += 8
                require(length % 4 == 0 and length <= size-offset, "Invalid GLB chunk")
                if kind in (b"JSON", b"BIN\0"):
                    require(kind not in chunks, "Duplicate GLB chunk")
                    chunks[kind] = memoryview(data)[offset:offset+length]
                offset += length
            binary = chunks.get(b"BIN\0")
            data = bytes(chunks[b"JSON"])
        self.doc = json.loads(data)
        require(self.doc["asset"]["version"] == "2.0", "Expected glTF 2.0")
        unsupported = set(self.doc.get("extensionsRequired", [])) - {"KHR_lights_punctual", "KHR_texture_transform"}
        require(not unsupported, f"Unsupported required extensions {sorted(unsupported)}")
        self.buffers = []
        for i, desc in enumerate(self.doc.get("buffers", [])):
            buf = resource(self.root, desc["uri"]) if "uri" in desc else (binary if i == 0 else None)
            require(buf is not None and 0 <= desc["byteLength"] <= len(buf), "Invalid buffer size")
            self.buffers.append(memoryview(buf)[:desc["byteLength"]])
        self.images = {}
        self.meshes = {}
        self.lights = []
        self.sun = None
        self.bounds = []
        self.warnings = set()

    def view(self, index):
        view = self.doc["bufferViews"][index]
        data = self.buffers[view["buffer"]]
        start, length = view.get("byteOffset", 0), view["byteLength"]
        require(0 <= start <= start+length <= len(data), "Invalid buffer view")
        return data[start:start+length]

    def array(self, index, shape):
        a = self.doc["accessors"][index]
        require(a["type"] == shape and "sparse" not in a, "Unexpected or sparse accessor")
        dtype = np.dtype({5121: "u1", 5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]])
        if shape == "VEC3":
            require(dtype.kind == "f", "Expected float positions")
        elif shape == "SCALAR":
            require(dtype.kind == "u" and not a.get("normalized"), "Expected unsigned indices")
        else:
            require(dtype.kind == "f" or (dtype.itemsize <= 2 and a.get("normalized")), "Invalid UV format")
        width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}[shape]
        view = self.doc["bufferViews"][a["bufferView"]]
        stride = view.get("byteStride", width*dtype.itemsize)
        count = a["count"]
        require(stride >= width*dtype.itemsize and 0 < count <= 30000000, "Invalid accessor layout")
        values = np.ndarray((count, width), dtype, self.view(a["bufferView"]),
                            a.get("byteOffset", 0), (stride, dtype.itemsize))
        if a.get("normalized"):
            values = values.astype(np.float32)/np.iinfo(dtype).max
        require(np.isfinite(values).all(), "Nonfinite mesh values")
        return values

    def visit(self, index, parent, seen):
        require(index not in seen, "Repeated node or cycle in scene")
        seen.add(index)
        node = self.doc["nodes"][index]
        require("skin" not in node, "Skinned meshes need a static export")
        if "matrix" in node:
            local = np.asarray(node["matrix"], dtype=float).reshape((4, 4), order="F")
        else:
            x, y, z, w = node.get("rotation", [0, 0, 0, 1])
            local = np.eye(4)
            local[:3, :3] = np.array([
                [1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w)],
                [2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w)],
                [2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y)]]) * node.get("scale", [1, 1, 1])
            local[:3, 3] = node.get("translation", [0, 0, 0])
        world = parent @ local
        require(np.isfinite(world).all() and np.allclose(world[3], [0, 0, 0, 1]), "Invalid transform")
        require("EXT_mesh_gpu_instancing" not in node.get("extensions", {}),
                "Expand GPU instances into nodes before importing")
        if "mesh" in node:
            require(np.linalg.det(world[:3, :3]) != 0, "Singular mesh transform")
            self.meshes.setdefault(node["mesh"], []).append(world[:3])
        link = node.get("extensions", {}).get("KHR_lights_punctual")
        if link:
            light = self.doc["extensions"]["KHR_lights_punctual"]["lights"][link["light"]]
            direction = -world[:3, 2]
            require(np.linalg.norm(direction) > 0, "Degenerate light transform")
            direction = direction/np.linalg.norm(direction)
            rgb = np.array(light.get("color", [1, 1, 1])) * light.get("intensity", 1)
            if light["type"] == "directional":
                require(self.sun is None, "Only one directional light is supported")
                self.sun = (*(-direction), *rgb)
            else:
                require(light["type"] in ("point", "spot"), "Unsupported light type")
                inner = outer = -1
                if light["type"] == "spot":
                    cone = light.get("spot", {})
                    inner = math.cos(cone.get("innerConeAngle", 0))
                    outer = math.cos(cone.get("outerConeAngle", math.pi/4))
                self.lights.append((*world[:3, 3], light.get("range", 0), *rgb, *direction, inner, outer))
        for child in node.get("children", []):
            self.visit(child, world, seen)

    def geometry(self, primitive, transforms):
        require(primitive.get("mode", 4) == 4 and not primitive.get("targets"),
                "Export static triangle primitives without morph targets")
        attributes = primitive["attributes"]
        pos = self.array(attributes["POSITION"], "VEC3")
        normals = self.array(attributes["NORMAL"], "VEC3") if "NORMAL" in attributes else None
        require(normals is None or len(normals) == len(pos), "Mismatched vertex normals")
        indices = (self.array(primitive["indices"], "SCALAR").ravel()
                   if "indices" in primitive else np.arange(len(pos)))
        require(len(indices) % 3 == 0 and indices.max() < len(pos), "Invalid triangle indices")
        mat = self.doc["materials"][primitive["material"]] if "material" in primitive else {}
        mode = mat.get("alphaMode", "OPAQUE")
        require(mode in ("OPAQUE", "MASK"), "Alpha blending needs a separate transparent pass")
        pbr = mat.get("pbrMetallicRoughness", {}) if "material" in primitive else {"metallicFactor": 0}
        color = np.asarray(pbr.get("baseColorFactor", [1]*4))
        require(color.shape == (4,) and ((color >= 0) & (color <= 1)).all(), "Invalid base colour")
        rgb = sum(round(float(v)*255) << (8*i) for i, v in enumerate(color[:3]))
        cutoff = mat.get("alphaCutoff", 0.5)
        require(math.isfinite(cutoff) and cutoff >= 0, "Invalid alpha cutoff")
        if mode == "MASK" and color[3] < cutoff:
            return  # Even a fully covered texel would be rejected.
        masked = mode == "MASK" and cutoff > 0 and "baseColorTexture" in pbr
        uv_key = None

        def register(ref, role, *params):
            nonlocal uv_key
            if ref is None:
                return 0
            transform = ref.get("extensions", {}).get("KHR_texture_transform", {})
            key = (transform.get("texCoord", ref.get("texCoord", 0)),
                   tuple(transform.get("offset", [0, 0])), tuple(transform.get("scale", [1, 1])),
                   transform.get("rotation", 0))
            require(uv_key is None or uv_key == key, "Bake material maps to one shared UV layout")
            uv_key = key
            source = self.doc["textures"][ref["index"]]["source"]
            return self.images.setdefault((source, role, params), len(self.images)+1)

        mask = (float(color[3]), cutoff) if masked else ()
        texture = register(pbr.get("baseColorTexture"), "color", *mask)
        normal_ref = mat.get("normalTexture", {})
        scale = normal_ref.get("scale", 1)
        require(math.isfinite(scale), "Invalid normal map scale")
        normal = register(normal_ref or None, "normal", scale)
        metallic = register(pbr.get("metallicRoughnessTexture"), "material")
        uv = None
        if uv_key is not None:
            # The shader uses the diffuse slot as the entry point for all maps.
            if not texture:
                texture = self.images.setdefault((None, "color", ()), len(self.images)+1)
            coord, offset, stretch, angle = uv_key
            uv = self.array(attributes["TEXCOORD_" + str(coord)], "VEC2")
            c, s = math.cos(angle), math.sin(angle)
            uv = (uv * stretch) @ np.array([[c, s], [-s, c]]) + offset
            require(len(uv) == len(pos) and np.abs(uv).max() <= 65504, "Invalid UV coordinates")
        if ("COLOR_0" in attributes or any(k in mat for k in
                ("emissiveTexture", "emissiveFactor", "occlusionTexture", "extensions"))):
            self.warnings.add("Vertex colours, emission, occlusion and material extensions are omitted.")
        # Compact large primitives before handing them to the 4 MiB upload stream.
        # Up to 20 bytes per vertex and 4 per index in the unshared case.
        batch = 174000
        for start in range(0, len(indices), batch):
            subset, remapped = np.unique(indices[start:start+batch], return_inverse=True)
            # Shared accessors may contain vertices belonging to distant objects.
            used = pos[subset]
            lo, hi = used.min(axis=0), used.max(axis=0)
            centre = transforms[:, :, :3] @ ((lo+hi)*0.5) + transforms[:, :, 3]
            extent = abs(transforms[:, :, :3]) @ ((hi-lo)*0.5)
            self.bounds.append((np.min(centre-extent, axis=0), np.max(centre+extent, axis=0)))
            yield (struct.pack("<8I2f", len(subset), remapped.size, len(transforms), texture, rgb,
                               normal, metallic, int(masked) | (2 if normals is not None else 0),
                               pbr.get("roughnessFactor", 1), pbr.get("metallicFactor", 1)),
                   transforms.astype("<f4").tobytes(), used.astype("<f4", copy=False).tobytes(),
                   remapped.astype("<u4").tobytes(), uv[subset].astype("<f2").tobytes() if texture else b"",
                   normals[subset].astype("<f4", copy=False).tobytes() if normals is not None else b"")

    def write(self, out):
        scene = self.doc["scenes"][self.doc.get("scene", 0)]
        seen = set()
        # glTF +Y up, -Z forward to renderer +Z up, +Y forward.
        basis = np.array([[1, 0, 0, 0], [0, 0, -1, 0], [0, 1, 0, 0], [0, 0, 0, 1]], dtype=float)
        for node in scene["nodes"]:
            self.visit(node, basis, seen)
        require(len(self.lights) <= 256, "At most 256 local lights are supported")
        out.write(bytes(struct.calcsize("<4s3I10f")))
        for light in self.lights:
            out.write(struct.pack("<12f", *light))
        chunks = instances = 0
        for mesh, placements in self.meshes.items():
            for primitive in self.doc["meshes"][mesh]["primitives"]:
                for parts in self.geometry(primitive, np.asarray(placements)):
                    chunks += 1
                    instances += len(placements)
                    require(instances <= 16384, "Model exceeds the instance limit after splitting")
                    out.writelines(parts)
                    require(out.tell() <= 384 << 20, "Import exceeds the geometry budget")
        require(chunks, "The selected scene contains no meshes")
        require(len(self.images) <= 384, "Too many texture variants")
        for (index, role, params), ordinal in self.images.items():
            if index is None:
                out.write(struct.pack("<4I", 1, 1, 1, 0xffffffff))
                continue
            from PIL import Image
            desc = self.doc["images"][index]
            data = resource(self.root, desc["uri"]) if "uri" in desc else self.view(desc["bufferView"])
            with Image.open(io.BytesIO(data), formats=["PNG", "JPEG"]) as image:
                side = 512 if ordinal <= 64 else 256
                # Discard unused alpha before filtering linear data maps.
                pixels = image.convert("RGBA" if role == "color" and params else "RGB")
                pixels.thumbnail((side, side), Image.Resampling.LANCZOS)
                rgba = np.array(pixels.convert("RGBA"))
                if role == "color" and params:
                    factor, cutoff = params
                    rgba[:, :, 3] = np.where(rgba[:, :, 3] / 255.0 * factor >= cutoff, 255, 0)
                elif role == "normal":
                    xyz = rgba[:, :, :3].astype(float) / 127.5 - 1
                    xyz[:, :, :2] *= params[0]
                    xyz /= np.maximum(1e-8, np.linalg.norm(xyz, axis=2, keepdims=True))
                    rgba[:, :, :3] = np.rint((xyz+1)*127.5).astype(np.uint8)
                out.write(struct.pack("<3I", *pixels.size, int(role == "color")))
                out.write(rgba.tobytes())
        minimum = np.min([b[0] for b in self.bounds], axis=0)
        maximum = np.max([b[1] for b in self.bounds], axis=0)
        radius = np.linalg.norm(maximum-minimum)*0.5
        require(radius > 0, "Empty scene bounds")
        sun = self.sun if self.sun is not None else (-0.48, -0.64, 0.6, 2.5, 2.3, 2.1)
        out.seek(0)
        out.write(struct.pack("<4s3I10f", b"FFG2", chunks, len(self.images), len(self.lights),
                              *((minimum+maximum)*0.5), radius, *sun))
        if self.doc.get("animations"):
            self.warnings.add("Animation tracks were ignored. The initial node transforms were used.")
        for message in sorted(self.warnings):
            print(message, file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("output", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--helper", type=Path)
    mode.add_argument("--stage", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--wine", default="wine")
    args = parser.parse_args()
    if args.stage:
        with args.output.open("xb") as stream:
            Model(args.model.resolve()).write(stream)
        return
    helper = args.helper.resolve()
    output = args.output.resolve()
    require(not output.exists(), "Choose a new output file")
    with tempfile.TemporaryDirectory(prefix="RenderScene-import-") as folder:
        stage = Path(folder) / "model.bin"
        with stage.open("wb") as stream:
            Model(args.model.resolve()).write(stream)

        def native(path):
            return str(path) if os.name == "nt" else "Z:" + str(path).replace("/", chr(92))

        cmd = [] if os.name == "nt" else [args.wine]
        result = subprocess.run([*cmd, str(helper), "--scene-import", native(stage), native(output)],
                                cwd=helper.parent)
        if result.returncode or not output.exists():
            log = Path(str(output) + ".log")
            reason = log.read_text(errors="replace")[-1400:] if log.exists() else ""
            raise ValueError(f"Scene import failed ({result.returncode}) {reason}")


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        sys.exit(f"glTF import failed: {error}")
