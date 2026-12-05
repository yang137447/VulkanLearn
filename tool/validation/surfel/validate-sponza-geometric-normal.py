"""Compare material and depth-reconstructed normals without changing the GI cache."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import runpy

from PIL import Image, ImageChops, ImageDraw


TRANSPORT = runpy.run_path(str(Path(__file__).with_name("validate-sponza-transport.py")))
ZONES = TRANSPORT["ZONES"]
BOUNCE = TRANSPORT["BOUNCE"]
PALETTE = TRANSPORT["PALETTE"]
match_color = TRANSPORT["match_color"]
count = BOUNCE["count"]


def compare(material, geometric, audit):
    crop = (0, 66, material.width, material.height)
    material, geometric, audit = (image.crop(crop) for image in (material, geometric, audit))
    base = {name: match_color(material, color) for name, color in PALETTE.items()}
    changed = {name: match_color(geometric, color) for name, color in PALETTE.items()}
    fallback, reconstructed, different = map(BOUNCE["binary"], audit.split())
    eligible = ImageChops.lighter(fallback, reconstructed)
    if (ImageChops.darker(fallback, reconstructed).getbbox() or
            ImageChops.subtract(different, reconstructed).getbbox() or
            any(sum(count(mask) for mask in masks.values()) != count(eligible) for masks in (base, changed))):
        raise ValueError("Receiver categories disagree with the depth-normal audit")
    for name in ("noCellOrCandidate", "distance"):
        if ImageChops.difference(base[name], changed[name]).getbbox():
            raise ValueError(f"Normal-only comparison changed the {name} stage")
    for name in PALETTE:
        if ImageChops.darker(fallback, ImageChops.difference(base[name], changed[name])).getbbox():
            raise ValueError(f"A failed depth reconstruction did not keep the material normal ({name})")
    return {
        "eligiblePixels": count(eligible), "reconstructedPixels": count(reconstructed),
        "fallbackPixels": count(fallback), "normalAngleAboveThresholdPixels": count(different),
        "material": {name: count(mask) for name, mask in base.items()},
        "geometric": {name: count(mask) for name, mask in changed.items()},
        "addedValidPixels": count(ImageChops.subtract(changed["valid"], base["valid"])),
        "lostValidPixels": count(ImageChops.subtract(base["valid"], changed["valid"])),
        "normalRejectedToValidPixels": count(ImageChops.darker(base["normal"], changed["valid"])),
        "normalRejectedToPlanePixels": count(ImageChops.darker(base["normal"], changed["plane"])),
        "planeRejectedToValidPixels": count(ImageChops.darker(base["plane"], changed["valid"])),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output", default="artifacts/sponza-curtain-geometric-normal")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    output = root / args.output
    output.mkdir(parents=True, exist_ok=True)
    config = json.loads((root / "config/config.json").read_bytes())
    screenshots = root / config["resourcePath"] / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    scene = ZONES["SCENE"].replace(".json", "_left_receivers.json")
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    expected, shots = {}, {}
    commands = []
    for mode in (116, 117, 118):
        commands.extend((f"debugview {mode}", "camera get", "camera get"))
        for region, pose in ZONES["POSES"].items():
            filename = f"lookup_normal_{stamp}_{mode}_{region}.bmp"
            expected[filename] = pose
            shots[(mode, region)] = filename
            commands.extend((ZONES["pose_command"](pose, filename), "camera get", "camera get"))
    log = ZONES["run_game"](root, game, output, "normals", commands, 100, 170, 0, 1, scene=scene)
    ready = ZONES["publications"](log)
    if len(ready) != 4 or ready[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected))):
        raise ValueError("All curtain receiver blocks must be resident before capture")
    ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=False)
    images = {}
    for key, name in shots.items():
        with Image.open(screenshots / name) as source:
            images[key] = source.convert("RGB")
            images[key].save(output / f"{key[0]}-{key[1]}.png")
    report = {label: compare(*(images[(mode, region)] for mode in (116, 117, 118)))
              for region, label in enumerate(BOUNCE["LABELS"])}
    if not report["Left"]["reconstructedPixels"] or not report["Left"]["material"]["valid"]:
        raise ValueError("The curtain capture lacks a geometric-normal or receiver witness")

    preview = Image.new("RGB", (1440, 319), (24, 27, 31))
    draw = ImageDraw.Draw(preview)
    for column, (mode, label) in enumerate(((116, "Material normal"), (117, "Depth geometric normal"),
                                            (118, "Depth reconstruction audit"))):
        draw.text((column * 480 + 8, 7), label, fill="white")
        preview.paste(images[(mode, 0)].resize((480, 270), Image.Resampling.LANCZOS), (column * 480, 25))
    draw.text((8, 301), "Coverage: white valid, yellow normal, magenta plane | Audit: red fallback, green aligned, cyan angle > threshold",
              fill="white")
    preview.save(output / "left-normal-comparison.png")
    (output / "validation.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
