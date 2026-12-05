"""Measure geometric-normal GI lighting, leakage witnesses, and GPU pass cost."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import runpy
from statistics import median

from PIL import Image, ImageChops, ImageStat


ZONES = runpy.run_path(str(Path(__file__).with_name("validate-sponza-zones.py")))
PATHS = ZONES["PATH_HELPERS"]
CURTAIN = ZONES["SCENE"].replace(".json", "_left_receivers.json")
FIXTURES = {
    "thin": (PATHS["CASES"]["thin"][0], 2, {
        "baseline": (0, 170, 130, 0, 0, 129),
        "wall-low": (-30, 65, 132, -17, 0, 124),
        "wall-oblique": (70, 110, 165, 20, 0, 121),
        "grid-split": (9.5, 105, 154, 9.5, 0, 126),
    }),
    "door": (PATHS["CASES"]["door"][0], 2, {
        "baseline": (55, 190, 167, 55, 0, 166),
        "left-jamb": (-44, 80, 166, -37, 0, 149),
        "right-jamb": (44, 80, 171, 39, 0, 149),
        "door-cross": (25, 95, 171, -31, 0, 139),
    }),
    "curtain": (CURTAIN, 4, {
        "left": ZONES["POSES"][0],
        "edge-left": (-714, 152, -205, -564, 0, -354),
        "edge-right": (-706, 152, -205, -556, 0, -354),
        "center": ZONES["POSES"][1],
        "right": ZONES["POSES"][2],
        "gallery": ZONES["POSES"][3],
    }),
}
WITNESSES = {
    "thin": {"litFront": (0.5, 0.29), "blocked": (0.5, 0.5)},
    "door": {"litDoorway": (0.28, 0.5), "blocked": (0.74, 0.5)},
}


def publications(log, blocks):
    ready = ZONES["publications"](log)
    if len(ready) != blocks or {int(match[1]) for match in ready} != set(range(blocks)):
        raise ValueError(f"Expected {blocks} distinct resident blocks")
    return ready


def channel_max(image):
    red, green, blue = image.split()
    return ImageChops.lighter(red, ImageChops.lighter(green, blue))


def compare_pair(reference, candidate, output, label):
    crop = (0, 66, reference.width, reference.height)
    reference, candidate = reference.crop(crop), candidate.crop(crop)
    increase = channel_max(ImageChops.subtract(candidate, reference))
    decrease = channel_max(ImageChops.subtract(reference, candidate))
    difference = ImageChops.lighter(increase, decrease)
    gain, loss, absolute = (image.histogram() for image in (increase, decrease, difference))
    Image.merge("RGB", (decrease, increase, decrease)).point(
        lambda value: min(255, 4 * value)).save(output / f"{label}-delta.png")
    return {
        "changedPixels": sum(absolute[1:]),
        "changedPixelsAtLeast2": sum(absolute[2:]),
        "brighterPixelsAtLeast2": sum(gain[2:]),
        "darkerPixelsAtLeast2": sum(loss[2:]),
        "maxIncrease8bit": increase.getextrema()[1],
        "maxDecrease8bit": decrease.getextrema()[1],
    }


def measure_witnesses(reference, candidate, points):
    result = {}
    for label, (horizontal, vertical) in points.items():
        center_x = round(reference.width * horizontal)
        center_y = round(reference.height * vertical)
        bounds = (center_x - 8, center_y - 8, center_x + 9, center_y + 9)
        rows = {}
        for normal, image in (("material", reference), ("geometric", candidate)):
            pixels = image.crop(bounds)
            rows[normal] = {
                "redMean8bit": round(ImageStat.Stat(pixels).mean[0], 3),
                "maxChannel8bit": channel_max(pixels).getextrema()[1],
            }
        result[label] = rows
    return result


def capture_case(root, game, output, screenshots, stamp, case, scene, blocks, poses):
    expected, pairs, commands = {}, {}, []
    for label, pose in poses.items():
        pairs[label] = {}
        for normal, mode in (("material", 91), ("geometric", 119)):
            name = f"surfel_light_{stamp}_{case}_{label}_{normal}.bmp"
            expected[name] = pose
            pairs[label][normal] = name
            commands.extend((f"debugview {mode}", "camera get", "camera get",
                             ZONES["pose_command"](pose, name), "camera get", "camera get"))
    log = ZONES["run_game"](root, game, output, case, commands, 100, 130 + len(commands), 0, 2, scene=scene)
    ready = publications(log, blocks)
    frames = dict(PATHS["capture_identities"](log, expected, consecutive=False))
    cursor = ready[-1].end()
    results = {}
    for label, names in pairs.items():
        images = []
        for normal, mode in (("material", 91), ("geometric", 119)):
            name = names[normal]
            mode_set = re.search(rf"Debug view mode set to {mode}\b", log[cursor:])
            saved = ZONES["screenshot_index"](log, name)
            if not mode_set or cursor + mode_set.end() >= saved:
                raise ValueError(f"{name} captured without its resident cache and requested mode")
            cursor = saved
            with Image.open(screenshots / name) as source:
                image = source.convert("RGB")
            image.save(output / f"{case}-{label}-{normal}.png")
            images.append(image)
        results[label] = compare_pair(*images, output, f"{case}-{label}")
        results[label]["renderFrames"] = {normal: frames[name] for normal, name in names.items()}
        if label == "baseline" and case in WITNESSES:
            results[label]["witnesses"] = measure_witnesses(*images, WITNESSES[case])
    return results


def motion_case(root, game, output, screenshots, stamp, case, endpoints, count=48):
    scene, blocks, poses = FIXTURES[case]
    first, last = (poses[label] for label in endpoints)
    routes, commands = {}, []
    for mode in (91, 119, 121):
        commands.extend((f"debugview {mode}", "camera get", "camera get"))
        routes[mode] = {
            f"surfel_geometric_motion_{stamp}_{case}_{mode}_{index:02d}.bmp":
                PATHS["interpolate"](first, last, index, count) for index in range(count)
        }
        commands.extend(ZONES["pose_command"](pose, name) for name, pose in routes[mode].items())
    log = ZONES["run_game"](root, game, output, f"{case}-motion", commands, 100,
                            130 + len(commands), 0, 1, scene=scene)
    ready = publications(log, blocks)
    cursor = ready[-1].end()
    captures = {}
    for mode, expected in routes.items():
        mode_set = re.search(rf"Debug view mode set to {mode}\b", log[cursor:])
        if not mode_set or cursor + mode_set.end() >= ZONES["screenshot_index"](log, next(iter(expected))):
            raise ValueError(f"{case} motion capture did not start with resident blocks and mode {mode}")
        captures[mode] = PATHS["capture_identities"](log, expected)
        cursor = ZONES["screenshot_index"](log, next(reversed(expected)))

    def load_frame(mode, index):
        with Image.open(screenshots / captures[mode][index][0]) as image:
            return image.crop((0, 66, image.width, image.height)).convert("RGB")

    rows = []
    previous = None
    for index in range(count):
        reference, geometric, audit = (load_frame(mode, index) for mode in routes)
        red, green, blue = audit.split()
        mismatch, lit, skipped = (sum(band.histogram()[250:]) for band in (red, green, blue))
        if mismatch or not lit:
            raise ValueError(f"{case} frame {index}: gate mismatch={mismatch}, lit={lit}, skipped={skipped}")
        gain = channel_max(ImageChops.subtract(geometric, reference))
        loss = channel_max(ImageChops.subtract(reference, geometric))
        row = {
            "renderFrames": {mode: captures[mode][index][1] for mode in routes},
            "mismatchPixels": mismatch, "litPixels": lit, "skippedPixels": skipped,
            "brighterPixelsAtLeast2": sum(gain.histogram()[2:]),
            "darkerPixelsAtLeast2": sum(loss.histogram()[2:]),
            "maxIncrease8bit": gain.getextrema()[1], "maxDecrease8bit": loss.getextrema()[1],
        }
        if previous:
            for name, before, after in zip(("material", "geometric"), previous, (reference, geometric)):
                delta = channel_max(ImageChops.difference(before, after))
                row[f"{name}FrameDeltaPixelsAtLeast8"] = sum(delta.histogram()[8:])
        if index in (0, count // 2, count - 1):
            preview = Image.new("RGB", (reference.width, reference.height * 2))
            preview.paste(reference, (0, 0))
            preview.paste(geometric, (0, reference.height))
            preview.save(output / f"{case}-motion-{index:02d}.png")
        previous = reference, geometric
        rows.append(row)
    return rows


def profile(root, game, output):
    runs = []
    pose = "camera pose " + " ".join(map(str, ZONES["POSES"][0]))
    for index, mode in enumerate((122, 120, 120, 122)):
        label = f"profile-{index}-{mode}"
        log = ZONES["run_game"](root, game, output, label, (pose, f"debugview {mode}"),
                                28, 150, 0, 2, validation=False, scene=CURTAIN)
        ready = publications(log, 4)
        samples = {}
        active = False
        for line in log.splitlines():
            if re.search(rf"Debug view mode set to {mode}\b", line):
                active = True
            if not active or not line.startswith("[GPU_RAW] "):
                continue
            row = json.loads(line.removeprefix("[GPU_RAW] "))
            frame = row["renderFrame"]
            if 60 <= frame < 120 and row["worldGeneration"] == 1 and row["submitEpoch"] > int(ready[-1][2]) + 6:
                if frame in samples:
                    raise ValueError(f"Duplicate timing for render frame {frame}")
                samples[frame] = {entry["name"]: entry["ms"] for entry in row["passes"]}
        if set(samples) != set(range(60, 120)) or "Camera pose set:" not in log:
            raise ValueError(f"{label} is missing settled samples or the camera pose")
        passes = {}
        for name in ("deferredLighting", "geometry"):
            values = sorted(sample[name] for sample in samples.values())
            if values[0] <= 0:
                raise ValueError(f"{label} has invalid {name} timing")
            passes[name] = {"p50": median(values), "p95": values[56]}
        runs.append({"mode": mode, "sampleCount": len(samples), "gpuPassMs": passes})
    summary = {
        normal: {name: {percentile: median(run["gpuPassMs"][name][percentile]
                                           for run in runs if run["mode"] == mode)
                         for percentile in ("p50", "p95")} for name in ("deferredLighting", "geometry")}
        for normal, mode in (("eager", 122), ("gated", 120))
    }
    return {"runs": runs, "medianOfRunsMs": summary}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/surfel-geometric-gated")
    parser.add_argument("--only", choices=("still", "motion", "profile"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    config = json.loads((root / "config/config.json").read_bytes())
    screenshots = root / config["resourcePath"] / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    report = {}
    blockers = []
    if args.only in (None, "still"):
        lighting = {case: capture_case(root, game, output, screenshots, stamp, case, scene, blocks, poses)
                    for case, (scene, blocks, poses) in FIXTURES.items()}
        for case, points in WITNESSES.items():
            witnesses = lighting[case]["baseline"]["witnesses"]
            for label in points:
                for normal, measurement in witnesses[label].items():
                    if label == "blocked" and measurement["maxChannel8bit"] > 1:
                        blockers.append(f"{case} {normal}: blocked patch exceeds 1/255")
                    elif label != "blocked" and measurement["redMean8bit"] <= 5:
                        blockers.append(f"{case} {normal}: expected illuminated patch is missing")
        if not lighting["curtain"]["left"]["brighterPixelsAtLeast2"]:
            blockers.append("curtain left: no actual lighting gain")
        report["lighting"] = lighting
    if args.only in (None, "motion"):
        report["motion"] = {
            case: motion_case(root, game, output, screenshots, stamp, case, endpoints)
            for case, endpoints in (("door", ("left-jamb", "right-jamb")), ("curtain", ("edge-left", "edge-right")))
        }
        if not any(row["skippedPixels"] for rows in report["motion"].values() for row in rows):
            blockers.append("motion: no eligible pixel exercised the reconstruction gate")
    if args.only in (None, "profile"):
        report["profile"] = profile(root, game, output)
    report["failures"] = blockers
    summary = json.dumps(report, indent=2)
    report_path = output / (f"{args.only}.json" if args.only else "validation.json")
    report_path.write_text(summary + "\n", encoding="utf-8")
    print(report_path)
    if blockers:
        raise ValueError("; ".join(blockers))


if __name__ == "__main__":
    main()
