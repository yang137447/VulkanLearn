"""Double-precision spherical Rayleigh/Mie reference, with no GPU or assets."""

import math


GROUND_KM = 6360.0
TOP_KM = 6460.0
RAYLEIGH_HEIGHT_KM = 8.0
MIE_HEIGHT_KM = 1.2
RAYLEIGH_SCATTER = (0.005802, 0.013558, 0.033100)
MIE_SCATTER = 0.003996
MIE_EXTINCTION = 0.004440
MIE_ASYMMETRY = 0.8


def ray_limit(radius, zenith_cosine):
    projection = radius * zenith_cosine
    ground_discriminant = projection**2 - (radius - GROUND_KM) * (radius + GROUND_KM)
    if projection < 0.0 and ground_discriminant > 0.0:
        return -projection - math.sqrt(ground_discriminant), True
    top_discriminant = projection**2 + (TOP_KM - radius) * (TOP_KM + radius)
    return -projection + math.sqrt(top_discriminant), False


def densities(radius):
    altitude = max(0.0, radius - GROUND_KM)
    return (
        math.exp(-altitude / RAYLEIGH_HEIGHT_KM),
        math.exp(-altitude / MIE_HEIGHT_KM),
    )


def optical_depth(radius, zenith_cosine, distance, steps):
    step = distance / steps
    rayleigh = mie = 0.0
    for sample in range(steps):
        offset = (sample + 0.5) * step
        sample_radius = math.sqrt(radius**2 + offset * (offset + 2.0 * radius * zenith_cosine))
        rayleigh_density, mie_density = densities(sample_radius)
        rayleigh += rayleigh_density * step
        mie += mie_density * step
    return rayleigh, mie


def transmittance(rayleigh_depth, mie_depth):
    return tuple(
        math.exp(-scatter * rayleigh_depth - MIE_EXTINCTION * mie_depth)
        for scatter in RAYLEIGH_SCATTER
    )


def directional_transmittance(radius, zenith_cosine, steps):
    distance, occluded = ray_limit(radius, zenith_cosine)
    if occluded:
        return (0.0, 0.0, 0.0)
    return transmittance(*optical_depth(radius, zenith_cosine, distance, steps))


def sky_radiance(altitude, view_elevation, sun_elevation, azimuth_delta, steps):
    radius = GROUND_KM + altitude
    view_up = math.sin(math.radians(view_elevation))
    sun_up = math.sin(math.radians(sun_elevation))
    phase_cosine = view_up * sun_up + (
        math.cos(math.radians(view_elevation))
        * math.cos(math.radians(sun_elevation))
        * math.cos(math.radians(azimuth_delta))
    )
    rayleigh_phase = 3.0 * (1.0 + phase_cosine**2) / (16.0 * math.pi)
    asymmetry = MIE_ASYMMETRY
    mie_phase = (1.0 - asymmetry**2) / (
        4.0 * math.pi * (1.0 + asymmetry**2 - 2.0 * asymmetry * phase_cosine)**1.5
    )
    distance, _ = ray_limit(radius, view_up)
    step = distance / steps
    rgb = [0.0, 0.0, 0.0]
    view_rayleigh = view_mie = 0.0
    for sample in range(steps):
        offset = (sample + 0.5) * step
        sample_radius = math.sqrt(radius**2 + offset * (offset + 2.0 * radius * view_up))
        sample_sun_up = (radius * sun_up + offset * phase_cosine) / sample_radius
        sun_rgb = directional_transmittance(sample_radius, sample_sun_up, steps)
        rayleigh_density, mie_density = densities(sample_radius)
        segment_rayleigh = rayleigh_density * step
        segment_mie = mie_density * step
        view_rgb = transmittance(
            view_rayleigh + 0.5 * segment_rayleigh, view_mie + 0.5 * segment_mie
        )
        for channel, scatter in enumerate(RAYLEIGH_SCATTER):
            source = scatter * rayleigh_density * rayleigh_phase + MIE_SCATTER * mie_density * mie_phase
            rgb[channel] += view_rgb[channel] * sun_rgb[channel] * source * step
        view_rayleigh += segment_rayleigh
        view_mie += segment_mie
    return tuple(rgb)


def require(condition, message):
    if not condition:
        raise SystemExit(f"FAIL: {message}")


def main():
    thickness = TOP_KM - GROUND_KM
    expected = transmittance(
        -RAYLEIGH_HEIGHT_KM * math.expm1(-thickness / RAYLEIGH_HEIGHT_KM),
        -MIE_HEIGHT_KM * math.expm1(-thickness / MIE_HEIGHT_KM),
    )
    vertical = directional_transmittance(GROUND_KM, 1.0, 2048)
    require(all(abs(actual - target) < 1e-6 for actual, target in zip(vertical, expected)),
            "vertical transmittance differs from the analytic exponential column")
    low_sun = directional_transmittance(GROUND_KM, math.sin(math.radians(2.0)), 512)
    require(0.0 < low_sun[2] < low_sun[1] < low_sun[0] < vertical[0] <= 1.0,
            "low sun must be attenuated and reddened")
    require(directional_transmittance(GROUND_KM, -0.01, 512) == (0.0, 0.0, 0.0),
            "ground must occlude a below-horizon sun")
    require(directional_transmittance(TOP_KM, 1.0, 512) == (1.0, 1.0, 1.0),
            "outward ray at atmosphere top must have no optical depth")

    cases = (
        ("noon zenith", 90.0, 70.0, 0.0),
        ("low sun horizon", 0.0, 2.0, 0.0),
        ("twilight zenith", 90.0, -3.0, 0.0),
    )
    reference = {}
    for name, view, sun, azimuth in cases:
        coarse = sky_radiance(0.0, view, sun, azimuth, 512)
        fine = sky_radiance(0.0, view, sun, azimuth, 1024)
        require(all(math.isfinite(value) and value > 0.0 for value in fine),
                f"{name}: expected finite positive radiance")
        error = max(abs(actual - target) / target for actual, target in zip(coarse, fine))
        require(error < 0.01, f"{name}: relative refinement delta {error:.3%} exceeds 1%")
        reference[name] = fine
        print(f"{name}: RGB={tuple(round(value, 9) for value in fine)}, refinement={error:.3%}")
    require(reference["noon zenith"][2] > reference["noon zenith"][0],
            "the noon zenith must be blue-dominant")
    require(reference["low sun horizon"][0] > reference["low sun horizon"][2],
            "the horizon near a low sun must be red-dominant")
    require(sky_radiance(0.0, 90.0, -20.0, 0.0, 512) == (0.0, 0.0, 0.0),
            "deep-night zenith must be dark in the solar single-scattering model")
    print("PASS: analytic column, ground shadow, RGB trends and integration refinement")


if __name__ == "__main__":
    main()
