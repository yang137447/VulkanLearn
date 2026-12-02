import argparse
import json
from pathlib import Path


TREAD = "M_Wheel_Tread"
ATTRIBUTES = ("v", "vt", "vn")
BASELINE = Path("Maps/SC_car_showcase")
PREVIEW = Path("Maps/SC_car_showcase_tire_instanced")


def write_text(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def write_json(path, value):
    write_text(path, json.dumps(value, ensure_ascii=False, indent=2) + "\n")


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def split_obj(source):
    attributes = {kind: [] for kind in ATTRIBUTES}
    sections = {}
    material = None
    for line in source.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[0] in attributes:
            attributes[fields[0]].append(line)
        elif fields[0] == "usemtl":
            material = fields[1]
        elif fields[0] == "f":
            face = [tuple(map(int, item.split("/"))) for item in fields[1:]]
            if material is None or any(len(item) != 3 or min(item) < 1 for item in face):
                raise ValueError(f"Expected positive position/UV/normal face indices in {source}")
            sections.setdefault(material, []).append(face)
    return attributes, sections


def write_mesh(root, descriptor, name, attributes, sections):
    model_path = PREVIEW / "Source" / f"{name}.obj"
    used = {kind: set() for kind in ATTRIBUTES}
    for faces in sections.values():
        for face in faces:
            for vertex in face:
                for kind, index in zip(ATTRIBUTES, vertex):
                    used[kind].add(index)

    lines = [f"o {name}"]
    remap = {}
    for kind in ATTRIBUTES:
        source_indices = sorted(used[kind])
        remap[kind] = {index: offset for offset, index in enumerate(source_indices, 1)}
        lines.extend(attributes[kind][index - 1] for index in source_indices)
    for material, faces in sections.items():
        lines.append(f"usemtl {material}")
        for face in faces:
            tokens = ["/".join(str(remap[kind][index]) for kind, index in zip(ATTRIBUTES, vertex))
                      for vertex in face]
            lines.append("f " + " ".join(tokens))
    write_text(root / model_path, "\n".join(lines) + "\n")

    mesh_path = PREVIEW / "Meshes" / f"{name}.json"
    write_json(root / mesh_path, {
        **descriptor,
        "name": name,
        "modelDataPath": model_path.as_posix(),
        "materialSlots": [slot for slot in descriptor["materialSlots"] if slot["name"] in sections],
    })
    return mesh_path.as_posix()


def use_preview_body_materials(root, scene):
    paint_path = PREVIEW / "Materials" / "MI_car_preview_paint.json"
    write_json(root / paint_path, {
        "name": "Tire Preview Blue Metallic Paint",
        "type": "materialInstance",
        "material": "shader/glsl/M_pbr.json",
        "parameters": {
            "u_tintColor": [0.0, 0.309914, 1.0, 1.0],
            "u_pbrFactors": [0.340909, 1.0, 1.0, 0.0],
        },
    })
    glass_path = PREVIEW / "Materials" / "MI_car_preview_glass.json"
    write_json(root / glass_path, {
        "name": "Tire Preview Tinted Glass",
        "type": "materialInstance",
        "material": "shader/glsl/M_pbr.json",
        "renderStateOverrides": {"renderMode": "TransparentAlphaBlend"},
        "parameters": {
            "u_tintColor": [0.04, 0.06, 0.09, 0.28],
            "u_pbrFactors": [0.12, 0.0, 1.0, 0.0],
        },
    })
    body = next(item for item in scene["objects"] if item["name"] == "SM_car_main")
    descriptor = read_json(root / body["modelPath"])
    overrides = {"M_Carpaint": paint_path, "M_Glass_Light": glass_path}
    for slot in descriptor["materialSlots"]:
        if slot["name"] in overrides:
            slot["materialInstancePath"] = overrides[slot["name"]].as_posix()
    body_path = PREVIEW / "Meshes" / "SM_car_preview_body.json"
    write_json(root / body_path, {**descriptor, "name": "SM_car_preview_body"})
    body["modelPath"] = body_path.as_posix()


def write_mirrored_tire_material(root, descriptor):
    slot = next(slot for slot in descriptor["materialSlots"] if slot["name"] == TREAD)
    material = read_json(root / slot["materialInstancePath"])
    material["name"] = "Tire Preview Mirrored Tread"
    material.setdefault("renderStateOverrides", {})["cullMode"] = "None"
    material.setdefault("macros", {})["USE_AUTHORED_NORMAL_ORIENTATION"] = 1
    path = PREVIEW / "Materials" / "MI_car_preview_tread.json"
    write_json(root / path, material)
    return path.as_posix()


def build_preview(root):
    scene = read_json(root / BASELINE / "SC_car_showcase.json")
    use_preview_body_materials(root, scene)
    wheels = [item for item in scene["objects"] if item["name"].startswith("SM_car_wheel_")]
    if {wheel["name"][-2:] for wheel in wheels} != {"fl", "fr", "bl", "br"} or len(wheels) != 4:
        raise ValueError("Expected exactly four named Car Showcase wheels")

    placements = {}
    tread_meshes = {}
    for wheel in wheels:
        corner = wheel["name"][-2:]
        if any(wheel.get("rotation", [0, 0, 0])):
            raise ValueError("Preview requires the baseline wheels to have identity rotations")
        scale = list(wheel["scale"])
        if corner.endswith("r"):
            scale[0] = -scale[0]
        placements[corner] = {
            "position": wheel["position"],
            "rotation": [0, 0, 0, 1],
            "scale": scale,
        }
        descriptor = read_json(root / wheel["modelPath"])
        attributes, sections = split_obj(root / descriptor["modelDataPath"])
        tread = sections.pop(TREAD)
        wheel["name"] += "_hardware"
        wheel["modelPath"] = write_mesh(root, descriptor, wheel["name"], attributes, sections)
        if corner.endswith("l"):
            material_path = write_mirrored_tire_material(root, descriptor)
            slot = next(slot for slot in descriptor["materialSlots"] if slot["name"] == TREAD)
            slot["materialInstancePath"] = material_path
            tread_meshes[corner] = write_mesh(
                root, descriptor, f"SM_car_tire_{corner}", attributes, {TREAD: tread})

    axle_objects = []
    for axle, left, right in (("front", "fl", "fr"), ("rear", "bl", "br")):
        tread_mesh = tread_meshes[left]
        instance_path = PREVIEW / "Meshes" / f"VEG_car_tires_{axle}.json"
        write_json(root / instance_path, {
            "version": 1,
            "mesh": tread_mesh,
            "instances": [placements[left], placements[right]],
        })
        axle_objects.append({
            "name": f"Car_Tires_Instanced_{axle}",
            "type": "mesh",
            "modelPath": tread_mesh,
            "instancesPath": instance_path.as_posix(),
            "position": [0, 0, 0],
            "rotation": [0, 0, 0],
            "scale": [1, 1, 1],
        })
    scene["objects"][1:1] = axle_objects
    camera = next(item for item in scene["objects"] if item["type"] == "camera")
    camera["exposure"]["ev100"] = 10.0
    scene["name"] = "Car Showcase — Mirrored Tires by Axle"
    scene["description"] = (
        "四轮胎实例化验证：前后轴分别使用原左胎网格，右胎在局部 X 轴做负缩放镜像；"
        "每轴两个实例，胎体关闭剔除，不使用片元 discard。保留原车身几何、轮毂和刹车。"
        "车漆使用蓝色金属 DefaultLit，玻璃使用普通透明混合；两者仅用于预览。"
    )
    write_json(root / PREVIEW / "SC_car_showcase_tire_instanced.json", scene)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Build the isolated Car Showcase tire preview assets.")
    parser.add_argument("resource_root", type=Path)
    arguments = parser.parse_args()
    build_preview(arguments.resource_root)
