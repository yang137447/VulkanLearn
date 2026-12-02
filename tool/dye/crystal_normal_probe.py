import argparse
import json
import math
import random
from pathlib import Path

from PIL import Image, ImageDraw


OUTPUT = Path("Generated/Dye/CrystalNormals")
TILE_SIZE = 512
FACET_SIZE = 20
NEUTRAL = (128, 128, 255)
MODES = ("original", "strong", "faceted", "contrast")
VIEWS = {"front": (0, 150, 112), "oblique": (20, 150, 112),
         "high_reference": (20, 205, 108)}


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")


def normal(pixel, strength):
    if pixel[:2] == NEUTRAL[:2]:
        return NEUTRAL
    horizontal, vertical = (channel / 127.5 - 1 for channel in pixel[:2])
    depth = math.sqrt(max(0.04, 1 - horizontal**2 - vertical**2))
    horizontal *= strength
    vertical *= strength
    length = math.sqrt(horizontal**2 + vertical**2 + depth**2)
    return tuple(round((component / length + 1) * 127.5)
                 for component in (horizontal, vertical, depth))


def contrast_normal(pixel):
    horizontal, vertical = (channel / 127.5 - 1 for channel in pixel[:2])
    slope = math.hypot(horizontal, vertical)
    if slope < 0.16:
        return pixel
    angle_step = math.tau / 8
    angle = round(math.atan2(vertical, horizontal) / angle_step) * angle_step
    tilt = min(0.94, max(0.82, slope))
    return tuple(round((component + 1) * 127.5)
                 for component in (tilt * math.cos(angle), tilt * math.sin(angle),
                                   math.sqrt(1 - tilt**2)))


def facet_tile(tile, contrast):
    rng = random.Random(5004)
    facet_size = 16 if contrast else FACET_SIZE
    jitter = 5 if contrast else 7
    edges = [*range(0, TILE_SIZE, facet_size), TILE_SIZE]
    grid = [[(column + (rng.randint(-jitter, jitter) if 0 < column < TILE_SIZE else 0),
              row + (rng.randint(-jitter, jitter) if 0 < row < TILE_SIZE else 0))
             for column in edges] for row in edges]
    result = Image.new("RGB", tile.size, NEUTRAL)
    draw = ImageDraw.Draw(result)
    for row in range(len(edges) - 1):
        for column in range(len(edges) - 1):
            upper_left, upper_right = grid[row][column:column + 2]
            lower_left, lower_right = grid[row + 1][column:column + 2]
            triangles = ((upper_left, upper_right, lower_right), (upper_left, lower_right, lower_left))
            if rng.getrandbits(1):
                triangles = ((upper_left, upper_right, lower_left), (upper_right, lower_right, lower_left))
            for triangle in triangles:
                center = tuple(sum(point[axis] for point in triangle) // 3 for axis in (0, 1))
                pixel = tile.getpixel(center)
                draw.polygon(triangle, fill=contrast_normal(pixel) if contrast else pixel)
    return result


def build_atlas(source, mode):
    result = Image.new("RGB", source.size, NEUTRAL)
    for top in range(0, source.height, TILE_SIZE):
        for left in range(0, source.width, TILE_SIZE):
            tile = source.crop((left, top, left + TILE_SIZE, top + TILE_SIZE))
            if tile.getextrema()[:2] == ((128, 128), (128, 128)):
                continue
            pixels = tile.load()
            strength = 1.0 if mode == "original" else 2.5
            tile.putdata([normal(pixels[column, row], strength)
                          for row in range(tile.height) for column in range(tile.width)])
            if mode in ("faceted", "contrast"):
                tile = facet_tile(tile, mode == "contrast")
            result.paste(tile, (left, top))
    return result


def build_variant(resources, source, scene_path, mode):
    write_variant(resources, build_atlas(source, mode), scene_path, mode)


def write_variant(resources, atlas, scene_path, mode, probe_mesh=None, probe_albedo=None, probe_pbr=None):
    folder = resources / OUTPUT / mode
    folder.mkdir(parents=True, exist_ok=True)
    asset_prefix = OUTPUT / mode
    atlas.save(folder / "normals.png")
    write_json(folder / "T_normals.json", {
        "type": "texture", "name": f"Crystal normals {mode}",
        "source": (asset_prefix / "normals.png").as_posix(),
        "colorSpace": "linear", "mipmaps": False, "filter": "nearest", "wrapMode": "clamp",
    })

    scene = read_json(scene_path)
    mesh_object = next(obj for obj in scene["objects"] if obj["type"] == "mesh")
    mesh = read_json(resources / mesh_object["modelPath"])
    if probe_mesh:
        mesh["modelDataPath"] = probe_mesh.as_posix()
    for slot in mesh["materialSlots"]:
        if slot["name"] == "skin":
            continue
        material = read_json(resources / slot["materialInstancePath"])
        material.setdefault("macros", {})["USE_NORMAL_MAP"] = 1
        material["textures"]["normalMap"] = (asset_prefix / "T_normals.json").as_posix()
        if probe_albedo:
            material["textures"]["albedoMap"] = probe_albedo.as_posix()
        if probe_pbr:
            if material["parameters"]["u_pbrFactors"][:3] != [0.6, 0.0, 1.0]:
                raise ValueError("probe PBR atlas does not match the non-crystal material defaults")
            material["macros"]["USE_PBR_MAP"] = 1
            material["textures"]["pbrParamMap"] = probe_pbr.as_posix()
        filename = f'MI_{slot["name"]}.json'
        write_json(folder / filename, material)
        slot["materialInstancePath"] = (asset_prefix / filename).as_posix()
    write_json(folder / "SM_crystal_normal_probe.json", mesh)
    mesh_object["modelPath"] = (asset_prefix / "SM_crystal_normal_probe.json").as_posix()
    scene["description"] = "谪星水晶法线对照：仅验证法线造成的切面感，不是 G66 验收场景。"
    scene["objects"].append({
        "type": "directionalLight", "name": "Fixed crystal key",
        "position": [0, 100, 0], "rotation": [-25, -20, 0],
        "color": [1, 1, 1], "intensity": 2, "intensityUnit": "lux",
    })
    camera = next(obj for obj in scene["objects"] if obj["type"] == "camera")
    for view, (degrees, camera_height, target_height) in VIEWS.items():
        angle = math.radians(degrees)
        camera["position"] = [215 * math.sin(angle), camera_height, 215 * math.cos(angle)]
        camera["rotation"] = [0, degrees, 0]
        camera["look_at"] = [0, target_height, 0]
        scene["name"] = f"Crystal normals {mode} {view}"
        write_json(folder / f"SC_crystal_{view}.json", scene)


def main():
    parser = argparse.ArgumentParser(description="Build a VulkanLearn normal-only crystal A/B fixture")
    parser.add_argument("--normal-atlas", type=Path, required=True)
    parser.add_argument("--color", default="c040")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    resources = (root / read_json(root / "config/config.json")["resourcePath"]).resolve()
    source = Image.open(args.normal_atlas).convert("RGB")
    scene = resources / f"Maps/SC_dye_lod/SC_dye_lod_{args.color}.json"
    with Image.open(resources / "Maps/SC_dye_lod/Source/Textures/T_dye_base_atlas.png") as base:
        if base.size != source.size or any(extent % TILE_SIZE for extent in source.size):
            parser.error("normal atlas must match the preview base atlas and its 512px tile layout")
    for mode in MODES:
        build_variant(resources, source, scene, mode)
    print(resources / OUTPUT)


if __name__ == "__main__":
    main()
