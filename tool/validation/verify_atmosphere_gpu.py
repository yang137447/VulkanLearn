"""Compile and run the headless Vulkan probe against the double-precision reference."""

import math
import os
from pathlib import Path
import subprocess
import tempfile

from verify_atmosphere_single_scattering import (
    GROUND_KM,
    directional_transmittance,
    require,
    sky_radiance,
)


CASES = (
    ("noon zenith", 0.0, 90.0, 70.0, 0.0),
    ("near zenith sun", 0.0, 89.9, 90.0, 0.0),
    ("low sun horizon", 0.0, 0.0, 2.0, 0.0),
    ("low sun opposite azimuth", 0.0, 0.0, 2.0, 180.0),
    ("twilight zenith", 0.0, 90.0, -3.0, 0.0),
    ("deep night zenith", 0.0, 90.0, -20.0, 0.0),
    ("surface ray into ground", 0.0, -1.0, 30.0, 0.0),
    ("elevated descending ray", 8.0, -10.0, 15.0, 45.0),
    ("elevated unobstructed grazing ray", 8.0, -2.0, -2.0, 90.0),
    ("atmosphere top", 100.0, 90.0, 90.0, 0.0),
)


def compare(executable, shader):
    inputs = []
    reference = []
    for name, altitude, view, sun, azimuth in CASES:
        view_up = math.sin(math.radians(view))
        sun_up = math.sin(math.radians(sun))
        view_sun_cosine = view_up * sun_up + (
            math.cos(math.radians(view)) * math.cos(math.radians(sun))
            * math.cos(math.radians(azimuth))
        )
        inputs.append(f"{altitude} {view_up:.12g} {sun_up:.12g} {view_sun_cosine:.12g}")
        matched = (
            directional_transmittance(GROUND_KM + altitude, sun_up, 512)
            + sky_radiance(altitude, view, sun, azimuth, 512)
        )
        refined = (
            directional_transmittance(GROUND_KM + altitude, sun_up, 1024)
            + sky_radiance(altitude, view, sun, azimuth, 1024)
        )
        reference.append((matched, refined))

    result = subprocess.run(
        [executable, shader], input="\n".join(inputs), text=True, capture_output=True
    )
    require(result.returncode == 0, f"GPU probe exited {result.returncode}:\n{result.stderr}{result.stdout}")
    require("Validation Error" not in result.stderr + result.stdout, "Vulkan validation reported an error")
    print(result.stderr.strip())
    rows = result.stdout.splitlines()
    require(len(rows) == len(CASES), "unexpected GPU result count")
    max_matched = max_refined = 0.0
    for case, row, (matched, refined) in zip(CASES, rows, reference):
        name = case[0]
        actual = tuple(map(float, row.split()))
        require(len(actual) == 6, f"{name}: incomplete RGB readback")
        require(all(math.isfinite(value) and value >= 0.0 for value in actual),
                f"{name}: invalid GPU result {actual}")
        matched_error = compare_row(name, actual, matched, 0.001, 512)
        refined_error = compare_row(name, actual, refined, 0.01, 1024)
        max_matched = max(max_matched, matched_error)
        max_refined = max(max_refined, refined_error)
        print(f"{name}: relative delta vs 512 {matched_error:.4%}, vs 1024 {refined_error:.4%}")
    print(f"PASS: {len(CASES)} cases; worst relative deltas {max_matched:.4%} / {max_refined:.4%}"
          " (CPU channels >= 1e-5)")


def compare_row(name, actual, expected, tolerance, steps):
    worst = 0.0
    for gpu, cpu in zip(actual, expected):
        if cpu == 0.0:
            require(gpu == 0.0, f"{name}: expected exact zero, got {gpu}")
        difference = abs(gpu - cpu)
        require(difference <= max(1e-8, tolerance * cpu),
                f"{name}: GPU {gpu:.9g} differs from CPU/{steps} {cpu:.9g}")
        if cpu >= 1e-5:
            worst = max(worst, difference / cpu)
    return worst


def compile_shader(source, shader, *defines):
    sdk = os.environ.get("VULKAN_SDK")
    require(bool(sdk), "VULKAN_SDK is required; use the Vulkan SDK and MinGW g++")
    sdk = Path(sdk)
    validation = Path(__file__).resolve().parent
    shader_root = validation.parents[1] / "shader/glsl"
    subprocess.run(
        [sdk / "Bin/glslc.exe", "-O", "--target-env=vulkan1.2", "-I", shader_root,
         *(f"-D{define}" for define in defines), source, "-o", shader],
        check=True,
    )
    subprocess.run([sdk / "Bin/spirv-val.exe", "--target-env", "vulkan1.2", shader], check=True)
    return sdk


def build_probe(work, source, *defines):
    validation = Path(__file__).resolve().parent
    executable = Path(work) / "probe.exe"
    shader = Path(work) / "probe.spv"
    sdk = compile_shader(source, shader, *defines)
    subprocess.run(
        ["g++", "-std=c++17", "-O2", "-I", sdk / "Include",
         validation / "atmosphereSingleScatteringProbe.cpp", sdk / "Lib/vulkan-1.lib", "-o", executable],
        check=True,
    )
    return executable, shader


def main():
    with tempfile.TemporaryDirectory(prefix="vl-atmosphere-") as work:
        compare(*build_probe(work, Path(__file__).with_name("atmosphereSingleScatteringProbe.comp")))


if __name__ == "__main__":
    main()
