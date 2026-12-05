"""Compare valid receiver coverage and one versus two diffuse bounces in Sponza."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import runpy

from PIL import Image, ImageChops, ImageDraw, ImageEnhance


ZONES = runpy.run_path(str(Path(__file__).with_name("validate-sponza-zones.py")))
LABELS = ("Left", "Center", "Right", "Upper gallery")


def binary(band):
    return band.point([0] * 250 + [255] * 6)


def count(mask):
    return mask.histogram()[255]


def summarize(first, second, first_image, second_image):
    area = (0, 66, first.width, first.height)
    valid_first, lit_first, eligible = map(binary, first.crop(area).split())
    valid_second, lit_second, eligible_second = map(binary, second.crop(area).split())
    for left, right in ((valid_first, valid_second), (eligible, eligible_second)):
        if ImageChops.difference(left, right).getbbox():
            raise ValueError("Changing bounce count changed the receiver mask")
    if ImageChops.subtract(lit_first, lit_second).getbbox():
        raise ValueError("Adding a bounce removed incoming light")
    if ImageChops.subtract(valid_first, eligible).getbbox() or ImageChops.subtract(lit_second, valid_first).getbbox():
        raise ValueError("Receiver mask channels disagree")
    delta = ImageChops.subtract(second_image.crop(area), first_image.crop(area))
    dimmer = ImageChops.subtract(first_image.crop(area), second_image.crop(area))
    if dimmer.getbbox():
        raise ValueError("Adding a bounce dimmed isolated GI")
    return {
        "eligiblePixels": count(eligible),
        "noValidReceiverPixels": count(ImageChops.subtract(eligible, valid_first)),
        "firstBounceLitPixels": count(lit_first),
        "secondBounceOnlyPixels": count(ImageChops.subtract(lit_second, lit_first)),
        "validStillDarkPixels": count(ImageChops.subtract(valid_first, lit_second)),
        "maxPureGiIncrease8Bit": max(maximum for _, maximum in delta.getextrema()),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/sponza-bounce-diagnostic")
    parser.add_argument("--brightness", type=float, default=3.0)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    config = json.loads((root / "config/config.json").read_bytes())
    screenshots = root / config["resourcePath"] / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    reports = {}
    images = {}
    for bounces in (1, 2):
        expected = {}
        shots = {}
        commands = []
        for mode in (115, 91):
            commands.extend((f"debugview {mode}", "camera get", "camera get"))
            for region, pose in ZONES["POSES"].items():
                filename = f"bounce_{stamp}_{bounces}_{mode}_{region}.bmp"
                expected[filename] = pose
                shots[(mode, region)] = filename
                commands.extend((ZONES["pose_command"](pose, filename), "camera get", "camera get"))
        log = ZONES["run_game"](root, game, output, f"bounce-{bounces}", commands, 100, 155, 0, 1,
                                second_bounce=bounces == 2)
        ready = ZONES["publications"](log)
        if (len(ready) != 4 or ready[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected)))
                or ("state=diagnostic bounces=2" in log) != (bounces == 2)):
            raise ValueError("The requested bounce payload was not resident before capture")
        ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=False)
        for (mode, region), filename in shots.items():
            with Image.open(screenshots / filename) as source:
                image = source.convert("RGB")
                image.save(output / f"{bounces}-bounce-{mode}-{region}.png")
                images[(bounces, mode, region)] = image

    tile = (400, 225)
    montage = Image.new("RGB", (tile[0] * 3, (tile[1] + 28) * 4), (23, 26, 30))
    labels = ImageDraw.Draw(montage)
    for region, label in enumerate(LABELS):
        first_mask, second_mask = (images[(value, 115, region)] for value in (1, 2))
        first, second = (images[(value, 91, region)] for value in (1, 2))
        reports[label] = summarize(first_mask, second_mask, first, second)
        row = (tile[1] + 28) * region
        for col, (name, image) in enumerate((
                ("receiver mask, 1 bounce", first_mask),
                ("isolated GI, 1 bounce", ImageEnhance.Brightness(first).enhance(args.brightness)),
                ("isolated GI, 2 bounces", ImageEnhance.Brightness(second).enhance(args.brightness)))):
            labels.text((col * tile[0] + 9, row + 7), f"{label} / {name}", fill="white")
            montage.paste(image.resize(tile, Image.Resampling.LANCZOS), (col * tile[0], row + 28))

    if not all(report["eligiblePixels"] and report["firstBounceLitPixels"] for report in reports.values()):
        raise ValueError("The four camera views did not capture the expected GI witnesses")
    if not any(report["maxPureGiIncrease8Bit"] for report in reports.values()):
        raise ValueError("The second bounce never changed the isolated GI image")
    montage.save(output / "bounce-comparison.png")
    (output / "validation.json").write_text(json.dumps(reports, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(reports, indent=2))


if __name__ == "__main__":
    main()
