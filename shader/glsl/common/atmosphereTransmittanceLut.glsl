#ifndef VL_ATMOSPHERE_TRANSMITTANCE_LUT_GLSL
#define VL_ATMOSPHERE_TRANSMITTANCE_LUT_GLSL

#include "atmosphereSingleScattering.glsl"

float AtmosphereHorizonKm()
{
    return sqrt(atmosphereThicknessKm * (2.0 * atmosphereGroundKm + atmosphereThicknessKm));
}

vec3 AtmosphereSampleTransmittance(sampler2D lut, float altitude, float zenithCosine)
{
    bool hitsGround;
    float distance = AtmosphereRayLimit(altitude, zenithCosine, hitsGround);
    if (hitsGround)
        return vec3(0.0);

    float horizonKm = AtmosphereHorizonKm();
    float rho = sqrt(altitude * (2.0 * atmosphereGroundKm + altitude));
    float nearKm = atmosphereThicknessKm - altitude;
    vec2 unitCoord = clamp(vec2((distance - nearKm) / (rho + horizonKm - nearKm),
        rho / horizonKm), 0.0, 1.0);
    vec2 size = vec2(textureSize(lut, 0));
    return textureLod(lut, (unitCoord * (size - 1.0) + 0.5) / size, 0.0).rgb;
}

void AtmosphereIntegrateAerialSegment(sampler2D lut, float altitude, float viewUp,
    float sunUp, float viewSun, float distanceKm, out vec3 transmission, out vec3 radiance)
{
    bool hitsGround;
    float rayKm = min(distanceKm, AtmosphereRayLimit(altitude, viewUp, hitsGround));
    float radius = atmosphereGroundKm + altitude;
    const int steps = 16;
    vec2 totalColumn = vec2(0.0);
    radiance = vec3(0.0);
    for (int stepIndex = 0; stepIndex < steps; ++stepIndex)
    {
        float nearFraction = float(stepIndex) / float(steps);
        float farFraction = float(stepIndex + 1) / float(steps);
        float nearKm = rayKm * nearFraction * nearFraction;
        float farKm = rayKm * farFraction * farFraction;
        float offset = 0.5 * (nearKm + farKm);
        float sampleAltitude = AtmosphereAltitudeAlongRay(altitude, radius * viewUp, offset);
        float sampleSunUp = (radius * sunUp + offset * viewSun) / (atmosphereGroundKm + sampleAltitude);
        vec2 column = AtmosphereDensity(sampleAltitude) * (farKm - nearKm);
        radiance += AtmosphereTransmittance(totalColumn + 0.5 * column) *
            AtmosphereSampleTransmittance(lut, sampleAltitude, sampleSunUp) *
            AtmosphereScatteringSource(column, viewSun);
        totalColumn += column;
    }
    transmission = AtmosphereTransmittance(totalColumn);
}

#endif
