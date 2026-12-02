"""Build the dye-LOD preview GLB, texture/material/scene JSON from the DP bake.

The generator is intentionally dependency-free (Python standard library + Pillow
for TGA->PNG). It consumes the preview payload written by
`dpOptimize/scripts/zhexing_lod_dye_bake.py --preview-export` and writes into the
sibling resources worktree selected by `config/config.json -> resourcePath`.

Engine convention note: VulkanLearn flips file-backed material textures once at
load. The DP bake atlases are top-down; this script saves them pre-flipped so the
engine upload restores the authored row order while mesh UVs stay unchanged.
"""

from __future__ import annotations

import argparse
import array
import json
import os
import struct
from pathlib import Path

from PIL import Image


FLOAT = 5126
UBYTE = 5121
UINT = 5125
ARRAY_BUFFER = 34962
ELEMENT_ARRAY_BUFFER = 34963


def read_arrays(preview_dir: Path):
    meta = json.loads((preview_dir / "body.json").read_text(encoding="utf-8"))
    blob = (preview_dir / "body.bin").read_bytes()
    arrays = {}
    for item in meta["arrays"]:
        count = meta["vertex_count"] if item["name"] != "indices" else meta["index_count"]
        components = item["components"]
        if item["dtype"] == "f32":
            values = array.array("f")
            values.frombytes(blob[item["offset"]: item["offset"] + count * components * 4])
        elif item["dtype"] == "u8":
            values = array.array("B")
            values.frombytes(blob[item["offset"]: item["offset"] + count * components])
        elif item["dtype"] == "u32":
            values = array.array("I")
            values.frombytes(blob[item["offset"]: item["offset"] + count * components * 4])
        else:
            raise ValueError(f"unsupported dtype {item['dtype']}")
        arrays[item["name"]] = list(values)
    return meta, arrays


class GlbBuilder:
    def __init__(self):
        self.buffer = bytearray()
        self.buffer_views = []
        self.accessors = []

    def _align(self):
        while len(self.buffer) % 4:
            self.buffer.append(0)

    def add_accessor(self, payload: bytes, component_type: int, count: int,
                     type_name: str, target: int, minmax: bool = False,
                     values: list[float] | None = None, components: int = 1):
        self._align()
        offset = len(self.buffer)
        self.buffer.extend(payload)
        view_index = len(self.buffer_views)
        self.buffer_views.append({
            "buffer": 0,
            "byteOffset": offset,
            "byteLength": len(payload),
            "target": target,
        })
        accessor = {
            "bufferView": view_index,
            "componentType": component_type,
            "count": count,
            "type": type_name,
        }
        if component_type == UBYTE:
            accessor["normalized"] = True
        if minmax and values:
            accessor["min"] = [
                min(values[index::components]) for index in range(components)
            ]
            accessor["max"] = [
                max(values[index::components]) for index in range(components)
            ]
        self.accessors.append(accessor)
        return len(self.accessors) - 1


def make_glb(preview_dir: Path, output: Path):
    meta, arrays = read_arrays(preview_dir)
    builder = GlbBuilder()
    positions = arrays["positions"]
    normals = arrays["normals"]
    uv0 = arrays["uv0"]
    uv1 = arrays["uv1"]
    colors = arrays["colors"]
    indices = arrays["indices"]

    pos_acc = builder.add_accessor(
        array.array("f", positions).tobytes(), FLOAT, meta["vertex_count"],
        "VEC3", ARRAY_BUFFER, minmax=True, values=positions, components=3)
    nrm_acc = builder.add_accessor(
        array.array("f", normals).tobytes(), FLOAT, meta["vertex_count"],
        "VEC3", ARRAY_BUFFER)
    uv0_acc = builder.add_accessor(
        array.array("f", uv0).tobytes(), FLOAT, meta["vertex_count"],
        "VEC2", ARRAY_BUFFER)
    uv1_acc = builder.add_accessor(
        array.array("f", uv1).tobytes(), FLOAT, meta["vertex_count"],
        "VEC2", ARRAY_BUFFER)
    color_acc = builder.add_accessor(
        array.array("B", colors).tobytes(), UBYTE, meta["vertex_count"],
        "VEC4", ARRAY_BUFFER)
    index_accessors = {}
    for item in meta["buckets"]:
        start = item["index_start"]
        count = item["index_count"]
        index_accessors[item["slot"]] = builder.add_accessor(
            array.array("I", indices[start:start + count]).tobytes(), UINT, count,
            "SCALAR", ELEMENT_ARRAY_BUFFER)

    materials = [
        {"name": "skin", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1]}},
        {"name": "opaque", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1]}},
        {"name": "alphatest", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1]}},
        {"name": "blend", "pbrMetallicRoughness": {"baseColorFactor": [1, 1, 1, 1]}},
    ]
    buckets_by_slot = {item["slot"]: item for item in meta["buckets"]}
    primitives = []
    for material_index, name in enumerate(["skin", "opaque", "alphatest", "blend"]):
        bucket = buckets_by_slot[name]
        primitives.append({
            "attributes": {
                "POSITION": pos_acc,
                "NORMAL": nrm_acc,
                "TEXCOORD_0": uv0_acc,
                "TEXCOORD_1": uv1_acc,
                "COLOR_0": color_acc,
            },
            "indices": index_accessors[name],
            "material": material_index,
            "mode": 4,
        })

    gltf = {
        "asset": {"version": "2.0", "generator": "dpOptimize-dye-preview"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "buyanzhihua_body_dp5"}],
        "meshes": [{"name": "buyanzhihua_body_dp5", "primitives": primitives}],
        "materials": materials,
        "accessors": builder.accessors,
        "bufferViews": builder.buffer_views,
        "buffers": [{"byteLength": len(builder.buffer)}],
    }
    json_chunk = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    while len(json_chunk) % 4:
        json_chunk += b" "
    bin_chunk = bytes(builder.buffer)
    while len(bin_chunk) % 4:
        bin_chunk += b"\x00"
    total = 12 + 8 + len(json_chunk) + 8 + len(bin_chunk)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as handle:
        handle.write(struct.pack("<III", 0x46546C67, 2, total))
        handle.write(struct.pack("<II", len(json_chunk), 0x4E4F534A))
        handle.write(json_chunk)
        handle.write(struct.pack("<II", len(bin_chunk), 0x004E4942))
        handle.write(bin_chunk)
    return meta


def save_preflipped_png(source: Path, output: Path):
    image = Image.open(source)
    output.parent.mkdir(parents=True, exist_ok=True)
    image.save(output)


def write_json(path: Path, payload):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


def build(root: Path, resource_root: Path, preview_dir: Path, color: str):
    scene_dir = resource_root / "Maps/SC_dye_lod"
    glb_path = scene_dir / "Source/Meshes/body_dp5.glb"
    meta = make_glb(preview_dir, glb_path)

    textures = {
        "base": ("T_dye_base_atlas", "srgb", "nearest"),
        "mask": ("T_dye_mask_atlas", "linear", "nearest"),
        "palette": ("T_dye_palette_" + color, "srgb", "nearest"),
    }
    sources = {
        "base": preview_dir / f"b_f_5004a_dp5_dye_base_atlas.tga",
        "mask": preview_dir / f"b_f_5004a_dp5_dye_dye_atlas.tga",
        "palette": preview_dir / f"b_f_5004a_dp5_dye_palette_{color}.tga",
    }
    for key, (name, color_space, filter_mode) in textures.items():
        png = scene_dir / "Source/Textures" / f"{name}.png"
        save_preflipped_png(sources[key], png)
        write_json(scene_dir / "Textures" / f"{name}.json", {
            "name": name,
            "type": "texture",
            "source": f"Maps/SC_dye_lod/Source/Textures/{name}.png",
            "colorSpace": color_space,
            "mipmaps": False,
            "filter": filter_mode,
            "wrapMode": "clamp",
        })

    base_tex = "Maps/SC_dye_lod/Textures/T_dye_base_atlas.json"
    mask_tex = "Maps/SC_dye_lod/Textures/T_dye_mask_atlas.json"
    palette_tex = f"Maps/SC_dye_lod/Textures/T_dye_palette_{color}.json"

    write_json(scene_dir / f"Materials/MI_dye_skin_{color}.json", {
        "name": "Dye preview skin",
        "type": "materialInstance",
        "material": "shader/glsl/M_pbr.json",
        "macros": {"USE_ALBEDO_MAP": 1},
        "textures": {"albedoMap": base_tex},
        "parameters": {"u_pbrFactors": [0.6, 0.0, 1.0, 0.0]},
    })
    for suffix, material in (
        ("opaque", "M_dye_previewOpaque"),
        ("alphatest", "M_dye_preview"),
        ("blend", "M_dye_previewBlend"),
    ):
        write_json(scene_dir / f"Materials/MI_dye_{suffix}_{color}.json", {
            "name": f"Dye preview {suffix}",
            "type": "materialInstance",
            "material": f"shader/glsl/{material}.json",
            "textures": {
                "albedoMap": base_tex,
                "dyeMaskMap": mask_tex,
                "paletteMap": palette_tex,
            },
            "parameters": {
                "u_pbrFactors": [0.6, 0.0, 1.0, 0.0],
                "u_alphaClipThreshold": 0.2,
            },
        })

    mesh_name = f"SM_buyanzhihua_body_dp5_{color}"
    write_json(scene_dir / f"Meshes/{mesh_name}.json", {
        "type": "mesh",
        "name": "Buyanzhihua body DP5",
        "modelDataPath": "Maps/SC_dye_lod/Source/Meshes/body_dp5.glb",
        "materialSlots": [
            {"name": "skin", "materialInstancePath": f"Maps/SC_dye_lod/Materials/MI_dye_skin_{color}.json"},
            {"name": "opaque", "materialInstancePath": f"Maps/SC_dye_lod/Materials/MI_dye_opaque_{color}.json"},
            {"name": "alphatest", "materialInstancePath": f"Maps/SC_dye_lod/Materials/MI_dye_alphatest_{color}.json"},
            {"name": "blend", "materialInstancePath": f"Maps/SC_dye_lod/Materials/MI_dye_blend_{color}.json"},
        ],
    })

    write_json(scene_dir / f"SC_dye_lod_{color}.json", {
        "type": "scene",
        "name": "Dye LOD preview",
        "worldUnit": "cm",
        "description": "谪星 LOD2 染色预览：base/dye atlas + 16x16 palette，验证组号、UV1 与 alpha；不是 G66 运行时候选。",
        "objects": [
            {
                "type": "camera", "name": "Camera",
                "position": [0.0, 170.0, 330.0], "look_at": [0.0, 90.0, 0.0],
                "rotation": [0, 0, 0], "scale": [1, 1, 1],
                "fov": 38, "near_clip": 1, "far_clip": 5000,
                "exposure": {"mode": "ev100", "ev100": 0, "compensation": 0,
                             "aperture": 4, "iso": 100, "shutterSeconds": 0.008},
            },
            {
                "type": "environment", "name": "Environment",
                "environment": {"type": "hdri", "cubeSize": 128, "intensity": 1,
                                "hdrPath": "Common/Environments/UE_AssetsPreview/EpicQuadPanorama_Gray.hdr"},
            },
            {
                "type": "mesh", "name": "BuyanzhihuaBody",
                "modelPath": f"Maps/SC_dye_lod/Meshes/{mesh_name}.json",
                "position": [0, 0, 0], "rotation": [0, 0, 0], "scale": [10, 10, 10],
            },
        ],
    })
    print(f"GLB: {glb_path}")
    print(f"buckets: {[(b['slot'], b['vertex_count']) for b in meta['buckets']]}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=str(Path(__file__).resolve().parents[2]))
    parser.add_argument("--preview-dir", required=True)
    parser.add_argument("--color", default="c001")
    args = parser.parse_args()
    root = Path(args.root).resolve()
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resource_root = (root / config["resourcePath"]).resolve()
    build(root, resource_root, Path(args.preview_dir).resolve(), args.color)


if __name__ == "__main__":
    main()
