"""Exercise four GI receiver regions, priority changes, and a ground-to-gallery camera route."""

import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import runpy
import subprocess

from PIL import Image, ImageChops


SCENE = "Maps/SC_surfel_sponza/SC_surfel_sponza_gi_zones.json"
ORDINARY = "Maps/SC_screen_space_reflections/SC_screen_space_reflections.json"
POSES = {
    0: (-710, 152, -205, -560, 0, -354),
    1: (-900, 160, 24, -545, 0, 37),
    2: (-730, 150, 171, -566, 0, 345),
    3: (-650, 452, -295, -473, 332, -345),
}
ROUTE = (POSES[1], (-800, 165, -100, -605, 0, -255), (-744, 170, 5, -545, 0, 31),
         (-713, 450, -12, -570, 332, -256), POSES[3])
COLORS = ((0.05, 0.16, 1.0), (0, 1, 0.25), (0.64, 0.05, 1), (0, 0.86, 1))
PENDING = (1, 0.42, 0)
PATH_HELPERS = runpy.run_path(str(Path(__file__).with_name("validate-surfel-camera-path.py")))


def pose_command(pose, filename):
    return "camera pose " + " ".join(f"{value:.6f}" for value in pose) + f" --capture {filename}"


def sample_route(index, count):
    coordinate = index * (len(ROUTE) - 1) / (count - 1)
    segment = min(int(coordinate), len(ROUTE) - 2)
    fraction = coordinate - segment
    smooth = fraction * fraction * (3 - 2 * fraction)
    return tuple(left + smooth * (right - left) for left, right in zip(ROUTE[segment], ROUTE[segment + 1]))


def run_game(repository, game, output, label, commands, delay, frames, second_delay, workers,
             *, progressive="0", batch_delay=0, startup_delay=0, validation=True, frame_limit=60,
             upload_scheduler="ordered", second_bounce=False, transport="exact", edge_bounded=False,
             scene=SCENE):
    args = [str(game), "--initial-scene", scene, "--worker-thread-count", str(workers),
            "--no-dev-ui", "--gpu-stats",
            "--exit-after-frames", str(frames), "--console-command-delay", str(delay)]
    if validation:
        args.append("--validation")
    if frame_limit:
        args.extend(("--frame-limit", str(frame_limit)))
    for command in commands:
        args.extend(("--console-command", command))
    environment = os.environ.copy()
    environment.update(VL_GPU_TIMING_RAW="1", VULKANLEARN_SURFEL_TEST_DELAY_MS=str(startup_delay),
                       VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS=str(second_delay),
                       VULKANLEARN_SURFEL_TEST_CLEARANCE="0", VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS="0",
                       VULKANLEARN_SURFEL_PROGRESSIVE=progressive,
                       VULKANLEARN_SURFEL_UPLOAD_SCHEDULER=upload_scheduler,
                       VULKANLEARN_SURFEL_TEST_SECOND_BOUNCE="1" if second_bounce else "0",
                       VULKANLEARN_SURFEL_TEST_TRANSPORT=transport,
                       VULKANLEARN_SURFEL_TEST_EDGE_BOUNDED="1" if edge_bounded else "0",
                       VULKANLEARN_SURFEL_TEST_BATCH_DELAY_MS=str(batch_delay))
    stdout = output / f"{label}.stdout.log"
    stderr = output / f"{label}.stderr.log"
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    with stdout.open("wb") as log_file, stderr.open("wb") as error_file:
        process = subprocess.run(args, cwd=repository, env=environment, startupinfo=startup,
                                 stdout=log_file, stderr=error_file, timeout=150)
    log = stdout.read_text(encoding="utf-8", errors="replace")
    errors = stderr.read_text(encoding="utf-8", errors="replace")
    if (process.returncode != 0 or "EngineLoop teardown complete" not in log
            or re.search(r"\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-", log + errors)):
        raise ValueError(f"{label} run failed: see {stdout} and {stderr}")
    return log


def publications(log):
    return list(re.finditer(r"\[SurfelGi\] world=1 .*?state=published block=([0-3]) completedEpoch=(\d+)", log))


def screenshot_index(log, filename):
    saved = re.search(r"Screenshot saved:[^\r\n]*" + re.escape(filename), log)
    if not saved:
        raise ValueError(f"Missing screenshot {filename}")
    return saved.start()


def zone_color(color):
    return tuple(round(255 * (12.92 * value if value <= 0.0031308
                              else 1.055 * value ** (1 / 2.4) - 0.055)) for value in color)


def zone_pixels(resources, output, filename, artifact, color):
    with Image.open(resources / "Generated/Screenshots" / filename) as image:
        rgb = image.convert("RGB")
        rgb.save(output / artifact)
        colors = rgb.crop((0, 66, rgb.width, rgb.height)).getcolors(4096)
    if colors is None:
        raise ValueError(f"{filename} is not a region map")
    target = zone_color(color)
    pixels = sum(count for count, value in colors if all(abs(a - b) <= 3 for a, b in zip(target, value)))
    if pixels < 1000:
        raise ValueError(f"Expected region missing in {filename}: {pixels} pixels")
    return pixels


def count_region_light(zone_map, lighting, color):
    expected = zone_color(color)
    selectors = [band.point([255 if abs(value - channel) <= 3 else 0 for value in range(256)])
                 for band, channel in zip(zone_map.split(), expected)]
    mask = ImageChops.darker(selectors[0], ImageChops.darker(selectors[1], selectors[2]))
    red, green, blue = lighting.split()
    lit = ImageChops.lighter(red, ImageChops.lighter(green, blue)).point([0, 0] + [255] * 254)
    return ImageChops.darker(mask, lit).histogram()[255]


def verify_uploads(log, published):
    baked = {int(match[1]): int(match[2]) for match in re.finditer(
        r"state=baked block=([0-3]) bytes=(\d+) clearance=4", log)}
    totals = dict.fromkeys(range(4), 0)
    last_epochs = {}
    epochs = []
    for match in re.finditer(r"state=upload block=([0-3]) bytes=(\d+) epoch=(\d+)", log):
        block, size, epoch = map(int, match.groups())
        if not 0 < size <= 65536 or (epochs and epoch <= epochs[-1]):
            raise ValueError("The four blocks did not share one bounded upload budget")
        totals[block] += size
        last_epochs[block] = epoch
        epochs.append(epoch)
    if totals != baked or any(last_epochs[int(match[1])] > int(match[2]) for match in published):
        raise ValueError("A region was not fully uploaded before publication")
    return {"packedBytes": sum(baked.values()), "uploadSlices": len(epochs), "blockBytes": baked}


def main():
    repository = Path(__file__).resolve().parents[3]
    config = json.loads((repository / "config/config.json").read_bytes())
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/sponza-four-zones")
    parser.add_argument("--only", choices=("progressive", "route", "switch", "walkthrough"))
    options = parser.parse_args()
    resources = (repository / config["resourcePath"]).resolve()
    game = repository / options.build_directory / "bin/main_game.exe"
    output = repository / options.output
    output.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    result = {}
    if options.only in (None, "progressive"):
        early = f"zones_pending_{stamp}.bmp"
        log = run_game(repository, game, output, "progressive",
                       ("debugview 114", pose_command(POSES[3], early)), 24, 530, 2300, 2)
        ready = publications(log)
        order = [int(match[1]) for match in ready]
        camera_choices = list(re.finditer(r"state=scheduled block=([0-3]) cameraY=([-.\d]+)", log))
        if (len(order) != 4 or set(order) != set(range(4)) or order[:2] != [1, 3]
                or [int(match[1]) for match in camera_choices] != order
                or float(camera_choices[1][2]) < 400
                or not ready[0].start() < screenshot_index(log, early) < ready[1].start()):
            raise ValueError(f"Moving upstairs did not reprioritize the pending blocks: {order}")
        result["progressive"] = verify_uploads(log, ready)
        result["progressive"]["order"] = order
        result["progressive"]["pendingPixels"] = zone_pixels(resources, output, early, "pending-upper.png", PENDING)
        print(f"Progressive publish order {order}; upstairs moved to the front of the pending queue", flush=True)
    if options.only in (None, "route"):
        count = 64
        expected = {f"zones_route_{stamp}_{index:03d}.bmp": sample_route(index, count) for index in range(count)}
        commands = ["debugview 113", *(pose_command(pose, name) for name, pose in expected.items())]
        commands.extend(("camera get", "camera get", "debugview 114", "camera get", "camera get"))
        zone_shots = {}
        for region, pose in POSES.items():
            filename = f"zones_map_{stamp}_{region}.bmp"
            commands.extend((pose_command(pose, filename), "camera get", "camera get"))
            zone_shots[region] = filename
        log = run_game(repository, game, output, "route", commands, 100, 220, 0, 1)
        ready = publications(log)
        if len(ready) != 4 or ready[-1].start() >= screenshot_index(log, next(iter(expected))):
            raise ValueError("Route began before all four regions were published")
        captures = PATH_HELPERS["capture_identities"](log, expected)
        samples = PATH_HELPERS["measure_masks"](resources, output, "route", captures, require_witness_each_frame=False)
        if not all(samples[index]["litReferencePixels"] > 0 for index in (0, -1)):
            raise ValueError("The ground or upper endpoint has no actual GI")
        pixels = {region: zone_pixels(resources, output, name, f"zone-{region}.png", COLORS[region])
                  for region, name in zone_shots.items()}
        result["route"] = {"frames": samples, "zonePixels": pixels}
        print(f"{count} consecutive ground-to-gallery frames matched exact GI; all four regions are visible", flush=True)
    if options.only in (None, "switch"):
        log = run_game(repository, game, output, "switch", (f"loadworld {ORDINARY}",), 32, 125, 9000, 2)
        ready = publications(log)
        switched = log.find(f"loadworld {ORDINARY}")
        if (len(ready) != 1 or switched <= ready[0].start()
                or "state=superseded" not in log
                or not re.search(r"transaction committed: generation=2, scene=[^\r\n]*SC_screen_space_reflections", log)
                or re.search(r"\[SurfelGi\] world=2 .*?state=published", log)):
            raise ValueError("Switching away failed to discard the pending zoned blocks")
        result["switch"] = {"oldPublished": int(ready[0][1]), "oldPendingRejected": True}
        print("World switch cancelled the pending zones without publishing them", flush=True)
    if options.only in (None, "walkthrough"):
        count = 48
        expected = {f"zones_lit_{stamp}_{index:03d}.bmp": sample_route(index, count) for index in range(count)}
        commands = ["debugview 0", *(pose_command(pose, filename) for filename, pose in expected.items())]
        commands.extend(("camera get", "camera get", "debugview 91", "camera get", "camera get"))
        pure_shots = {}
        for region, pose in POSES.items():
            filename = f"zones_pure_{stamp}_{region}.bmp"
            commands.extend((pose_command(pose, filename), "camera get", "camera get"))
            pure_shots[region] = filename
        log = run_game(repository, game, output, "walkthrough", commands, 100, 205, 0, 1)
        ready = publications(log)
        if len(ready) != 4 or ready[-1].start() >= screenshot_index(log, next(iter(expected))):
            raise ValueError("Walkthrough began before all four regions were published")
        captures = PATH_HELPERS["capture_identities"](log, expected)
        preview = []
        for index, (filename, _) in enumerate(captures):
            with Image.open(resources / "Generated/Screenshots" / filename) as image:
                if index in (0, count // 2, count - 1):
                    image.save(output / f"walkthrough-{index:03d}.png")
                preview.append(image.convert("RGB").resize((480, 270), Image.Resampling.LANCZOS))
        preview[0].save(output / "ground-to-gallery.gif", save_all=True, append_images=preview[1:],
                        duration=62, loop=0, optimize=True)
        lit_pixels = {}
        for region, filename in pure_shots.items():
            screenshot_index(log, filename)
            with Image.open(resources / "Generated/Screenshots" / filename) as image:
                pure = image.convert("RGB")
                pure.save(output / f"zone-{region}-gi.png")
                with Image.open(output / f"zone-{region}.png") as zone_map:
                    crop = (0, 66, pure.width, pure.height)
                    lit_pixels[region] = count_region_light(
                        zone_map.convert("RGB").crop(crop), pure.crop(crop), COLORS[region])
            if not lit_pixels[region]:
                raise ValueError(f"Region {region} has no visible nonzero indirect contribution")
        result["walkthrough"] = {"frames": count, "indirectLitPixels": lit_pixels}
        print(f"Normal rendered walkthrough saved; all four regions contribute indirect light: {lit_pixels}", flush=True)
    (output / f"{options.only or 'validation'}.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
