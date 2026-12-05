"""Locate missing coverage on the left and isolate transport occlusion on the right."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import runpy

from PIL import Image, ImageChops, ImageDraw, ImageEnhance


BOUNCE = runpy.run_path(str(Path(__file__).with_name("validate-sponza-bounce.py")))
ZONES = BOUNCE["ZONES"]
PALETTE = {
    "noCellOrCandidate": (0, 0, 255), "distance": (0, 255, 255),
    "normal": (255, 255, 0), "plane": (255, 0, 255), "segment": (255, 0, 0),
    "weight": (0, 255, 0), "valid": (255, 255, 255),
}


def match_color(image, color):
    red, green, blue = [band.point([255 if abs(value - target) <= 3 else 0 for value in range(256)])
                        for band, target in zip(image.split(), color)]
    return ImageChops.darker(red, ImageChops.darker(green, blue))


def maximum_channel(image):
    red, green, blue = image.split()
    return ImageChops.lighter(red, ImageChops.lighter(green, blue))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/sponza-transport-diagnostic")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    config = json.loads((root / "config/config.json").read_bytes())
    screenshots = root / config["resourcePath"] / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    images = {}
    for transport in ("exact", "links", "sun"):
        cases = [(115, 2), (91, 2)]
        if transport == "exact":
            cases += [(114, 2), (116, 0), (115, 0)]
        expected = {}
        commands = []
        for mode, region in cases:
            name = f"transport_{stamp}_{transport}_{mode}_{region}.bmp"
            pose = ZONES["POSES"][region]
            expected[name] = pose
            commands.extend((f"debugview {mode}", "camera get", "camera get", ZONES["pose_command"](pose, name)))
        log = ZONES["run_game"](root, game, output, transport, commands, 100, 146, 0, 1, transport=transport)
        publications = ZONES["publications"](log)
        if (len(publications) != 4 or
                publications[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected))) or
                (f"state=diagnostic transport={transport}" in log) != (transport != "exact") or
                (transport == "exact" and "state=diagnostic" in log)):
            raise ValueError(f"{transport}: requested GI data was not resident before capture")
        ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=False)
        for (mode, region), filename in zip(cases, expected):
            with Image.open(screenshots / filename) as source:
                image = source.convert("RGB")
                images[(transport, mode, region)] = image
                image.save(output / f"{transport}-{mode}-{region}.png")

    width, height = images[("exact", 116, 0)].size
    crop = (0, 66, width, height)
    rejection = images[("exact", 116, 0)].crop(crop)
    left_valid, _, left_eligible = map(BOUNCE["binary"], images[("exact", 115, 0)].crop(crop).split())
    left = {name: BOUNCE["count"](match_color(rejection, color)) for name, color in PALETTE.items()}
    if (sum(left.values()) != BOUNCE["count"](left_eligible) or
            ImageChops.difference(left_valid, match_color(rejection, PALETTE["valid"])).getbbox()):
        raise ValueError("Rejection categories disagree with the receiver mask")

    zone = match_color(images[("exact", 114, 2)].crop(crop), ZONES["zone_color"](ZONES["COLORS"][2]))
    valid, lit, eligible = map(BOUNCE["binary"], images[("exact", 115, 2)].crop(crop).split())
    right = ImageChops.darker(zone, valid)
    if BOUNCE["count"](right) < 1000:
        raise ValueError("Right receiver zone was not sampled")
    mask = Image.merge("RGB", (right, right, right))
    exact = images[("exact", 91, 2)].crop(crop)
    controls = {"validRightPixels": BOUNCE["count"](right),
                "exactLitPixels": BOUNCE["count"](ImageChops.darker(right, lit))}
    for transport in ("links", "sun"):
        candidate_valid, candidate_lit, candidate_eligible = map(
            BOUNCE["binary"], images[(transport, 115, 2)].crop(crop).split())
        if (ImageChops.difference(valid, candidate_valid).getbbox() or
                ImageChops.difference(eligible, candidate_eligible).getbbox()):
            raise ValueError(f"{transport}: the transport toggle changed the receiver geometry")
        candidate = images[(transport, 91, 2)].crop(crop)
        increase = maximum_channel(ImageChops.darker(mask, ImageChops.subtract(candidate, exact)))
        decrease = maximum_channel(ImageChops.darker(mask, ImageChops.subtract(exact, candidate)))
        controls[transport] = {
            "newLitAboveThreshold": BOUNCE["count"](ImageChops.darker(right, ImageChops.subtract(candidate_lit, lit))),
            "pixelsBrighter8Bit": width * (height - 66) - increase.histogram()[0],
            "pixelsDarker8Bit": width * (height - 66) - decrease.histogram()[0],
            "maxIncrease8Bit": increase.getextrema()[1],
        }

    montage = Image.new("RGB", (1200, 547), (24, 27, 31))
    draw = ImageDraw.Draw(montage)
    montage.paste(images[("exact", 116, 0)].resize((480, 270), Image.Resampling.LANCZOS), (0, 26))
    draw.text((8, 7), "Left viewpoint: exact receiver rejection", fill="white")
    for index, (label, color) in enumerate(PALETTE.items()):
        top = 33 + index * 23
        draw.rectangle((502, top, 519, top + 15), fill=color)
        draw.text((530, top + 2), f"{label}: {left[label]:,} pixels", fill="white")
    for column, (transport, title) in enumerate((("exact", "Exact"), ("links", "Ignore transfer blockers"),
                                                 ("sun", "Ignore sun blockers"))):
        draw.text((column * 400 + 8, 304), f"Right / {title} / GI x3", fill="white")
        image = ImageEnhance.Brightness(images[(transport, 91, 2)]).enhance(3)
        montage.paste(image.resize((400, 225), Image.Resampling.LANCZOS), (column * 400, 322))
    montage.save(output / "transport-comparison.png")
    report = {"leftReceiverRejection": left, "rightTransport": controls}
    (output / "validation.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
