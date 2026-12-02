import argparse
import json
import math
import struct
from collections import defaultdict
from pathlib import Path
from xml.etree import ElementTree

from PIL import Image, ImageChops, ImageDraw, ImageFilter

from crystal_normal_probe import OUTPUT, TILE_SIZE, build_atlas, read_json, write_json, write_variant


SOURCE_SLOT = (2, 0)
PROBE_SLOT = (3, 1)
CRYSTAL_GROUP = 14


def tile_bounds(slot):
    left, top = (axis * TILE_SIZE for axis in slot)
    return left, top, left + TILE_SIZE, top + TILE_SIZE


def build_plate_mask(positions, uvs, triangles, columns, rows):
    weld = {vertex: tuple(round(axis, 4) for axis in positions[vertex])
            for triangle in triangles for vertex in triangle}
    neighbors = defaultdict(set)
    for triangle in triangles:
        points = {weld[vertex] for vertex in triangle}
        for point in points:
            neighbors[point].update(points)
    remaining = set(neighbors)
    selected = set()
    sides = []
    while remaining:
        point = remaining.pop()
        component = {point}
        frontier = {point}
        while frontier:
            frontier = set().union(*(neighbors[point] for point in frontier)) & remaining
            remaining.difference_update(frontier)
            component.update(frontier)
        if (min(point[1] for point in component) <= 12.1 or
                min(point[2] for point in component) <= 0.85):
            continue
        for side in (-1, 1):
            if all(side * point[0] > 0.20 for point in component):
                sides.append(side)
                selected.update(component)
    if sorted(sides) != [-1, 1]:
        raise ValueError("expected one front crystal plate on each side of the chest")

    focus, protect = (Image.new("L", (TILE_SIZE, TILE_SIZE)) for _ in range(2))
    paint_focus, paint_protect = ImageDraw.Draw(focus), ImageDraw.Draw(protect)
    for triangle in triangles:
        draw = paint_focus if all(weld[vertex] in selected for vertex in triangle) else paint_protect
        draw.polygon([((uvs[vertex][0] * columns - SOURCE_SLOT[0]) * TILE_SIZE,
                       (uvs[vertex][1] * rows - SOURCE_SLOT[1]) * TILE_SIZE)
                      for vertex in triangle], fill=255)
    if not focus.getbbox() or ImageChops.multiply(focus, protect).getbbox():
        raise ValueError("plate UV coverage overlaps a protected crystal component")
    return ImageChops.subtract(focus.filter(ImageFilter.MaxFilter(5)), protect)


def relocate_probe_uv(source, destination, columns, rows):
    glb = bytearray(source.read_bytes())
    json_length = struct.unpack_from("<I", glb, 12)[0]
    document = json.loads(glb[20:20 + json_length])
    binary_offset = 28 + json_length
    primitives = document["meshes"][0]["primitives"]
    attributes = primitives[0]["attributes"]
    if any(primitive["attributes"] != attributes for primitive in primitives):
        raise ValueError("expected shared dye preview vertex attributes")

    def stream(accessor_index, name, component, shape, stride):
        accessor = document["accessors"][accessor_index]
        view = document["bufferViews"][accessor["bufferView"]]
        if accessor["componentType"] != component or accessor["type"] != shape:
            raise ValueError(f"unexpected encoding for {name}")
        if view["buffer"] != 0 or view.get("byteStride", stride) != stride or "sparse" in accessor:
            raise ValueError(f"expected packed {name}")
        return binary_offset + view.get("byteOffset", 0) + accessor.get("byteOffset", 0), accessor["count"]

    uv_start, vertex_count = stream(attributes["TEXCOORD_0"], "TEXCOORD_0", 5126, "VEC2", 8)
    color_start, color_count = stream(attributes["COLOR_0"], "COLOR_0", 5121, "VEC4", 4)
    positions_start, positions_count = stream(attributes["POSITION"], "POSITION", 5126, "VEC3", 12)
    if color_count != vertex_count or positions_count != vertex_count:
        raise ValueError("mismatched dye preview vertex counts")
    positions = list(struct.iter_unpack("<3f", glb[positions_start:positions_start + vertex_count * 12]))
    uvs = list(struct.iter_unpack("<2f", glb[uv_start:uv_start + vertex_count * 8]))
    target = set()
    for vertex in range(vertex_count):
        group = (glb[color_start + vertex * 4 + 3] >> 3) & 15
        if group != CRYSTAL_GROUP:
            continue
        uv_offset = uv_start + vertex * 8
        horizontal, vertical = uvs[vertex]
        if (int(horizontal * columns), int(vertical * rows)) != SOURCE_SLOT:
            raise ValueError("target dye group does not occupy the expected source tile")
        struct.pack_into("<2f", glb, uv_offset,
                         horizontal + (PROBE_SLOT[0] - SOURCE_SLOT[0]) / columns,
                         vertical + (PROBE_SLOT[1] - SOURCE_SLOT[1]) / rows)
        target.add(vertex)
    if not target:
        raise ValueError("target crystal group was not found")
    triangles = []
    for primitive in primitives:
        index_start, index_count = stream(primitive["indices"], "indices", 5125, "SCALAR", 4)
        for triangle in struct.iter_unpack("<3I", glb[index_start:index_start + index_count * 4]):
            if all(vertex in target for vertex in triangle):
                triangles.append(triangle)
    destination.write_bytes(glb)
    return len(target), build_plate_mask(positions, uvs, triangles, columns, rows)


def unpack_xy(pixel):
    return tuple(channel / 127.5 - 1.0 for channel in pixel[:2])


def normal_depth(horizontal, vertical):
    return math.sqrt(max(0.0, 1.0 - horizontal**2 - vertical**2))


def encode_normal(horizontal, vertical, depth):
    length = math.sqrt(horizontal**2 + vertical**2 + depth**2)
    return tuple(round((channel / length + 1.0) * 127.5)
                 for channel in (horizontal, vertical, depth))


def bake_tile(base_map, detail_map, intensity, tiling, offset, with_detail):
    working_size = TILE_SIZE * 2
    base_map = base_map.resize((working_size, working_size), Image.Resampling.BOX)
    detail_map = detail_map.resize((working_size, working_size), Image.Resampling.BOX)
    base_pixels, detail_pixels = base_map.load(), detail_map.load()
    detail_columns = [int((((column + 0.5) / working_size + offset[0]) * tiling % 1) * working_size)
                      for column in range(working_size)]
    detail_rows = [int((((row + 0.5) / working_size - offset[1]) * tiling % 1) * working_size)
                   for row in range(working_size)]
    pixels = []
    for row, detail_row in enumerate(detail_rows):
        for column, detail_column in enumerate(detail_columns):
            base_pixel = base_pixels[column, row]
            base_x, base_y = unpack_xy(base_pixel)
            base_z = normal_depth(base_x, base_y)
            if not with_detail or not base_pixel[3]:
                pixels.append(encode_normal(base_x, base_y, base_z))
                continue
            detail_x, detail_y = unpack_xy(detail_pixels[detail_column, detail_row])
            weight = intensity * base_pixel[3] / 255.0
            detail_x = min(1.0, max(-1.0, -detail_x * weight))
            detail_y = min(1.0, max(-1.0, -detail_y * weight))
            detail_z = normal_depth(detail_x, detail_y)
            raised_z = base_z + 1.0
            projection = base_x * detail_x + base_y * detail_y + raised_z * detail_z
            pixels.append(encode_normal(base_x * projection - raised_z * detail_x,
                                        base_y * projection - raised_z * detail_y,
                                        raised_z * projection - raised_z * detail_z))
    tile = Image.new("RGB", base_map.size)
    tile.putdata(pixels)
    tile = tile.resize((TILE_SIZE, TILE_SIZE), Image.Resampling.BOX)
    filtered = tile.load()
    tile.putdata([encode_normal(*(channel / 127.5 - 1.0 for channel in filtered[column, row]))
                  for row in range(tile.height) for column in range(tile.width)])
    return tile


def write_pbr_probe(resources, folder, atlas_size, base_tile, baked_tile, metallic,
                    roughness_range=(0.17, 0.42), mask=None):
    base, baked = base_tile.load(), baked_tile.load()
    minimum, maximum = roughness_range
    values = []
    for row in range(TILE_SIZE):
        for column in range(TILE_SIZE):
            before, after = base[column, row], baked[column, row]
            detail = math.dist(before, after) / 127.5
            weight = min(1.0, max(0.0, (detail - 0.04) / 0.15))
            weight = weight * weight * (3 - 2 * weight)
            values.append((round(255 * (minimum + (maximum - minimum) * weight)), metallic, 255))
    tile = Image.new("RGB", (TILE_SIZE, TILE_SIZE))
    tile.putdata(values)
    if mask is not None:
        tile = Image.composite(tile, Image.new("RGB", tile.size, (153, 0, 255)), mask)
    atlas = Image.new("RGB", atlas_size, (153, 0, 255))
    atlas.paste(tile, tile_bounds(PROBE_SLOT)[:2])
    name = f"pbr_{metallic}_{round(100 * minimum)}_{round(100 * maximum)}"
    if mask is not None:
        name += "_plates"
    source = folder / f"{name}.png"
    atlas.save(resources / source)
    descriptor = folder / f"T_{name}.json"
    write_json(resources / descriptor, {
        "type": "texture", "name": f"Crystal {name}", "source": source.as_posix(),
        "colorSpace": "linear", "mipmaps": False, "filter": "nearest", "wrapMode": "clamp",
    })
    return descriptor


def write_fixed_contrast(resources, folder, albedo, atlas_descriptor, normals, mask):
    normal_pixels = normals.load()
    field = Image.new("L", normals.size)
    field.putdata([
        round(127.5 * (1.0 + sum(axis * (value / 127.5 - 1.0)
                                 for axis, value in zip((0.63, -0.57, 0.52), normal_pixels[column, row]))))
        for row in range(TILE_SIZE) for column in range(TILE_SIZE)
    ])
    field = field.filter(ImageFilter.GaussianBlur(1.2))
    histogram = field.histogram(mask)
    coverage = sum(histogram)

    def percentile(fraction):
        accumulated = 0
        for value, count in enumerate(histogram):
            accumulated += count
            if accumulated >= coverage * fraction:
                return value
        raise ValueError("empty contrast field")

    low, high = percentile(0.15), percentile(0.82)
    if high <= low:
        raise ValueError("crystal plate field has no contrast")

    def to_linear(value):
        value /= 255.0
        return value / 12.92 if value <= 0.04045 else ((value + 0.055) / 1.055) ** 2.4

    def to_srgb(value):
        value = min(1.0, value)
        return round(255 * (12.92 * value if value <= 0.0031308 else 1.055 * value ** (1 / 2.4) - 0.055))

    plate = albedo.crop(tile_bounds(PROBE_SLOT))
    pixels, scores, weights = plate.load(), field.load(), mask.load()
    for row in range(TILE_SIZE):
        for column in range(TILE_SIZE):
            if not weights[column, row]:
                continue
            score = min(1.0, max(0.0, (scores[column, row] - low) / (high - low)))
            shadow_to_light = score * score * (3 - 2 * score)
            tint = 0.16 + 0.99 * shadow_to_light
            pixel = pixels[column, row]
            pixels[column, row] = (*[to_srgb(to_linear(value) * tint) for value in pixel[:3]], pixel[3])
    atlas = albedo.copy()
    atlas.paste(plate, tile_bounds(PROBE_SLOT)[:2])
    source = folder / "albedo_fixed_contrast.png"
    atlas.save(resources / source)
    descriptor = folder / "T_albedo_fixed_contrast.json"
    write_json(resources / descriptor, {
        **atlas_descriptor, "name": "Crystal plate fixed contrast", "source": source.as_posix(),
    })
    return descriptor


def main():
    parser = argparse.ArgumentParser(description="Bake a shared-UV crystal detail-normal comparison")
    parser.add_argument("--normal-atlas", type=Path, required=True)
    parser.add_argument("--source-mtg", type=Path, required=True)
    parser.add_argument("--source-res", type=Path, required=True)
    parser.add_argument("--color", default="c040")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    resources = (root / read_json(root / "config/config.json")["resourcePath"]).resolve()
    scene_path = resources / f"Maps/SC_dye_lod/SC_dye_lod_{args.color}.json"
    scene = read_json(scene_path)
    mesh_object = next(obj for obj in scene["objects"] if obj["type"] == "mesh")
    mesh = read_json(resources / mesh_object["modelPath"])

    shared = OUTPUT / "detail_shared"
    (resources / shared).mkdir(parents=True, exist_ok=True)
    base_path = "Maps/SC_dye_lod/Textures/T_dye_base_atlas.json"
    base_descriptor = read_json(resources / base_path)
    base = Image.open(resources / base_descriptor["source"]).convert("RGBA")
    normal_atlas = Image.open(args.normal_atlas).convert("RGB")
    if base.size != normal_atlas.size or base.size != (4 * TILE_SIZE, 2 * TILE_SIZE):
        raise ValueError("expected the matching 4x2 dye atlas")
    if base.crop(tile_bounds(PROBE_SLOT)).getbbox():
        raise ValueError("probe needs the unused last tile of the shared atlas")
    base.paste(base.crop(tile_bounds(SOURCE_SLOT)), tile_bounds(PROBE_SLOT)[:2])
    base.save(resources / shared / "albedo.png")
    base_descriptor["name"] = "Crystal detail probe albedo"
    base_descriptor["source"] = (shared / "albedo.png").as_posix()
    albedo_path = shared / "T_albedo.json"
    write_json(resources / albedo_path, base_descriptor)
    mesh_path = shared / "body_detail_probe.glb"
    changed, plate_mask = relocate_probe_uv(resources / mesh["modelDataPath"], resources / mesh_path, 4, 2)
    plate_mask.save(resources / shared / "plate_mask.png")

    material = next(item for item in ElementTree.parse(args.source_mtg).iter("Material")
                    if item.get("Name") == "b_f_5004a_2")
    params = {item.tag: item.attrib["Value"] for item in material.find("ParamTable")}
    base_normal = Image.open(args.source_res / params["NormalMap"]).convert("RGBA")
    detail_normal = Image.open(args.source_res / params["DetailMap"]).convert("RGBA")
    strength = float(params["u_detail_intensity"])
    tiling = float(params.get("u_detail_tilling", 1))
    offset = tuple(float(params.get(f"u_detail_offset_{axis}", 0)) for axis in ("x", "y"))
    atlas = build_atlas(normal_atlas, "original")
    base_tile = bake_tile(base_normal, detail_normal, strength, tiling, offset, False)
    baked_tile = bake_tile(base_normal, detail_normal, strength, tiling, offset, True)
    atlas.paste(base_tile, tile_bounds(PROBE_SLOT)[:2])
    write_variant(resources, atlas, scene_path, "detail_base", mesh_path, albedo_path)
    atlas.paste(baked_tile, tile_bounds(PROBE_SLOT)[:2])
    write_variant(resources, atlas, scene_path, "detail_baked", mesh_path, albedo_path)
    roughness = write_pbr_probe(resources, shared, atlas.size, base_tile, baked_tile, 0)
    write_variant(resources, atlas, scene_path, "detail_roughness", mesh_path, albedo_path, roughness)
    metal = write_pbr_probe(resources, shared, atlas.size, base_tile, baked_tile, 166)
    write_variant(resources, atlas, scene_path, "detail_metallic", mesh_path, albedo_path, metal)
    gloss = write_pbr_probe(resources, shared, atlas.size, base_tile, baked_tile, 166, (0.08, 0.24))
    write_variant(resources, atlas, scene_path, "detail_gloss", mesh_path, albedo_path, gloss)
    stronger_tile = bake_tile(base_normal, detail_normal, strength * 1.75, tiling, offset, True)
    atlas.paste(stronger_tile, tile_bounds(PROBE_SLOT)[:2])
    write_variant(resources, atlas, scene_path, "detail_gloss_stronger", mesh_path, albedo_path, gloss)
    atlas.paste(Image.composite(stronger_tile, baked_tile, plate_mask), tile_bounds(PROBE_SLOT)[:2])
    plates = write_pbr_probe(resources, shared, atlas.size, base_tile, baked_tile,
                             166, (0.08, 0.24), plate_mask)
    write_variant(resources, atlas, scene_path, "detail_gloss_plates", mesh_path, albedo_path, plates)
    fixed_albedo = write_fixed_contrast(resources, shared, base, base_descriptor, stronger_tile, plate_mask)
    write_variant(resources, atlas, scene_path, "detail_fixed_contrast", mesh_path, fixed_albedo, plates)
    atlas.paste(baked_tile, tile_bounds(PROBE_SLOT)[:2])
    write_variant(resources, atlas, scene_path, "detail_fixed_only", mesh_path, fixed_albedo)
    print(f"{changed} target vertices; strength {strength}; scenes in {resources / OUTPUT}")


if __name__ == "__main__":
    main()
