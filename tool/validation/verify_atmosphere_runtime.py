"""Capture the three fixed-exposure UDS skies and the legacy procedural sky."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from bmp_reader import BmpImage


CASES = ("atmosphere_noon", "atmosphere_low_sun", "atmosphere_twilight", "mountain_range")


def run_case(executable, root, output, case, scene_path=None, expect_multi=None, check_gradient=True, commands=(),
             launch_options=()):
    scene = f"SC_uds_{case}"
    image = output / f"{case}.bmp"
    log = output / f"{case}.log"
    if image.exists() or log.exists():
        raise SystemExit(f"Use a fresh output directory: {output}")
    with log.open("x", encoding="utf-8") as stream:
        result = subprocess.run(
            [str(executable), "--initial-scene", scene_path or f"Maps/{scene}/{scene}.json",
             "--no-dev-ui", "--worker-thread-count", "2", "--exit-after-frames", "45", *launch_options,
             "--console-command-delay", "15", "--console-command", "bloom strength 0",
             *[part for command in commands for part in ("--console-command", command)],
             "--console-command", f"screenshot {image.as_posix()}"],
            cwd=root, stdout=stream, stderr=subprocess.STDOUT, timeout=300,
        )
    text = log.read_text(encoding="utf-8", errors="replace")
    if result.returncode or re.search(r"VUID-|SYNC-HAZARD|Validation Error|Scene\.LoadFailed", text):
        raise SystemExit(f"{scene}: runtime validation failed; see {log}")
    bakes = re.findall(r"^SkyAtmosphere LUT submit/wait ms=.*", text, re.MULTILINE)
    expected = int(case.startswith("atmosphere"))
    if len(bakes) != expected:
        raise SystemExit(f"{scene}: expected {expected} bake(s), found {len(bakes)}; see {log}")
    if expect_multi is None:
        expect_multi = scene_path is not None
    if ("multi scattering GPU ms=" in text) != expect_multi:
        raise SystemExit(f"{scene}: unexpected multi-scattering timing; see {log}")
    frame = BmpImage.load(image)
    samples = [frame.rgb(frame.width // 2, frame.height * row // 16) for row in (2, 4, 6, 7, 9, 12)]
    if check_gradient and (not any(max(rgb) > 5 for rgb in samples) or len(set(samples)) < 2):
        raise SystemExit(f"{scene}: expected a visible sky gradient, got {samples}")
    print(f"{scene}: center column RGB {samples}", flush=True)
    for timing in bakes:
        print(timing, flush=True)
    return frame


def verify_lighting(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    case = "atmosphere_lighting"
    scene = f"SC_uds_{case}"
    source = (resources / "Maps" / scene / f"{scene}.json").read_text(encoding="utf-8")
    frames = {"combined": run_case(executable, root, output, case, expect_multi=True)}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-lighting-") as directory:
        for mode in ("direct", "ibl", "twilight", "twilight_no_sun"):
            document = json.loads(source)
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            sun = next(obj for obj in document["objects"] if obj["type"] == "directionalLight")
            if mode == "direct":
                environment["intensity"] = 0
            if mode in ("ibl", "twilight_no_sun"):
                sun["intensity"] = 0
            if mode.startswith("twilight"):
                environment["atmosphere"]["sunElevationDegrees"] = -3
            target = Path(directory) / f"{scene}_{mode}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[mode] = run_case(executable, root, output, f"{case}_{mode}",
                                    target.relative_to(resources).as_posix(), check_gradient=False)
    for mode, center in (("direct", 31), ("ibl", 31), ("ibl", 69)):
        pixels = [sum(frames[mode].rgb(x, y)) for x, y in sphere_samples(frames[mode], center)]
        if max(pixels) < 20:
            raise SystemExit(f"{mode}: no measurable light on sphere at {center}%")
    for center in (31, 69):
        for x, y in sphere_samples(frames["twilight"], center):
            if frames["twilight"].rgb(x, y) != frames["twilight_no_sun"].rgb(x, y):
                raise SystemExit(f"Twilight direct light leaked at {(x, y)}")
    print("PASS: direct light on gray sphere, IBL on both spheres, below-horizon sun matches zero lux", flush=True)


def sphere_samples(frame, center):
    for row in range(18, 39, 4):
        for column in range(center - 5, center + 6, 2):
            yield frame.width * column // 100, frame.height * row // 100


def verify_aerial(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    scene = "SC_uds_aerial_perspective"
    scene_path = f"Maps/{scene}/{scene}.json"
    source = (resources / scene_path).read_text(encoding="utf-8")
    frames = {"on": run_case(executable, root, output, "atmosphere_aerial_on", scene_path)}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-aerial-") as directory:
        for mode in ("off", "fog"):
            document = json.loads(source)
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            if mode == "off":
                environment["atmosphere"]["aerialPerspective"] = False
            else:
                environment["fog"] = {"enabled": True, "density": 0.00015, "heightFalloff": 0}
            target = Path(directory) / f"{scene}_{mode}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[mode] = run_case(executable, root, output, f"atmosphere_aerial_{mode}",
                                    target.relative_to(resources).as_posix())

    enabled, disabled, fogged = (frames[mode] for mode in ("on", "off", "fog"))
    sky = [enabled.rgb(enabled.width * column // 10, enabled.height // 32) ==
           disabled.rgb(disabled.width * column // 10, disabled.height // 32) for column in range(3, 8)]
    if not all(sky):
        raise SystemExit("Aerial perspective altered the unobstructed sky")
    terrain = [(enabled.width * column // 10, enabled.height * row // 10)
               for row in range(5, 9) for column in range(2, 9)]
    deltas = [max(abs(before - after) for before, after in zip(disabled.rgb(x, y), enabled.rgb(x, y)))
              for x, y in terrain]
    fog_deltas = [max(abs(before - after) for before, after in zip(enabled.rgb(x, y), fogged.rgb(x, y)))
                  for x, y in terrain]
    if max(deltas) < 4 or max(fog_deltas) < 4:
        raise SystemExit("Expected measurable aerial perspective and local fog on the terrain")
    print(f"PASS: sky unchanged, max terrain byte delta {max(deltas)}, "
          f"max additional fog delta {max(fog_deltas)}", flush=True)


def compare_modes(single, multiple, case):
    if (single.width, single.height) != (multiple.width, multiple.height):
        raise SystemExit(f"{case}: screenshot dimensions changed")
    gains = []
    for row in range(2, 8):
        for column in range(3, 14):
            x, y = single.width * column // 16, single.height * row // 16
            before, after = single.rgb(x, y), multiple.rgb(x, y)
            if any(new + 1 < old for old, new in zip(before, after)):
                raise SystemExit(f"{case}: adding scattering reduced a channel at {(x, y)}: {before} -> {after}")
            gains.append(sum(after) - sum(before))
    if max(gains) < 3:
        raise SystemExit(f"{case}: no measurable multi-scattering contribution")
    print(f"{case}: mean RGB sum gain across 66 sky points = {sum(gains) / len(gains):.2f}", flush=True)


def verify_time_of_day(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    scene_path = "Maps/SC_uds_time_of_day/SC_uds_time_of_day.json"
    source = (resources / scene_path).read_text(encoding="utf-8")
    frames = {}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-time-") as directory:
        for label, hours in (("morning", 6.5), ("noon", 12), ("evening", 17.5), ("midnight", 0)):
            document = json.loads(source)
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            environment["atmosphere"]["timeOfDayHours"] = hours
            target = Path(directory) / f"SC_uds_time_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[label] = run_case(executable, root, output, f"atmosphere_time_{label}",
                                     target.relative_to(resources).as_posix(), check_gradient=False)

    def samples(frame):
        return [frame.rgb(frame.width * column // 20, frame.height * row // 20)
                for row in range(2, 19, 2) for column in range(2, 19, 2)]

    if max(map(max, samples(frames["midnight"]))) > 2:
        raise SystemExit("Midnight scene unexpectedly receives solar light")
    if any(max(map(max, samples(frames[label]))) < 20 for label in ("morning", "noon", "evening")):
        raise SystemExit("Expected visible daytime illumination")
    morning, evening = (samples(frames[label]) for label in ("morning", "evening"))
    if sum(max(abs(before - after) for before, after in zip(left, right)) > 8
           for left, right in zip(morning, evening)) < 10:
        raise SystemExit("Morning and evening illumination did not shift across the scene")
    print("PASS: daytime light, east/west lighting change, and no solar light at midnight", flush=True)


def verify_time_clock(executable, root, output):
    names = ("morning", "midnight", "paused", "dayplay", "wrapped")
    captures = {}
    for name in names:
        path = output / f"clock-{name}.bmp"
        if path.exists():
            raise SystemExit(f"Use a fresh output directory: {output}")
        captures[name] = f"screenshot {path.as_posix()}"
    idle = ["timeofday status"] * 22
    commands = ["bloom strength 0", "timeofday set 6.5", *idle, captures["morning"],
                "timeofday set 0", *idle, captures["midnight"], *idle, captures["paused"],
                "timeofday set 6.5", "timeofday play 0.25", *idle, *idle,
                "timeofday pause", *idle, captures["dayplay"],
                "timeofday set 23.9", "timeofday play 0.25", *idle,
                "timeofday pause", *idle, captures["wrapped"]]
    log = output / "clock.log"
    with log.open("x", encoding="utf-8") as stream:
        result = subprocess.run(
            [str(executable), "--initial-scene", "Maps/SC_uds_time_of_day/SC_uds_time_of_day.json",
             "--no-dev-ui", "--worker-thread-count", "2", "--frame-limit", "20",
             "--exit-after-frames", "240", "--console-command-delay", "12", "--gpu-stats",
             *[part for command in commands for part in ("--console-command", command)]],
            cwd=root, stdout=stream, stderr=subprocess.STDOUT, timeout=300,
        )
    text = log.read_text(encoding="utf-8", errors="replace")
    if result.returncode or re.search(r"VUID-|SYNC-HAZARD|Validation Error|Scene\.LoadFailed", text):
        raise SystemExit(f"Runtime clock validation failed; see {log}")
    readings = [tuple(map(float, reading)) for reading in re.findall(r"Time of day: hour=(\d+\.\d+) rate=(\d+\.\d+)", text)]
    if not any(hour < 1 and rate > 0 for hour, rate in readings):
        raise SystemExit("Running clock did not wrap across midnight")
    if not readings or not (0 < readings[-1][0] < 1 and readings[-1][1] == 0):
        raise SystemExit("Clock did not pause after wrapping")
    if not any(hour > 6.75 and hour < 9 and rate > 0 for hour, rate in readings):
        raise SystemExit("Daytime playback did not advance far enough")
    frames = {name: BmpImage.load(output / f"clock-{name}.bmp") for name in names}
    changed_day_samples = 0
    for row in range(2, 19, 2):
        for col in range(2, 19, 2):
            pos = (frames["morning"].width * col // 20, frames["morning"].height * row // 20)
            if max(frames["midnight"].rgb(*pos)) > 2:
                raise SystemExit(f"Midnight retained previous sunlight at {pos}")
            if frames["midnight"].rgb(*pos) != frames["paused"].rgb(*pos):
                raise SystemExit(f"Paused night changed at {pos}")
            if max(abs(before - after) for before, after in
                   zip(frames["morning"].rgb(*pos), frames["dayplay"].rgb(*pos))) > 4:
                changed_day_samples += 1
    if max(frames["morning"].rgb(frames["morning"].width // 2, frames["morning"].height // 5)) < 20:
        raise SystemExit("Morning jump did not update the sky")
    if len(re.findall(r"^SkyAtmosphere LUT submit/wait ms=", text, re.MULTILINE)) != 1:
        raise SystemExit("Runtime clock unexpectedly went through the scene-load bake")
    if changed_day_samples < 10:
        raise SystemExit(f"Daytime playback changed only {changed_day_samples} sampled pixels")
    print(f"PASS: one World, {changed_day_samples} samples changed during daytime playback, "
          f"paused night stable, wrapped and paused at {readings[-1][0]:.3f} h")


def verify_celestial(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    scene = resources / "Maps/SC_uds_atmosphere_lighting/SC_uds_atmosphere_lighting.json"
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-celestial-") as directory:
        for label, date, hour, primary, minimum, maximum in (
            ("day", "2026-12-14", 14, "sun", 20, 255),
            ("moon", "2026-12-23", 19, "moon", 10, 255),
            ("dark", "2026-12-29", 22, "none", 0, 2),
        ):
            document = json.loads(scene.read_text(encoding="utf-8"))
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            environment["atmosphere"] = dict(utcDate=date, timeOfDayHours=hour, latitudeDegrees=35,
                                             longitudeDegrees=0, multiScattering=True, lighting=True)
            target = Path(directory) / f"SC_uds_celestial_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            case = f"atmosphere_celestial_{label}"
            frame = run_case(executable, root, output, case, target.relative_to(resources).as_posix(),
                             check_gradient=False, commands=("timeofday status",))
            text = (output / f"{case}.log").read_text(encoding="utf-8", errors="replace")
            if not re.search(r"Celestial: [^\n]+ primary=" + primary + r"\s*$", text, re.MULTILINE):
                raise SystemExit(f"Expected {primary} to own the primary light in {case}")
            brightest = max(max(frame.rgb(x, y)) for x, y in sphere_samples(frame, 31))
            if not minimum <= brightest <= maximum:
                raise SystemExit(f"{label}: unexpected gray sphere peak {brightest}")
    print("PASS: daytime sun, visible night moon, and no primary light below the horizon")


def verify_night_sky(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    source = resources / "Maps/SC_uds_celestial/SC_uds_celestial.json"
    frames = {}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-night-") as directory:
        for label, date, hour, enabled, look_at in (
            ("dark_off", "2026-12-29", 22, False, [0, 5400, -10000]),
            ("dark_on", "2026-12-29", 22, True, [0, 5400, -10000]),
            ("dark_later", "2026-12-29", 23, True, [0, 5400, -10000]),
            ("moon_off", "2026-12-23", 19, False, [8460, 5038, 2120]),
            ("moon_on", "2026-12-23", 19, True, [8460, 5038, 2120]),
            ("day_off", "2026-12-14", 14, False, [270, 5450, -10000]),
            ("day_on", "2026-12-14", 14, True, [270, 5450, -10000]),
        ):
            document = json.loads(source.read_text(encoding="utf-8"))
            camera = next(obj for obj in document["objects"] if obj["type"] == "camera")
            camera["look_at"] = look_at
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            environment["atmosphere"].update(utcDate=date, timeOfDayHours=hour, nightSky=enabled)
            target = Path(directory) / f"SC_uds_night_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[label] = run_case(executable, root, output, f"atmosphere_night_{label}",
                                     target.relative_to(resources).as_posix(), check_gradient=False)

    def difference(first, second, positions, threshold):
        return sum(max(abs(a - b) for a, b in zip(first.rgb(x, y), second.rgb(x, y))) >= threshold
                   for x, y in positions)

    dark = frames["dark_on"]
    sky = [(x, y) for y in range(75, dark.height - 90) for x in range(2, dark.width - 2)]
    stars = difference(dark, frames["dark_off"], sky, 3)
    moved = difference(dark, frames["dark_later"], sky, 3)
    moon = frames["moon_on"]
    halo_region = [(x, y) for y in range(moon.height // 2 - 26, moon.height // 2 + 27)
                   for x in range(moon.width // 2 - 26, moon.width // 2 + 27)
                   if 36 <= (x - moon.width // 2)**2 + (y - moon.height // 2)**2 <= 676]
    halo = difference(moon, frames["moon_off"], halo_region, 1)
    daytime = difference(frames["day_on"], frames["day_off"], sky, 1)
    if stars < 20 or moved < 20 or halo < 20 or daytime != 0:
        raise SystemExit(f"Night sky mismatch: stars={stars}, moved={moved}, halo={halo}, daytime={daytime}")
    print(f"PASS: star pixels={stars}, changed after one hour={moved}, halo pixels={halo}, daytime delta={daytime}")

    mountain = resources / "Maps/SC_uds_time_of_day/SC_uds_time_of_day.json"
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-night-mountain-") as directory:
        for label, date, hour in (("moonless", "2026-12-29", 22), ("moonlit", "2026-12-23", 19)):
            document = json.loads(mountain.read_text(encoding="utf-8"))
            environment = next(obj["environment"] for obj in document["objects"] if obj["type"] == "environment")
            environment["atmosphere"].update(utcDate=date, timeOfDayHours=hour, longitudeDegrees=0)
            target = Path(directory) / f"SC_uds_night_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            run_case(executable, root, output, f"atmosphere_night_{label}",
                     target.relative_to(resources).as_posix(), check_gradient=False)


def verify_clouds(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    source = resources / "Maps/SC_uds_volumetric_cloud/SC_uds_volumetric_cloud.json"
    frames = {}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-cloud-") as directory:
        for label in ("off", "on", "moved", "moon_off", "moon_on"):
            document = json.loads(source.read_text(encoding="utf-8"))
            atmosphere = next(obj["environment"]["atmosphere"] for obj in document["objects"]
                              if obj["type"] == "environment")
            camera = next(obj for obj in document["objects"] if obj["type"] == "camera")
            next(obj for obj in document["objects"] if obj["type"] == "wind")["strength"] = 0
            atmosphere["clouds"]["groundShadows"] = False
            if label.endswith("off"):
                atmosphere["clouds"]["coverage"] = 0
            if label == "moved":
                camera["position"][0] += 120000
                camera["look_at"][0] += 120000
            if label.startswith("moon"):
                atmosphere.update(utcDate="2026-12-23", timeOfDayHours=19)
            target = Path(directory) / f"SC_uds_cloud_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[label] = run_case(executable, root, output, f"atmosphere_cloud_{label}",
                                     target.relative_to(resources).as_posix(), check_gradient=False)

    def count_changes(first, second, top, bottom, threshold):
        return sum(max(abs(a - b) for a, b in zip(first.rgb(x, y), second.rgb(x, y))) >= threshold
                   for y in range(first.height * top // 100, first.height * bottom // 100, 8)
                   for x in range(first.width // 5, first.width * 4 // 5, 8))

    added = count_changes(frames["on"], frames["off"], 12, 34, 5)
    parallax = count_changes(frames["on"], frames["moved"], 12, 34, 5)
    foreground = count_changes(frames["on"], frames["off"], 85, 97, 3)
    moon = count_changes(frames["moon_on"], frames["moon_off"], 12, 34, 2)
    if added < 50 or parallax < 50 or foreground != 0 or moon < 30:
        raise SystemExit(f"Cloud mismatch: sky={added}, parallax={parallax}, terrain={foreground}, moon={moon}")
    print(f"PASS: cloud samples={added}, parallax={parallax}, foreground delta={foreground}, moon samples={moon}")


def verify_cloud_shadows(executable, root, output):
    config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
    resources = (root / config["resourcePath"]).resolve(strict=True)
    generated = resources / "Generated"
    generated.mkdir(exist_ok=True)
    source = (resources / "Maps/SC_uds_volumetric_cloud/SC_uds_volumetric_cloud.json").read_text(encoding="utf-8")
    frames = {}
    with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-cloud-shadow-") as directory:
        for label, shadows, sunlight, wind_strength in (
            ("off", False, 5, 0),
            ("on", True, 5, 0),
            ("wind", True, 5, 500000),
            ("ibl_off", False, 0, 0),
            ("ibl_on", True, 0, 0),
        ):
            document = json.loads(source)
            atmosphere = next(obj["environment"]["atmosphere"] for obj in document["objects"]
                              if obj["type"] == "environment")
            atmosphere["clouds"]["groundShadows"] = shadows
            next(obj for obj in document["objects"] if obj["type"] == "directionalLight")["intensity"] = sunlight
            next(obj for obj in document["objects"] if obj["type"] == "wind")["strength"] = wind_strength
            target = Path(directory) / f"SC_uds_cloud_shadow_{label}.json"
            target.write_text(json.dumps(document, ensure_ascii=False), encoding="utf-8")
            frames[label] = run_case(executable, root, output, f"atmosphere_cloud_shadow_{label}",
                                     target.relative_to(resources).as_posix(), check_gradient=False,
                                     launch_options=("--frame-limit", "30"))

    on = frames["on"]
    terrain = [(x, y) for y in range(on.height * 82 // 100, on.height * 98 // 100, 4)
               for x in range(on.width // 10, on.width * 9 // 10, 4)]
    sky = [(x, y) for y in range(on.height // 7, on.height // 3, 8)
           for x in range(on.width // 5, on.width * 4 // 5, 8)]
    darkened = sum(max(a - b for a, b in zip(frames["off"].rgb(x, y), on.rgb(x, y))) >= 5
                   for x, y in terrain)
    drifted = sum(max(abs(a - b) for a, b in zip(frames["wind"].rgb(x, y), on.rgb(x, y))) >= 5
                  for x, y in terrain)
    sky_deltas = sum(frames["off"].rgb(x, y) != on.rgb(x, y) for x, y in sky)
    ibl_deltas = sum(frames["ibl_off"].rgb(x, y) != frames["ibl_on"].rgb(x, y) for x, y in terrain)
    if darkened < 50 or drifted < 50 or sky_deltas or ibl_deltas:
        raise SystemExit(f"Cloud shadow mismatch: ground={darkened}, wind={drifted}, sky={sky_deltas}, IBL={ibl_deltas}")
    print(f"PASS: darkened ground samples={darkened}, wind changes={drifted}, sky delta=0, IBL-only delta=0")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--compare-multiple", action="store_true")
    parser.add_argument("--lighting", action="store_true")
    parser.add_argument("--aerial", action="store_true")
    parser.add_argument("--time-of-day", action="store_true")
    parser.add_argument("--time-clock", action="store_true")
    parser.add_argument("--celestial", action="store_true")
    parser.add_argument("--night-sky", action="store_true")
    parser.add_argument("--volumetric-cloud", action="store_true")
    parser.add_argument("--cloud-shadows", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    executable, output = args.exe.resolve(strict=True), args.output.resolve()
    if any(char.isspace() for char in str(output)):
        parser.error("--output must be a path without spaces for the screenshot command")
    output.mkdir(parents=True, exist_ok=True)
    if args.lighting:
        verify_lighting(executable, root, output)
        return
    if args.aerial:
        verify_aerial(executable, root, output)
        return
    if args.time_of_day:
        verify_time_of_day(executable, root, output)
        return
    if args.time_clock:
        verify_time_clock(executable, root, output)
        return
    if args.celestial:
        verify_celestial(executable, root, output)
        return
    if args.night_sky:
        verify_night_sky(executable, root, output)
        return
    if args.volumetric_cloud:
        verify_clouds(executable, root, output)
        return
    if args.cloud_shadows:
        verify_cloud_shadows(executable, root, output)
        return
    for case in CASES:
        single = run_case(executable, root, output, case)
        if not args.compare_multiple or not case.startswith("atmosphere"):
            continue
        config = json.loads((root / "config/config.json").read_text(encoding="utf-8"))
        resources = (root / config["resourcePath"]).resolve(strict=True)
        generated = resources / "Generated"
        generated.mkdir(exist_ok=True)
        scene = f"SC_uds_{case}"
        source = json.loads((resources / "Maps" / scene / f"{scene}.json").read_text(encoding="utf-8"))
        environment = next(obj["environment"] for obj in source["objects"] if obj["type"] == "environment")
        environment["atmosphere"]["multiScattering"] = True
        with tempfile.TemporaryDirectory(dir=generated, prefix="UDS-scattering-") as directory:
            variant = Path(directory) / f"{scene}_multi.json"
            variant.write_text(json.dumps(source, ensure_ascii=False), encoding="utf-8")
            multiple = run_case(executable, root, output, f"{case}_multi",
                                variant.relative_to(resources).as_posix())
        compare_modes(single, multiple, case)
    print(f"PASS: runtime captures and logs in {output}")


if __name__ == "__main__":
    main()
