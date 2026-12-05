"""Compare exact and hybrid Surfel GI in every rendered frame of camera paths."""

import argparse
from datetime import datetime
import json
import math
import os
from pathlib import Path
import re
import subprocess

from PIL import Image


CASES = {
    "thin": ("Maps/SC_surfel_gi_probe/SC_surfel_gi_probe.json",
             (-28, 170, 105, -25, 0, 103), (47, 170, 143, 50, 0, 141)),
    "door": ("Maps/SC_surfel_emissive_probe/SC_surfel_emissive_probe.json",
             (-54, 130, 179, -45, 0, 147), (54, 130, 166, 45, 0, 142)),
    "sponza": ("Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json",
               (-660, 108, 25, -640, 0, 160), (-593, 108, 25, -573, 0, 160)),
}


def interpolate(first, last, index, count):
    return tuple(start + (end - start) * index / (count - 1) for start, end in zip(first, last))


def prepare_scene(root, name, footage):
    scene, _, _ = CASES[name]
    if name != "sponza":
        return scene, 112
    authored = json.loads((root / scene).read_bytes())
    if authored.get("surfelGiVisibility") == "hybrid":
        return scene, 113
    authored["surfelGiVisibility"] = "hybrid"
    relative = Path("Generated/Validation/SurfelCameraPath") / f"QA_sponza_{footage}.json"
    target = root / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(authored, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return relative.as_posix(), 113


def capture_identities(log, expected, *, consecutive=True):
    captured = []
    pose = None
    frame = None
    for row in log.splitlines():
        if row.startswith("[CPU_RAW] "):
            event = json.loads(row[len("[CPU_RAW] "):])
            if event.get("phase") == "record-begin" and event.get("acquiredReady"):
                frame = event["renderFrame"]
        if match := re.search(r"Camera pose set: position=\(([^)]+)\)", row):
            pose = tuple(float(value) for value in match[1].split(","))
        if "Screenshot saved: " in row:
            filename = Path(row.split("Screenshot saved: ", 1)[1].strip()).name
            if filename not in expected:
                continue
            if frame is None or pose is None or math.dist(expected[filename][:3], pose) > 0.001:
                raise ValueError(f"Screenshot {filename} does not match its requested camera")
            captured.append((filename, frame))
            pose = None
    if [name for name, _ in captured] != list(expected):
        raise ValueError("Missing or out-of-order camera captures")
    frames = [frame for _, frame in captured]
    if any(right <= left for left, right in zip(frames, frames[1:])):
        raise ValueError(f"Captured render frame numbers are not strictly increasing: {frames}")
    if consecutive and frames != list(range(frames[0], frames[0] + len(frames))):
        raise ValueError(f"Captures did not come from consecutive render frames: {frames}")
    return captured


def measure_masks(resources, output, name, captured, require_witness_each_frame=True):
    rows = []
    for index, (filename, frame) in enumerate(captured):
        path = resources / "Generated/Screenshots" / filename
        with Image.open(path) as image:
            sample = image.convert("RGB").crop((0, 65, image.width, image.height))
            red, green, blue = sample.split()
            differences = sum(red.histogram()[3:])
            lit = sum(green.histogram()[250:])
            bypassed = sum(blue.histogram()[250:])
            if differences or index in (0, len(captured) // 2, len(captured) - 1):
                image.save(output / f"{name}-{index:03d}.png")
        rows.append({"frame": frame, "screenshot": filename, "differentPixels": differences,
                     "litReferencePixels": lit, "clearanceBypassPixels": bypassed})
    if any(row["differentPixels"] for row in rows):
        raise ValueError(f"{name} produced differing irradiance (red mask pixels)")
    witnesses = [row["litReferencePixels"] > 0 and row["clearanceBypassPixels"] > 0 for row in rows]
    if not any(witnesses) or (require_witness_each_frame and not all(witnesses)):
        raise ValueError(f"{name} lacks a GI or hybrid-shortcut witness in one or more frames")
    return rows


def run_case(repository, resources, game, output, name, count, footage):
    scene, mode = prepare_scene(resources, name, footage)
    _, first, last = CASES[name]
    start_frame = 86
    arguments = [str(game), "--initial-scene", scene, "--worker-thread-count", "1",
                 "--no-dev-ui", "--validation", "--gpu-stats", "--frame-limit", "60",
                 "--exit-after-frames", str(start_frame + count + 20),
                 "--console-command-delay", str(start_frame), "--console-command", f"debugview {mode}"]
    expected = {}
    for index in range(count):
        filename = f"surfel_motion_{name}_{footage}_{index:03d}.bmp"
        pose = interpolate(first, last, index, count)
        expected[filename] = pose
        arguments += ["--console-command",
                      "camera pose " + " ".join(f"{value:.7f}" for value in pose) + f" --capture {filename}"]
    environment = os.environ.copy()
    environment.update(VL_GPU_TIMING_RAW="1", VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS="0",
                       VULKANLEARN_SURFEL_TEST_CLEARANCE="0" if mode == 113 else "1",
                       VULKANLEARN_SURFEL_TEST_DELAY_MS="0", VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS="0")
    stdout = output / f"{name}.stdout.log"
    stderr = output / f"{name}.stderr.log"
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    with stdout.open("wb") as log_file, stderr.open("wb") as error_file:
        process = subprocess.run(arguments, cwd=repository, env=environment, startupinfo=startup,
                                 stdout=log_file, stderr=error_file, timeout=120)
    log = stdout.read_text(encoding="utf-8", errors="replace")
    errors = stderr.read_text(encoding="utf-8", errors="replace")
    ready = list(re.finditer(r"state=published block=([01])", log))
    if (process.returncode != 0 or "EngineLoop teardown complete" not in log
            or re.search(r"\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-", log + errors)
            or len(ready) != 2 or {entry[1] for entry in ready} != {"0", "1"}
            or log.count("clearance=4") != 2 or f"Debug view mode set to {mode}" not in log
            or ready[-1].start() >= log.find("Screenshot queued:")
            or (mode == 113 and "state=visibility default=hybrid" not in log)):
        raise ValueError(f"Camera path setup failed. See {stdout} and {stderr}")
    captured = capture_identities(log, expected)
    rows = measure_masks(resources, output, name, captured)
    print(f"{name}: {len(rows)} consecutive frames, no difference, hybrid bypass witnessed in every frame",
          flush=True)
    return {"scene": scene, "mode": mode, "frames": rows}


def main():
    repository = Path(__file__).resolve().parents[3]
    config = json.loads((repository / "config/config.json").read_bytes())
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/surfel-camera-path")
    parser.add_argument("--frames", type=int, default=48)
    parser.add_argument("--case", action="append", choices=CASES)
    options = parser.parse_args()
    if not 2 <= options.frames <= 96:
        parser.error("--frames must be 2–96")
    resources = (repository / config["resourcePath"]).resolve()
    game = repository / options.build_directory / "bin/main_game.exe"
    output = repository / options.output
    output.mkdir(parents=True, exist_ok=True)
    footage = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    results = {name: run_case(repository, resources, game, output, name, options.frames, footage)
               for name in (options.case or CASES)}
    (output / "camera-path.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
