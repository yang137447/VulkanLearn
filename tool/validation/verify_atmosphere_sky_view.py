"""Compare Vulkan Sky View LUT samples with direct double-precision integration."""

import math
from pathlib import Path
import tempfile

from verify_atmosphere_gpu import build_probe, compile_shader
from verify_atmosphere_lut import read_rows
from verify_atmosphere_single_scattering import GROUND_KM, require, sky_radiance


def test_rays(altitude, sun):
    horizon = -math.degrees(math.acos(GROUND_KM / (GROUND_KM + altitude)))
    return (
        (90, 0), (45, 170), (max(horizon, sun), 0), (max(horizon, sun), 2.4),
        (horizon + 0.02, 0), (horizon + 0.2, 42.3), (horizon + 0.2, -42.3),
        (horizon + 0.02, 180), (horizon - 0.02, 0),
        (horizon - 0.2, 71.7), (-45, 104.3), (-90, 0),
    )


def main():
    validation = Path(__file__).resolve().parent
    shaders = validation.parents[1] / "shader/glsl/atmosphere"
    with tempfile.TemporaryDirectory(prefix="vl-atmosphere-sky-view-") as work:
        executable, transmittance = build_probe(work, shaders / "transmittanceLut.comp")
        sky = Path(work) / "sky.spv"
        sample = Path(work) / "sample.spv"
        multi_sky = Path(work) / "multi-sky.spv"
        multi_lut = Path(work) / "multi-lut.spv"
        compile_shader(shaders / "skyViewLut.comp", sky, "VL_ATMOSPHERE_PUSH_CONSTANT_PROBE")
        compile_shader(shaders / "skyViewLut.comp", multi_sky,
                       "VL_ATMOSPHERE_PUSH_CONSTANT_PROBE", "VL_ATMOSPHERE_MULTI_PROBE")
        compile_shader(shaders / "multiScatteringLut.comp", multi_lut)
        compile_shader(validation / "atmosphereSkyViewProbe.comp", sample)
        max_error = max_relative = 0.0
        zero_rays = count = 0
        for altitude, sun in ((0, 70), (0, 2), (0, -3), (0, -20), (0.001, 2), (8, 15), (8, -2)):
            rays = test_rays(altitude, sun)
            inputs = "\n".join(
                f"{math.radians(elevation):.17g} {math.radians(azimuth):.17g} 0 0"
                for elevation, azimuth in rays
            )
            samples = read_rows([executable, transmittance, "--sky-view", sky, sample,
                                 str(altitude), str(math.radians(sun))], len(rays), inputs)
            if altitude == 0 and sun in (70, 2, -3):
                multiple = read_rows([executable, transmittance, "--sky-view", multi_sky, sample,
                                      str(altitude), str(math.radians(sun)), multi_lut], len(rays), inputs)
                increments = []
                for (elevation, _), single, combined in zip(rays, samples, multiple):
                    if elevation < 0:
                        require(combined[:3] == (0.0, 0.0, 0.0), "black ground emitted radiance")
                    for before, after in zip(single[:3], combined[:3]):
                        require(after >= before, f"sun={sun}: negative multiple-scattering increment")
                        increments.append(after - before)
                require(max(increments) > 1e-4, f"sun={sun}: missing multiple-scattering contribution")
                print(f"Sun {sun} deg: max linear radiance increment {max(increments):.6g}", flush=True)
            require(samples[5] == samples[6], "azimuth mirror symmetry failed")
            count += len(rays)
            for (elevation, azimuth), actual in zip(rays, samples):
                expected = sky_radiance(altitude, elevation, sun, azimuth, 768)
                label = f"altitude={altitude}, sun={sun}, view={elevation:.5f}, azimuth={azimuth}"
                if expected == (0.0, 0.0, 0.0):
                    require(actual[:3] == expected, f"{label}: expected zero, got {actual[:3]}")
                    zero_rays += 1
                for gpu, cpu in zip(actual, expected):
                    error = abs(gpu - cpu)
                    require(error <= max(0.05 * cpu, 1e-5),
                            f"{label}: GPU {gpu:.8g}, CPU {cpu:.8g}")
                    max_error = max(max_error, error)
                    if cpu >= 1e-3:
                        max_relative = max(max_relative, error / cpu)
    print(f"PASS: {count} Sky View LUT rays ({zero_rays} zero), max absolute error {max_error:.6g}, "
          f"max relative error {max_relative:.3%} (reference >= 0.001)")


if __name__ == "__main__":
    main()
