#!/usr/bin/env python3
"""Regenerate derived rod smoke scenes at selected simulation guide counts.

The tracked acceptance scenes under `Maps/SC_tressfx_rod_validation/` simulate 2000 guides
with body-mesh SDF contact, which is slow to iterate on. The cheap variants used for smoke
checks carry fewer guides and drop the SDF proxy, and they live in the gitignored
`Generated/Validation/` tree, so a fresh clone cannot run them. This script rebuilds the
whole family from the tracked sources.

Two derived artefacts per guide count:
  Generated/Validation/TF_female_rod_v3_<N>.json    groom descriptor restricted to N guides
  Generated/Validation/SC_rod_v3_capsules_<N>.json  scene with capsule contacts only

Dropping `hairCollision.mesh` is what selects the non-SDF pipeline, so these scenes
isolate the capsule contact path. They are smoke/iteration scenes, NOT acceptance gates;
the gates are the tracked `SC_tressfx_rod_{static,animated}.json` and
`SC_tressfx_rod_sdf_{static,animated}.json`.

With `--variant sdf-animated`, keep the tracked animated SDF-only scene and vary
the simulated guide budget. With `--variant capsules-animated`, use the same
animation and camera, but substitute the tracked animated scene's capsules
for the SDF proxy. Every variant renders the complete groom. `--simulation-off`
keeps the bound, skinned groom but disables dynamic simulation for a control run.

Usage:
  python tool/hair/generate_rod_validation_scenes.py --resource-root ../VukanLearnResources
  python tool/hair/generate_rod_validation_scenes.py --resource-root ... \
      --variant sdf-animated --guide-counts 32 64 128 256
"""
import argparse
import copy
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from validate_scene_schema import check, load_schema

DEFAULT_GUIDE_COUNTS = (16, 32, 64, 128, 200, 400, 800, 1000, 1200, 1400, 1600, 1800, 2000)
ROD_OBJECT = "Female_rod_validation"
OUTPUT_DIR = Path("Generated/Validation")

# Pinned so a smoke scene cannot drift onto another solver just because the tracked
# descriptor changed; these are the values the measured baselines were taken with.
PINNED_DEFAULTS = {
    "enabled": True,
    "backend": "gpu",
    "solver": "cosseratImplicitV3",
    "solverProfile": "effectiveBundleV1",
}


def build_mesh_descriptor(tracked, count):
    descriptor = copy.deepcopy(tracked)
    descriptor["name"] = "rod v3 %d guides" % count
    descriptor["description"] = (
        "派生冒烟资产：真实 Female groom 中选取 %d 根模拟 guide，每根 32 点，保留完整渲染发丝。"
        "求解器固定为 cosseratImplicitV3，接触由场景配置。由 "
        "tool/hair/generate_rod_validation_scenes.py 从 Maps/SC_tressfx_rod_validation/ 的受版本"
        "描述符生成，仅用于快速冒烟；验收场景是 Maps 下那四个受版本控制的场景。" % count)
    descriptor["simulationGuideCount"] = count
    descriptor["simulationDefaults"] = copy.deepcopy(PINNED_DEFAULTS)
    return descriptor


def rod_placement(scene):
    placements = [entry for entry in scene.get("objects", []) if entry.get("name") == ROD_OBJECT]
    if len(placements) != 1:
        raise ValueError("expected exactly one scene object named " + ROD_OBJECT)
    return placements[0]


def build_scene(tracked, count, mesh_path, variant, animated_capsules=None, simulation_off=False):
    scene = copy.deepcopy(tracked)
    entry = rod_placement(scene)
    entry["modelPath"] = mesh_path.as_posix()
    collision = entry["tressfx"]["hairCollision"]
    if variant == "capsules-animated":
        if not animated_capsules:
            raise ValueError("the tracked animated collision source carries no capsules")
        collision = {"capsules": copy.deepcopy(animated_capsules)}
        entry["tressfx"]["hairCollision"] = collision
        contact = "动画胶囊接触，与 SDF 对照使用同一角色和相机"
    elif variant == "capsules":
        if not collision.get("capsules"):
            raise ValueError("the tracked scene carries no capsules")
        collision.pop("mesh", None)
        contact = "仅胶囊接触"
    else:
        if not collision.get("mesh") or collision.get("capsules"):
            raise ValueError("the tracked animated scene must use SDF-only contact")
        contact = "动画 SDF 接触，沿用原场景的角色、碰撞代理和相机"
    scene["name"] = "rod v3 %d guides, %s" % (count, variant)
    scene["description"] = (
        "派生冒烟场景：%d 根模拟 guide，保留完整发丝渲染，%s。"
        "用于快速迭代，不是验收场景。由 tool/hair/generate_rod_validation_scenes.py 生成。"
        % (count, contact))
    if simulation_off:
        entry["tressfx"]["simulation"]["mode"] = "off"
        scene["name"] += ", simulation off"
        scene["description"] = "关闭动力学的蒙皮渲染对照。" + scene["description"]
    return scene, collision


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--resource-root", type=Path, required=True)
    parser.add_argument("--variant",
                        choices=("capsules", "sdf-animated", "capsules-animated"),
                        default="capsules")
    parser.add_argument("--guide-counts", type=int, nargs="*", default=None)
    parser.add_argument("--simulation-off", action="store_true")
    parser.add_argument("--report", type=Path, default=None,
                        help="optional JSON report of what was written")
    options = parser.parse_args()

    resources = options.resource_root.resolve()
    case_root = resources / "Maps/SC_tressfx_rod_validation"
    tracked_mesh_path = case_root / "Meshes/TF_female_rod_validation.json"
    tracked_scene_path = case_root / (
        "SC_tressfx_rod_static.json" if options.variant == "capsules"
        else "SC_tressfx_rod_sdf_animated.json")
    for path in (tracked_mesh_path, tracked_scene_path):
        if not path.is_file():
            raise SystemExit("missing tracked source: %s" % path)

    tracked_mesh = json.loads(tracked_mesh_path.read_text(encoding="utf-8"))
    tracked_scene = json.loads(tracked_scene_path.read_text(encoding="utf-8"))
    animated_capsules = None
    if options.variant == "capsules-animated":
        capsule_source = case_root / "SC_tressfx_rod_animated.json"
        animated_scene = json.loads(capsule_source.read_text(encoding="utf-8"))
        animated_capsules = rod_placement(animated_scene)["tressfx"]["hairCollision"]["capsules"]
    scene_schema = load_schema("scene.schema.json")
    counts = options.guide_counts if options.guide_counts else list(DEFAULT_GUIDE_COUNTS)
    if any(count <= 0 for count in counts):
        parser.error("guide counts must be positive")
    records = []
    for count in counts:
        mesh = build_mesh_descriptor(tracked_mesh, count)
        scene_variant = options.variant.replace("-", "_")
        mesh_variant = "" if options.variant == "capsules" else scene_variant + "_"
        mesh_rel = OUTPUT_DIR / ("TF_female_rod_v3_%s%d.json" % (mesh_variant, count))
        scene, collision = build_scene(
            tracked_scene, count, mesh_rel, options.variant, animated_capsules,
            options.simulation_off)
        problems = check(scene, scene_schema, scene_schema)
        if problems:
            raise RuntimeError("Scene schema rejected guide count %d: %s" % (count, problems))

        mesh_path = resources / mesh_rel
        suffix = "_off" if options.simulation_off else ""
        scene_path = resources / OUTPUT_DIR / (
            "SC_rod_v3_%s_%d%s.json" % (scene_variant, count, suffix))
        mesh_path.parent.mkdir(parents=True, exist_ok=True)
        mesh_path.write_text(json.dumps(mesh, ensure_ascii=False, indent=2) + "\n",
                             encoding="utf-8", newline="\n")
        scene_path.write_text(json.dumps(scene, ensure_ascii=False, indent=2) + "\n",
                              encoding="utf-8", newline="\n")
        records.append({"guideCount": count,
                        "mesh": str(mesh_path.relative_to(resources)),
                        "scene": str(scene_path.relative_to(resources)),
                        "capsules": len(collision.get("capsules", [])),
                        "hasSdf": bool(collision.get("mesh")),
                        "simulationEnabled": not options.simulation_off,
                        "schemaProblems": problems})
        print("wrote %s and %s" % (mesh_path.name, scene_path.name))

    if options.report:
        options.report.parent.mkdir(parents=True, exist_ok=True)
        options.report.write_text(json.dumps({"records": records}, ensure_ascii=False, indent=2) + "\n",
                                  encoding="utf-8", newline="\n")
    print("\n%d guide-count variants refreshed under %s"
          % (len(counts), resources / OUTPUT_DIR))
    return 0


if __name__ == "__main__":
    sys.exit(main())
