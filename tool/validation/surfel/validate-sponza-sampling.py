"""Compare Sponza receiver coverage with an alternate sampler or added curtain proxy."""

import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import runpy

from PIL import Image, ImageChops, ImageDraw, ImageEnhance


TRANSPORT = runpy.run_path(str(Path(__file__).with_name("validate-sponza-transport.py")))
ZONES = TRANSPORT["ZONES"]
BOUNCE = TRANSPORT["BOUNCE"]
PALETTE = TRANSPORT["PALETTE"]
match_color = TRANSPORT["match_color"]
count = BOUNCE["count"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-directory", default="build-surfel")
    parser.add_argument("--output")
    variants = parser.add_mutually_exclusive_group()
    variants.add_argument("--left-proxy", action="store_true", help="Compare the manual curtain proxy")
    variants.add_argument("--auto-proxy", action="store_true", help="Compare the projected curtain proxy")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[3]
    added_proxy = args.left_proxy or args.auto_proxy
    output = root / (args.output or ("artifacts/sponza-auto-proxy" if args.auto_proxy
                                     else "artifacts/sponza-left-proxy" if args.left_proxy
                                     else "artifacts/sponza-sampling-diagnostic"))
    output.mkdir(parents=True, exist_ok=True)
    config = json.loads((root / "config/config.json").read_bytes())
    resources = root / config["resourcePath"]
    screenshots = resources / "Generated/Screenshots"
    game = root / args.build_directory / "bin/main_game.exe"
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    images, metrics = {}, {}
    left_light = {}
    original = ZONES["SCENE"]
    variant = ("Generated/Validation/QA_sponza_gi_zones_auto_receivers.json" if args.auto_proxy
               else original.replace(".json", "_left_receivers.json"))
    comparison = "projected" if args.auto_proxy else "curtain" if args.left_proxy else "edge"
    options = (("area", 0, original), (comparison, 0 if added_proxy else 54,
                                        variant if added_proxy else original))
    if added_proxy:
        baseline, patched = (json.loads((resources / path).read_bytes()) for path in (original, variant))
        old_groups, new_groups = (scene["surfelGiProxy"] for scene in (baseline, patched))
        if (any(baseline[name] != patched[name] for name in ("objects", "surfelGiZones", "surfelGiVisibility"))
                or old_groups != new_groups[:-1] or new_groups[-1]["role"] != "receiver"):
            raise ValueError("Curtain comparison changed more than the added receiver patch")
    for mode, bound, scene in options:
        expected = {
            f"sampling_{stamp}_{mode}_{region}.bmp": pose for region, pose in ZONES["POSES"].items()
        }
        mask_names = list(expected)
        commands = ("debugview 116", "camera get", "camera get",
                    *(ZONES["pose_command"](pose, name) for name, pose in expected.items()))
        if added_proxy:
            pose = ZONES["POSES"][0]
            for view, label in ((0, "left-lit"), (91, "left-gi")):
                filename = f"sampling_{stamp}_{mode}_{label}.bmp"
                commands += (f"debugview {view}", "camera get", "camera get", ZONES["pose_command"](pose, filename))
                expected[filename] = pose
        log = ZONES["run_game"](root, game, output, mode, commands, 110, 145, 0, 1,
                                edge_bounded=bound != 0, scene=scene)
        ready = ZONES["publications"](log)
        samples = re.search(r"state=sampling receiverEdgeCm=([\d.]+) receivers=(\d+) total=(\d+)", log)
        packed = re.findall(r"state=baked block=([0-3]) bytes=(\d+)", log)
        if (not samples or float(samples[1]) != bound or len(packed) != 4 or len(ready) != 4 or
                ready[-1].start() >= ZONES["screenshot_index"](log, next(iter(expected)))):
            raise ValueError(f"{mode}: expected all four blocks from the requested sampler")
        metrics[mode] = {"receiverEdgeCm": bound, "receivers": int(samples[2]), "total": int(samples[3]),
                         "packedBytes": sum(int(size) for _, size in packed)}
        ZONES["PATH_HELPERS"]["capture_identities"](log, expected, consecutive=not added_proxy)
        for region, filename in enumerate(mask_names):
            with Image.open(screenshots / filename) as source:
                image = source.convert("RGB")
                images[(mode, region)] = image
                image.save(output / f"{mode}-{region}.png")
        if added_proxy:
            for label, filename in zip(("left-lit", "left-gi"), list(expected)[len(mask_names):]):
                with Image.open(screenshots / filename) as source:
                    image = source.convert("RGB")
                    image.save(output / f"{mode}-{label}.png")
                    if label == "left-gi":
                        left_light[mode] = image
    if metrics["area"]["total"] - metrics["area"]["receivers"] != (
            metrics[comparison]["total"] - metrics[comparison]["receivers"]):
        raise ValueError("Receiver refinement changed the source-only sample count")

    tile_width, tile_height, caption = 480, 270, 26
    montage = Image.new("RGB", (tile_width * 2, (tile_height + caption) * 4), (24, 27, 31))
    draw = ImageDraw.Draw(montage)
    views = {}
    added_left = None
    for region, name in enumerate(BOUNCE["LABELS"]):
        masks = {}
        areas = {}
        report = {}
        for column, mode in enumerate(("area", comparison)):
            image = images[(mode, region)]
            crop = image.crop((0, 66, image.width, image.height))
            rejection = {label: count(match_color(crop, color)) for label, color in PALETTE.items()}
            eligible = ImageChops.invert(match_color(crop, (0, 0, 0)))
            if sum(rejection.values()) != count(eligible):
                raise ValueError(f"{name}/{mode}: unknown color in receiver diagnostic")
            areas[mode] = eligible
            masks[mode] = match_color(crop, PALETTE["valid"])
            report[mode] = rejection
            x = column * tile_width
            y = region * (tile_height + caption)
            draw.text((x + 8, y + 6), f"{name} / {mode} / valid {rejection['valid']:,} px", fill="white")
            montage.paste(image.resize((tile_width, tile_height), Image.Resampling.LANCZOS), (x, y + caption))
        if ImageChops.difference(areas["area"], areas[comparison]).getbbox():
            raise ValueError(f"{name}: sampling changed the visible receiver geometry")
        added = ImageChops.subtract(masks[comparison], masks["area"])
        report["addedValidPixels"] = count(added)
        report["lostValidPixels"] = count(ImageChops.subtract(masks["area"], masks[comparison]))
        views[name] = report
        if region == 0:
            added_left = added

    montage.save(output / "sampling-comparison.png")
    report = {"payload": metrics, "views": views}
    if added_proxy:
        if views["Left"]["addedValidPixels"] == 0:
            raise ValueError("The curtain patch did not add valid left receiver pixels")
        report["curtainTriangles"] = len(new_groups[-1]["triangles"])
        before, after = left_light["area"], left_light[comparison]
        crop = (0, 66, before.width, before.height)
        gain = ImageChops.darker(added_left, TRANSPORT["maximum_channel"](
            ImageChops.subtract(after.crop(crop), before.crop(crop))))
        report["leftNewReceiverLighting"] = {"pixelsAtLeast2LevelsBrighter": sum(gain.histogram()[2:]),
                                             "maxIncrease8Bit": gain.getextrema()[1]}
        preview = Image.new("RGB", (960, 592), (24, 27, 31))
        labels = ImageDraw.Draw(preview)
        for col, (mode, label) in enumerate((("area", "Original proxy"), (comparison, "Added curtain triangles"))):
            for row, (image, view) in enumerate(((images[(mode, 0)], "receiver coverage"),
                                                (ImageEnhance.Brightness(left_light[mode]).enhance(3), "isolated GI x3"))):
                x, y = col * 480, row * 296
                labels.text((x + 8, y + 6), f"{label} / {view}", fill="white")
                preview.paste(image.resize((480, 270), Image.Resampling.LANCZOS), (x, y + 26))
        preview.save(output / "left-curtain-comparison.png")
    (output / "validation.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
