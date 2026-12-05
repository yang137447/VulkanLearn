"""Validate camera-activated Sponza receiver batches against the same frozen proxy."""

import argparse
from datetime import datetime
import json
from math import ceil
import os
from pathlib import Path
import re
import runpy

from PIL import Image, ImageChops


HELPERS = runpy.run_path(str(Path(__file__).with_name("validate-surfel-geometric-light.py")))
ZONES = HELPERS["ZONES"]
SCENE = "Generated/Validation/QA_sponza_gi_incremental.json"
FROZEN = SCENE.replace(".json", "_frozen.json")
EXPANDED = SCENE.replace(".json", "_expanded.json")
PLAYABLE = "Generated/Validation/QA_sponza_gi_playable.json"
GENERATED = "Generated/Validation/QA_sponza_gi_generated.json"
LEFT = ZONES["POSES"][0]
BAKED = re.compile(r"state=incremental-baked batch=(\d+) block=(\d+) inserted=(\d+) resident=(\d+) bytes=(\d+)")
PUBLISHED = re.compile(r"state=incremental-published block=(\d+) completedEpoch=(\d+) elapsedMs=(\d+) batch=(\d+)")

def validate_recycling(root, game, output):
    west = (-1100, 170, 5, -490, 75, 5)
    gallery = (-450, 490, -295, -800, 327, -370)
    commands = []
    for pose in (west, gallery, west):
        commands.extend(("camera pose " + " ".join(map(str, pose)), *(("camera get",) * 185)))
    os.environ["VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK"] = "auto"
    results = {}
    for label in ("fixed", "recycling"):
        os.environ["VULKANLEARN_SURFEL_TEST_NO_RECYCLING"] = "1" if label == "fixed" else "0"
        log = ZONES["run_game"](root, game, output, label, commands, 95, 95 + len(commands) + 24, 0, 2,
                                scene=PLAYABLE)
        publications = {int(match[4]) for match in PUBLISHED.finditer(log)}
        batches = [(match, int(evicted[1])) for match in BAKED.finditer(log)
                   if (evicted := re.match(r" source=generated evicted=(\d+)", log[match.end():]))]
        resident = 0
        evictions = 0
        inserted = 0
        route_positions = [match.start() for match in re.finditer(r"^camera pose ", log, re.MULTILINE)]
        if len(route_positions) != 3:
            raise ValueError(f"{label}: expected three route poses")
        leg_evictions = [0, 0, 0]
        upload_bytes = 0
        for batch, evicted in batches:
            if int(batch[1]) not in publications:
                continue
            count = int(batch[3])
            resident += count - evicted
            inserted += count
            evictions += evicted
            leg = sum(batch.start() >= position for position in route_positions)
            if leg:
                leg_evictions[leg - 1] += evicted
            upload_bytes += int(batch[5])
            if resident != int(batch[4]) or not 0 <= resident <= 128:
                raise ValueError(f"{label}: invalid resident budget")
        if (label == "fixed" and (evictions or inserted != 128)) or (
                label == "recycling" and (not all(leg_evictions[1:]) or inserted <= 128)):
            raise ValueError(f"{label}: route did not exercise a full pool and expected recycling")
        uploads = [tuple(map(int, match)) for match in re.findall(r"state=upload block=\d+ bytes=(\d+) epoch=(\d+)", log)]
        if (not uploads or any(not 0 < size <= 65536 for size, _ in uploads) or
                any(second[1] <= first[1] for first, second in zip(uploads, uploads[1:]))):
            raise ValueError(f"{label}: exceeded shared upload budget")
        intervals = []
        for line in log.splitlines():
            if line.startswith("[CPU_RAW] "):
                entry = json.loads(line.removeprefix("[CPU_RAW] "))
                if entry.get("phase") == "record-begin" and 110 <= entry["renderFrame"] < 625:
                    intervals.append(entry["renderFrameIntervalMs"])
        intervals.sort()
        if len(intervals) < 450:
            raise ValueError("Insufficient frame samples")
        results[label] = {"publishedInsertions": inserted, "evicted": evictions, "resident": resident,
                          "evictionsByLeg": leg_evictions, "publishedReplacementBytes": upload_bytes,
                          "frameIntervalMs": {f"p{level}": intervals[ceil(level * len(intervals) / 100) - 1]
                                              for level in (95, 99)}}
    (output / "recycling.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(results, indent=2))


def capture(root, game, output, screenshots, variant, stamp, generated=False):
    scene = GENERATED if generated else SCENE if variant == "incremental" else FROZEN
    dwell = 220 if generated else 45
    near = "camera pose " + " ".join(map(str, LEFT))
    first = f"incremental_{stamp}_{variant}_first.bmp"
    revisit = f"incremental_{stamp}_{variant}_return.bmp"
    markers = f"incremental_{stamp}_{variant}_markers.bmp"
    commands = ("debugview 91", near, *(("camera get",) * dwell), ZONES["pose_command"](LEFT, first),
                *(("camera get",) * 4),
                "camera pose -1110 165 60 -1600 165 60", *(("camera get",) * 20), near,
                *(("camera get",) * 30), ZONES["pose_command"](LEFT, revisit),
                *(("camera get",) * 4))
    if generated:
        commands += ("debugview 127", "camera get", "camera get", ZONES["pose_command"](LEFT, markers),
                     *(("camera get",) * 4))
    commands += (f"loadworld {ZONES['ORDINARY']}",)
    log = ZONES["run_game"](root, game, output, variant, commands, 95, 125 + len(commands), 0, 2, scene=scene)
    ready = HELPERS["publications"](log, 4)
    route = log.index(near)
    first_capture = ZONES["screenshot_index"](log, first)
    captures = ZONES["PATH_HELPERS"]["capture_identities"](log, {first: LEFT, revisit: LEFT}, consecutive=False)
    baked, published = list(BAKED.finditer(log)), list(PUBLISHED.finditer(log))
    if ready[-1].start() >= route:
        raise ValueError(f"{variant}: base cache not resident at route start")
    switch = re.search(r"World/graph transaction committed: generation=[2-9]\d*, scene=.*SC_screen_space_reflections", log)
    if not switch or "state=incremental-published" in log[switch.end():]:
        raise ValueError(f"{variant}: did not exercise the World switch")
    if variant == "incremental":
        if not baked or len(baked) != len(published):
            raise ValueError("Missing incremental bake/publication")
        if generated and log.count("source=generated") != len(baked):
            raise ValueError("A replacement did not originate from generated receivers")
        feedback_mode = os.environ.get("VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK")
        if feedback_mode in ("1", "tiles"):
            source = r" source=tiles emitted=[1-9]\d*" if feedback_mode == "tiles" else ""
            confirmed = re.search(r"state=incremental-feedback confirmed=([1-9]\d*) epoch=(\d+)" + source, log)
            if not confirmed or not route < confirmed.start() < baked[0].start():
                raise ValueError("No completed same-World depth feedback before activation")
        total = 0
        for index, (batch, publication) in enumerate(zip(baked, published), 1):
            batch_id, block, inserted, resident, _ = map(int, batch.groups())
            published_block, _, _, published_batch = map(int, publication.groups())
            total += inserted
            if (batch_id != index or resident != total or not 1 <= inserted <= 8 or total > 128 or
                    block != published_block or batch_id != published_batch or
                    not route < batch.start() < publication.start() < first_capture):
                raise ValueError("Incremental batch exceeded budget, was out of order or changed on revisit")
    elif baked or published:
        raise ValueError("Frozen source unexpectedly activated")
    uploads = [tuple(map(int, match)) for match in re.findall(r"state=upload block=(\d+) bytes=(\d+) epoch=(\d+)", log)]
    base_bytes = sum(map(int, re.findall(r"state=baked block=\d+ bytes=(\d+)", log)))
    extra_bytes = sum(int(match[5]) for match in baked)
    if (not uploads or any(not 0 < size <= 65536 for _, size, _ in uploads) or
            any(second[2] <= first[2] for first, second in zip(uploads, uploads[1:])) or
            sum(size for _, size, _ in uploads) != base_bytes + extra_bytes):
        raise ValueError("Upload slices did not respect the shared budget")
    frames = []
    for name, _ in captures:
        with Image.open(screenshots / name) as source:
            image = source.convert("RGB")
        image.save(output / name.replace(".bmp", ".png"))
        frames.append(image.crop((0, 66, image.width, image.height)))
    if ImageChops.difference(*frames).getbbox():
        raise ValueError(f"{variant}: the same camera changed GI after revisiting")
    if generated:
        with Image.open(screenshots / markers) as source:
            image = source.convert("RGB")
        image.save(output / f"{variant}-surfels.png")
        colors = image.crop((0, 66, image.width, image.height)).getcolors(image.width * image.height)
        orange = sum(count for count, (red, green, blue) in colors if red > green + 40 and green > blue + 25)
        if bool(orange) != (variant == "incremental"):
            raise ValueError(f"{variant}: mode 127 did not distinguish generated receivers")
    intervals = []
    for line in log.splitlines():
        if not line.startswith("[CPU_RAW] "):
            continue
        entry = json.loads(line.removeprefix("[CPU_RAW] "))
        if entry.get("phase") == "record-begin" and entry.get("worldGeneration") == 1 and 95 <= entry["renderFrame"] < 140:
            intervals.append(entry["renderFrameIntervalMs"])
    if len(intervals) != 45:
        raise ValueError("Missing frame-time samples in the activation window")
    intervals.sort()
    return frames[0], {"baked": [list(map(int, match.groups())) for match in baked],
                       "published": [list(map(int, match.groups())) for match in published],
                       "captureFrames": [frame for _, frame in captures], "uploadSlices": len(uploads),
                       "baseBytes": base_bytes, "incrementalBytes": extra_bytes,
                       "frameIntervalMs": {f"p{level}": intervals[ceil(level * len(intervals) / 100) - 1]
                                           for level in (95, 99)}}


def capture_expanded(root, game, output, screenshots, stamp):
    gallery = ZONES["POSES"][3]
    expected = {}
    commands = ["debugview 127"]
    for label, pose in (("curtain", LEFT), ("gallery", gallery), ("curtain-return", LEFT)):
        name = f"surfel_points_{stamp}_{label}.bmp"
        expected[name] = pose
        commands.extend(("camera pose " + " ".join(map(str, pose)), *(("camera get",) * 150),
                         ZONES["pose_command"](pose, name), *(("camera get",) * 4)))
    log = ZONES["run_game"](root, game, output, "expanded", commands, 95, 95 + len(commands) + 20,
                            0, 2, scene=EXPANDED)
    ready = HELPERS["publications"](log, 4)
    frames = ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=False)
    baked = list(BAKED.finditer(log))
    published = list(PUBLISHED.finditer(log))
    gallery_capture = ZONES["screenshot_index"](log, list(expected)[1])
    uploads = [tuple(map(int, match)) for match in re.findall(r"state=upload block=(\d+) bytes=(\d+) epoch=(\d+)", log)]
    base_bytes = sum(map(int, re.findall(r"state=baked block=\d+ bytes=(\d+)", log)))
    if (ready[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected))) or
            len(baked) != len(published) or {int(match[1]) for match in published} != {0, 3} or
            not all(1 <= int(match[3]) <= 8 for match in baked) or not 32 < int(baked[-1][4]) <= 128 or
            any(batch.start() >= publication.start() or publication.start() >= gallery_capture or
                batch[1] != publication[4] or batch[2] != publication[1] for batch, publication in zip(baked, published)) or
            any(not 0 < size <= 65536 for _, size, _ in uploads) or
            any(second[2] <= first[2] for first, second in zip(uploads, uploads[1:])) or
            sum(size for _, size, _ in uploads) != base_bytes + sum(int(match[5]) for match in baked)):
        raise ValueError("Expanded fixture did not publish both zones within the raised budget")
    views = {}
    curtain = None
    for (name, frame), label in zip(frames, ("curtain", "gallery", "curtain-return")):
        with Image.open(screenshots / name) as source:
            image = source.convert("RGB")
        image.save(output / f"surfels-{label}.png")
        scene_pixels = image.crop((0, 66, image.width, image.height))
        if label == "curtain":
            curtain = scene_pixels
        elif label == "curtain-return" and ImageChops.difference(curtain, scene_pixels).getbbox():
            raise ValueError("Published surfel markers changed on the return view")
        colors = scene_pixels.getcolors(image.width * image.height)
        orange = sum(count for count, (red, green, blue) in colors if red > green + 40 and green > blue + 25)
        cyan = sum(count for count, (red, green, blue) in colors if blue > red + 60 and green > red + 50)
        if orange < 100 or (label == "curtain" and cyan < 100):
            raise ValueError(f"{label}: missing published surfel markers")
        views[label] = {"frame": frame, "staticMarkerPixels": cyan, "incrementalMarkerPixels": orange}
    report = {"resident": int(baked[-1][4]), "blocks": sorted({int(match[1]) for match in published}),
              "batches": len(baked), "incrementalBytes": sum(int(match[5]) for match in baked), "views": views}
    (output / "expanded.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/surfel-incremental")
    parser.add_argument("--feedback", action="store_true")
    parser.add_argument("--tiles", action="store_true")
    parser.add_argument("--switch-only", action="store_true")
    parser.add_argument("--expanded", action="store_true")
    parser.add_argument("--generated", action="store_true")
    parser.add_argument("--recycling", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    if args.recycling:
        validate_recycling(root, root / args.build_directory / "bin/main_game.exe", output)
        return
    resources = root / json.loads((root / "config/config.json").read_bytes())["resourcePath"]
    control, treatment = (json.loads((resources / scene).read_bytes()) for scene in (FROZEN, SCENE))
    treatment["surfelGiProxy"][-1]["role"] = "source"
    if control != treatment:
        raise ValueError("Frozen and incremental authoring inputs differ")
    game = root / args.build_directory / "bin/main_game.exe"
    screenshots = resources / "Generated/Screenshots"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    if args.generated:
        fixture = json.loads((resources / GENERATED).read_bytes())
        if any(group["role"] == "reservedReceiver" for group in fixture["surfelGiProxy"]):
            raise ValueError("The generated fixture contains reserved receivers")
        os.environ.pop("VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK", None)
        frozen, baseline = capture(root, game, output, screenshots, "frozen", stamp, generated=True)
        os.environ["VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK"] = "auto"
        incremental, experiment = capture(root, game, output, screenshots, "incremental", stamp, generated=True)
        write_comparison(output, frozen, baseline, incremental, experiment)
        return
    if args.tiles or args.expanded:
        os.environ["VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK"] = "tiles"
    elif args.feedback or args.switch_only:
        os.environ["VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK"] = "1"
    if args.expanded:
        capture_expanded(root, game, output, screenshots, stamp)
        return
    if args.switch_only:
        os.environ["VULKANLEARN_SURFEL_TEST_INCREMENTAL_HOLD_MS"] = "5000"
        commands = ("camera pose " + " ".join(map(str, LEFT)), *(("camera get",) * 65),
                    f"loadworld {ZONES['ORDINARY']}")
        log = ZONES["run_game"](root, game, output, "feedback-switch", commands, 95, 200, 0, 2, scene=SCENE)
        baked = BAKED.search(log)
        switched = re.search(r"World/graph transaction committed: generation=[2-9]\d*, scene=.*SC_screen_space_reflections", log)
        if not baked or not switched or PUBLISHED.search(log):
            raise ValueError("Expected a switch while an incremental batch was in flight")
        if args.tiles and "source=tiles emitted=" not in log[:baked.start()]:
            raise ValueError("The partial batch did not originate from tile feedback")
        first_slice = re.search(rf"state=upload block={baked[2]} bytes=65536 epoch=(\d+).*firstRow=0",
                                log[baked.end():switched.start()])
        if not first_slice or not re.search(r"world=1 .*state=superseded-upload", log[switched.end():]):
            raise ValueError("Expected a submitted partial upload to be discarded after switch")
        print(f"Switched World with batch {baked[1]} still incomplete; discarded submitted epoch {first_slice[1]}")
        return
    frozen, baseline = capture(root, game, output, screenshots, "frozen", stamp)
    incremental, experiment = capture(root, game, output, screenshots, "incremental", stamp)
    write_comparison(output, frozen, baseline, incremental, experiment)


def write_comparison(output, frozen, baseline, incremental, experiment):
    gain = HELPERS["channel_max"](ImageChops.subtract(incremental, frozen))
    brighter = sum(gain.histogram()[2:])
    if brighter < 1000:
        raise ValueError(f"Insufficient visible incremental GI: {brighter} pixels")
    report = {"baseline": baseline, "experiment": experiment, "brighterPixelsAtLeast2": brighter,
              "maximumIncrease8Bit": gain.getextrema()[1]}
    (output / "validation.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
