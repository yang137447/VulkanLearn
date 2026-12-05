"""Measure bilinear reconstruction of a GPU-generated transmittance table."""

import math
from pathlib import Path
import random
import subprocess
import tempfile

from verify_atmosphere_gpu import build_probe, compile_shader
from verify_atmosphere_single_scattering import (
    GROUND_KM, TOP_KM, directional_transmittance, ray_limit, require,
)


WIDTH, HEIGHT = 256, 64
THICKNESS = TOP_KM - GROUND_KM
HORIZON = math.sqrt(TOP_KM**2 - GROUND_KM**2)


def reconstruct(lut, altitude, cosine):
    radius = GROUND_KM + altitude
    distance, blocked = ray_limit(radius, cosine)
    if blocked:
        return (0.0, 0.0, 0.0)
    rho = math.sqrt(radius**2 - GROUND_KM**2)
    near = TOP_KM - radius
    span = rho + HORIZON - near
    x = min(1.0, max(0.0, (distance - near) / span)) * (WIDTH - 1)
    y = min(1.0, rho / HORIZON) * (HEIGHT - 1)
    x0, y0 = int(x), int(y)
    x1, y1 = min(x0 + 1, WIDTH - 1), min(y0 + 1, HEIGHT - 1)
    tx, ty = x - x0, y - y0
    return tuple(
        (1 - ty) * ((1 - tx) * lut[y0 * WIDTH + x0][channel] + tx * lut[y0 * WIDTH + x1][channel])
        + ty * ((1 - tx) * lut[y1 * WIDTH + x0][channel] + tx * lut[y1 * WIDTH + x1][channel])
        for channel in range(3)
    )


def test_rays():
    rng = random.Random(20261204)
    for _ in range(300):
        yield rng.uniform(0, THICKNESS), rng.uniform(-1, 1)
    for altitude in (0, 0.001, 0.1, 1.2, 8, 30, 60, 99.9, THICKNESS):
        radius = GROUND_KM + altitude
        tangent = -math.sqrt(radius**2 - GROUND_KM**2) / radius
        for offset in (-1e-3, -1e-5, 1e-5, 1e-3, 0.01, 0.1):
            yield altitude, tangent + offset
        yield altitude, 1.0
    yield 0.0, 0.0


def read_rows(command, count, inputs=None):
    result = subprocess.run(command, input=inputs, text=True, capture_output=True)
    require(result.returncode == 0, f"GPU LUT probe failed:\n{result.stderr}{result.stdout}")
    diagnostics = "\n".join(line for line in result.stdout.splitlines() if not line.startswith("LUT "))
    require(not any(marker in result.stderr + diagnostics for marker in ("Validation Error", "SYNC-HAZARD", "VUID-")),
            f"Vulkan validation reported an error:\n{diagnostics}\n{result.stderr}")
    print(result.stderr.strip())
    rows = [tuple(map(float, line.split()[1:])) for line in result.stdout.splitlines() if line.startswith("LUT ")]
    require(len(rows) == count, "unexpected GPU result count")
    require(all(len(texel) == 4 and texel[3] == 1.0
                and all(0.0 <= value <= 1.0 for value in texel[:3]) for texel in rows),
            "invalid or unwritten GPU result")
    return rows


def main():
    root = Path(__file__).resolve().parents[2]
    cases = list(test_rays())
    inputs = "\n".join(f"{altitude:.17g} {cosine:.17g} 0 0" for altitude, cosine in cases)
    with tempfile.TemporaryDirectory(prefix="vl-atmosphere-lut-") as work:
        source = root / "shader/glsl/atmosphere/transmittanceLut.comp"
        executable, shader = build_probe(work, source, "VL_TRANSMITTANCE_BUFFER_PROBE")
        lut = read_rows([executable, shader, "--lut"], WIDTH * HEIGHT)
        texture_shader = Path(work) / "texture.spv"
        sample_shader = Path(work) / "sample.spv"
        compile_shader(source, texture_shader)
        compile_shader(Path(__file__).with_name("atmosphereTransmittanceTextureProbe.comp"), sample_shader)
        sampled = read_rows([executable, texture_shader, "--texture", sample_shader], len(cases), inputs)
    worst_abs = worst_relative = worst_texture_delta = 0.0
    blocked = 0
    for (altitude, cosine), rgba in zip(cases, sampled):
        expected = directional_transmittance(GROUND_KM + altitude, cosine, 2048)
        baseline = reconstruct(lut, altitude, cosine)
        blocked += int(ray_limit(GROUND_KM + altitude, cosine)[1])
        for value, buffer_value, reference in zip(rgba[:3], baseline, expected):
            error = abs(value - reference)
            if reference == 0.0:
                require(value == buffer_value == 0.0, f"ground light leak at altitude={altitude}, mu={cosine}")
            require(error <= max(0.02 * reference, 2e-4),
                    f"altitude={altitude}, mu={cosine}: texture {value:.8g}, reference {reference:.8g}")
            require(abs(buffer_value - reference) <= max(0.02 * reference, 2e-4),
                    f"FP32 baseline regression at altitude={altitude}, mu={cosine}")
            texture_delta = abs(value - buffer_value)
            require(texture_delta <= 7e-4,
                    f"texture {value:.8g} differs from FP32 {buffer_value:.8g} at altitude={altitude}, mu={cosine}")
            worst_texture_delta = max(worst_texture_delta, texture_delta)
            worst_abs = max(worst_abs, error)
            if reference >= 0.01:
                worst_relative = max(worst_relative, error / reference)
    print(f"PASS: GPU RGBA16F {WIDTH}x{HEIGHT}, {len(cases)} rays ({blocked} occluded), "
          f"max absolute error {worst_abs:.6g}, max relative error {worst_relative:.3%} (reference >= 0.01), "
          f"max delta vs FP32 bilinear {worst_texture_delta:.6g}")


if __name__ == "__main__":
    main()
