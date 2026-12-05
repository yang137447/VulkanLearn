"""Measure read-only sparse tile proposals on actual deferred buffers."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import runpy
from statistics import median

from PIL import Image, ImageChops


HELPERS = runpy.run_path(str(Path(__file__).with_name("validate-surfel-geometric-light.py")))
ZONES = HELPERS["ZONES"]
TILE = 16
SIZES = ((960, 544), (1280, 720))


def encode(value):
    linear = value / 16
    return round(255 * (12.92 * linear if linear < 0.0031308 else 1.055 * linear ** (1 / 2.4) - 0.055))


CODES = tuple(encode(value) for value in range(17))


def analyze(proposals, reference, mode):
    width, height = reference.size
    misses, eligible, edges = reference.split()
    edge_misses = ImageChops.darker(misses, edges)
    found = {"nominees": 0, "doubleTiles": 0, "missingTiles": 0, "zeroNominationMissingTiles": 0,
             "missingPixels": 0, "zeroNominationMissingPixels": 0,
             "edgeMissingPixels": 0, "zeroNominationEdgeMissingPixels": 0,
             "probes": 0, "eligiblePixels": 0, "edgePixels": 0, "falsePositiveNominees": 0}
    offsets = (6, 14) if mode == 126 else (2, 6, 10, 14)
    for top in range(80, height, TILE):
        for left in range(0, width, TILE):
            bounds = (left, top, min(left + TILE, width), min(top + TILE, height))
            rgb = proposals.getpixel((left, top))
            marker = tuple(min(range(17), key=lambda value: abs(CODES[value] - channel)) for channel in rgb)
            if any(abs(CODES[value] - channel) > 2 for value, channel in zip(marker, rgb)):
                raise ValueError(f"Invalid proposal marker at {left},{top}: {rgb}")
            first, second, probe_count = marker
            found["probes"] += probe_count
            if (second and (not first or second <= first)) or int(bool(first)) + int(bool(second)) > probe_count:
                raise ValueError(f"Invalid proposal slots: {marker}")
            for probe in (first, second):
                if probe:
                    column = left + 2 + 4 * ((probe - 1) % 4)
                    row = top + 2 + 4 * ((probe - 1) // 4)
                    if (column >= width or row >= height or column - left not in offsets or row - top not in offsets
                            or eligible.getpixel((column, row)) < 250):
                        raise ValueError(f"Nominee {column},{row} is not an eligible probe")
                    found["falsePositiveNominees"] += misses.getpixel((column, row)) < 250
            expected_probes = sum(eligible.getpixel((col, row)) >= 250
                                  for row in (top + offset for offset in offsets) if row < bounds[3]
                                  for col in (left + offset for offset in offsets) if col < bounds[2])
            if probe_count != expected_probes:
                raise ValueError(f"Probe eligibility does not match reference at {left},{top}")
            missing = sum(misses.crop(bounds).histogram()[250:])
            missing_edges = sum(edge_misses.crop(bounds).histogram()[250:])
            found["nominees"] += bool(first) + bool(second)
            found["doubleTiles"] += bool(second)
            found["missingTiles"] += bool(missing)
            found["missingPixels"] += missing
            found["edgeMissingPixels"] += missing_edges
            found["edgePixels"] += sum(edges.crop(bounds).histogram()[250:])
            found["eligiblePixels"] += sum(eligible.crop(bounds).histogram()[250:])
            if not first:
                found["zeroNominationMissingTiles"] += bool(missing)
                found["zeroNominationMissingPixels"] += missing
                found["zeroNominationEdgeMissingPixels"] += missing_edges
    if not found["eligiblePixels"] or not found["edgePixels"]:
        raise ValueError("Fixture did not exercise both receiver geometry and depth edges")
    if found["falsePositiveNominees"]:
        raise ValueError("An empty-cell or exact proposal had a covered receiver")
    return found


def exercise(root, game, output, screenshots, case, scene, blocks, pose, size, stamp):
    tag = f"{case}-{size[0]}x{size[1]}"
    expected, commands = {}, []
    modes = (123, 126, 124)
    for mode in modes:
        name = f"surfel_tile_{stamp}_{tag}_{mode}.bmp"
        expected[name] = pose
        commands.extend((f"debugview {mode}", "camera get", "camera get", ZONES["pose_command"](pose, name)))
    log = ZONES["run_game"](root, game, output, tag, commands, 100, 135, 0, 2, scene=scene)
    ready = HELPERS["publications"](log, blocks)
    if ready[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected))):
        raise ValueError("Capture started before the static receiver cache was resident")
    ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=False)
    images = {}
    for mode, name in zip(modes, expected):
        with Image.open(screenshots / name) as source:
            image = source.convert("RGB")
        if image.size != size:
            raise ValueError(f"{tag} size mismatch: got {image.size}")
        image.save(output / f"{tag}-{mode}.png")
        images[mode] = image
    reports = {mode: analyze(images[mode], images[124], mode) for mode in (123, 126)}
    for mode, stats in reports.items():
        if case == "sponza" and (not stats["nominees"] or not stats["edgeMissingPixels"]):
            raise ValueError(f"Sponza mode {mode} did not exercise nominations and uncovered depth edges")
        print(f"{tag} mode {mode}: {stats['nominees']} nominations below HUD", flush=True)
    return {"coverage": reports}


def profile(root, game, output, case, scene, blocks, pose, size):
    results = {}
    at_pose = "camera pose " + " ".join(map(str, pose))
    for mode in (125, 126):
        tag = f"{case}-{size[0]}x{size[1]}-profile-{mode}"
        log = ZONES["run_game"](root, game, output, tag, (at_pose, f"debugview {mode}"),
                                28, 145, 0, 2, validation=False, scene=scene)
        ready = HELPERS["publications"](log, blocks)
        active = False
        samples = {}
        for line in log.splitlines():
            if re.search(rf"Debug view mode set to {mode}\b", line):
                active = True
            if not active or not line.startswith("[GPU_RAW] "):
                continue
            row = json.loads(line.removeprefix("[GPU_RAW] "))
            frame = row["renderFrame"]
            if 60 <= frame < 120 and row["worldGeneration"] == 1 and row["submitEpoch"] > int(ready[-1][2]) + 6:
                if frame in samples:
                    raise ValueError(f"{tag}: duplicate render frame {frame}")
                samples[frame] = {entry["name"]: entry["ms"] for entry in row["passes"]}
        if set(samples) != set(range(60, 120)):
            raise ValueError(f"{tag}: expected 60 settled frames")
        results[mode] = {}
        for name in ("deferredLighting", "geometry"):
            values = sorted(sample[name] for sample in samples.values())
            if values[0] <= 0:
                raise ValueError(f"{tag}: invalid GPU timing for {name}")
            results[mode][name] = {"p50": median(values), "p95": values[56]}
    return {"gpuPassMs": results, "deltaP50Ms": results[126]["deferredLighting"]["p50"] -
            results[125]["deferredLighting"]["p50"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/surfel-tile-gbuffer-fast")
    parser.add_argument("--case", choices=("door", "sponza"))
    parser.add_argument("--no-profile", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    config_path = root / "config/config.json"
    original = config_path.read_bytes()
    config = json.loads(original)
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    screenshots = root / config["resourcePath"] / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    door_scene, door_blocks, door_poses = HELPERS["FIXTURES"]["door"]
    cases = {"door": (door_scene, door_blocks, door_poses["door-cross"]),
             "sponza": (ZONES["SCENE"], 4, ZONES["POSES"][0])}
    results = {}
    active_config = original
    try:
        for size in SIZES:
            if config_path.read_bytes() != active_config:
                raise ValueError("Runtime config was independently edited during validation")
            config["windowSize"] = size
            active_config = (json.dumps(config, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
            config_path.write_bytes(active_config)
            for case in (args.case,) if args.case else cases:
                scene, blocks, pose = cases[case]
                stats = exercise(root, game, output, screenshots, case, scene, blocks, pose, size, stamp)
                if not args.no_profile:
                    stats["profile"] = profile(root, game, output, case, scene, blocks, pose, size)
                results[f"{case}-{size[0]}x{size[1]}"] = stats
    finally:
        if config_path.read_bytes() == active_config:
            config_path.write_bytes(original)
        else:
            print("Runtime config changed externally; original bytes not restored")
    (output / "validation.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
