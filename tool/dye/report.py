"""Summarize dye colorway captures and palettes into report.md/report.json."""

from __future__ import annotations

import argparse
import json
from pathlib import Path

from PIL import Image, ImageChops, ImageStat


def load_palette(path: Path):
    image = Image.open(path).convert("RGBA")
    rows = []
    for group in range(11):
        values = [image.getpixel((column, group))[:3] for column in range(8)]
        mean = tuple(sum(pixel[channel] for pixel in values) // len(values) for channel in range(3))
        rows.append(mean)
    return rows


def capture_stats(path: Path):
    image = Image.open(path).convert("RGB")
    width, height = image.size
    crop = image.crop((int(width * 0.28), int(height * 0.03), int(width * 0.72), int(height * 0.97)))
    stat = ImageStat.Stat(crop)
    mean = tuple(int(value) for value in stat.mean)
    pixels = list(crop.getdata())
    saturated = 0
    for red, green, blue in pixels[::3]:
        maximum = max(red, green, blue)
        minimum = min(red, green, blue)
        if maximum - minimum > 24 and maximum > 30:
            saturated += 1
    sampled = max(1, len(range(0, len(pixels), 3)))
    return {
        "mean_rgb": mean,
        "saturation_coverage": round(saturated / float(sampled), 4),
        "crop": crop,
    }


def crop_diff(left: Image.Image, right: Image.Image):
    diff = ImageChops.difference(left, right)
    stat = ImageStat.Stat(diff)
    return round(sum(stat.mean) / 3.0, 2)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--screenshots", required=True)
    parser.add_argument("--previews", required=True)
    parser.add_argument("--colors", nargs="+", default=["c001", "c002", "c034", "c040"])
    parser.add_argument("--out", required=True)
    args = parser.parse_args()

    screenshot_root = Path(args.screenshots)
    preview_root = Path(args.previews)
    out = Path(args.out)
    data = {}
    for color in args.colors:
        palette = load_palette(preview_root / f"vl_preview_{color}" / f"b_f_5004a_dp5_dye_palette_{color}.tga")
        stats = capture_stats(screenshot_root / f"dye-{color}.bmp")
        data[color] = {
            "palette_group_means": palette,
            "mean_rgb": stats["mean_rgb"],
            "saturation_coverage": stats["saturation_coverage"],
            "crop": stats["crop"],
        }

    diffs = {}
    colors = list(args.colors)
    for index, left in enumerate(colors):
        for right in colors[index + 1:]:
            diffs[f"{left}-{right}"] = crop_diff(data[left]["crop"], data[right]["crop"])

    lines = [
        "# 谪星 5004 配色预览（VulkanLearn）",
        "",
        "同一 mesh/base atlas/DyeMap atlas，仅替换 16x16 palette。均值取画面中部角色区域。",
        "",
        "| 配色 | 平均 RGB | 有色像素占比 | palette 组均值(前3组) |",
        "| --- | --- | ---: | --- |",
    ]
    for color in colors:
        item = data[color]
        groups = "; ".join(
            f"g{index + 1}={value}" for index, value in enumerate(item["palette_group_means"][:3]))
        lines.append(
            f"| {color} | {item['mean_rgb']} | {item['saturation_coverage']:.1%} | {groups} |")
    lines += ["", "## 两两差异（0-255 平均绝对差）", "", "| 组合 | diff |", "| --- | ---: |"]
    for name, value in diffs.items():
        lines.append(f"| {name} | {value:.2f} |")
    lines += ["", "## 截图", ""]
    for color in colors:
        png = screenshot_root / f"dye-{color}.png"
        lines.append(f"### {color}")
        lines.append("")
        lines.append(f"![dye-{color}]({png.as_posix()})")
        lines.append("")

    flags = []
    for color in colors:
        if data[color]["saturation_coverage"] < 0.02:
            flags.append(f"{color}: 有色像素过低，检查 palette/UV")
        if max(data[color]["mean_rgb"]) > 245 and data[color]["saturation_coverage"] < 0.05:
            flags.append(f"{color}: 画面接近全白，检查贴图/过曝")
    if flags:
        lines += ["## 风险", ""] + [f"- {flag}" for flag in flags]

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(lines) + "\n", encoding="utf-8")
    payload = {
        "colors": {
            color: {key: value for key, value in data[color].items() if key != "crop"}
            for color in colors
        },
        "diffs": diffs,
        "flags": flags,
    }
    out.with_suffix(".json").write_text(json.dumps(payload, indent=2), encoding="utf-8")
    print(out)


if __name__ == "__main__":
    main()
