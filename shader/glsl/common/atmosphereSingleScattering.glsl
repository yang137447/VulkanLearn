#ifndef VL_ATMOSPHERE_SINGLE_SCATTERING_GLSL
#define VL_ATMOSPHERE_SINGLE_SCATTERING_GLSL

const float atmosphereGroundKm = 6360.0;
const float atmosphereThicknessKm = 100.0;
const vec3 atmosphereRayleighScatter = vec3(0.005802, 0.013558, 0.033100);
const float atmosphereMieScatter = 0.003996;
const float atmosphereMieExtinction = 0.004440;

float AtmosphereRayLimit(float altitude, float zenithCosine, out bool hitsGround)
{
    float radius = atmosphereGroundKm + altitude;
    float projection = radius * zenithCosine;
    float groundDelta = altitude * (radius + atmosphereGroundKm);
    float groundDiscriminant = projection * projection - groundDelta;
    hitsGround = projection < 0.0 && groundDiscriminant > 0.0;
    if (hitsGround)
        return groundDelta / (-projection + sqrt(groundDiscriminant));
    float topDelta = (atmosphereThicknessKm - altitude) *
        (radius + atmosphereGroundKm + atmosphereThicknessKm);
    float root = sqrt(projection * projection + topDelta);
    return projection > 0.0 ? topDelta / (root + projection) : root - projection;
}

float AtmosphereAltitudeAlongRay(float altitude, float projection, float distance)
{
    float radius = atmosphereGroundKm + altitude;
    float radiusDeltaSquared = distance * (distance + 2.0 * projection);
    return clamp(altitude + radiusDeltaSquared /
        (sqrt(radius * radius + radiusDeltaSquared) + radius), 0.0, atmosphereThicknessKm);
}

vec2 AtmosphereDensity(float altitude)
{
    return exp(-altitude / vec2(8.0, 1.2));
}

vec3 AtmosphereTransmittance(vec2 columnKm)
{
    return exp(-atmosphereRayleighScatter * columnKm.x - atmosphereMieExtinction * columnKm.y);
}

vec3 AtmosphereScatteringColumn(vec2 columnKm)
{
    return atmosphereRayleighScatter * columnKm.x + atmosphereMieScatter * columnKm.y;
}

vec3 AtmosphereIntegrateTransmittanceSegment(float altitude, float projection, float rayKm, int steps)
{
    float stepKm = rayKm / float(steps);
    vec2 columnKm = vec2(0.0);
    for (int sampleIndex = 0; sampleIndex < steps; ++sampleIndex)
    {
        float distance = (float(sampleIndex) + 0.5) * stepKm;
        columnKm += AtmosphereDensity(AtmosphereAltitudeAlongRay(altitude, projection, distance));
    }
    return AtmosphereTransmittance(columnKm * stepKm);
}

vec3 AtmosphereIntegrateSunTransmittance(float altitude, float zenithCosine, int steps)
{
    bool ground;
    float rayKm = AtmosphereRayLimit(altitude, zenithCosine, ground);
    return ground ? vec3(0.0) : AtmosphereIntegrateTransmittanceSegment(
        altitude, (atmosphereGroundKm + altitude) * zenithCosine, rayKm, steps);
}

vec3 AtmosphereScatteringSource(vec2 columnKm, float viewSunCosine)
{
    const float invFourPi = 0.07957747154594767;
    const float asymmetry = 0.8;
    float rayleighPhase = 0.75 * invFourPi * (1.0 + viewSunCosine * viewSunCosine);
    float miePhase = invFourPi * (1.0 - asymmetry * asymmetry) /
        pow(1.0 + asymmetry * asymmetry - 2.0 * asymmetry * viewSunCosine, 1.5);
    return atmosphereRayleighScatter * rayleighPhase * columnKm.x +
        atmosphereMieScatter * miePhase * columnKm.y;
}

vec3 AtmosphereIntegrateSingleScattering(
    float altitude, float viewUp, float sunUp, float viewSunCosine, int steps)
{
    bool ground;
    float stepKm = AtmosphereRayLimit(altitude, viewUp, ground) / float(steps);
    float radius = atmosphereGroundKm + altitude;
    vec2 viewColumnKm = vec2(0.0);
    vec3 radiance = vec3(0.0);
    for (int sampleIndex = 0; sampleIndex < steps; ++sampleIndex)
    {
        float distance = (float(sampleIndex) + 0.5) * stepKm;
        float sampleAltitude = AtmosphereAltitudeAlongRay(altitude, radius * viewUp, distance);
        float sampleSunUp = (radius * sunUp + distance * viewSunCosine) /
            (atmosphereGroundKm + sampleAltitude);
        vec2 columnKm = AtmosphereDensity(sampleAltitude) * stepKm;
        vec3 source = AtmosphereScatteringSource(columnKm, viewSunCosine);
        radiance += AtmosphereTransmittance(viewColumnKm + 0.5 * columnKm) *
            AtmosphereIntegrateSunTransmittance(sampleAltitude, sampleSunUp, steps) * source;
        viewColumnKm += columnKm;
    }
    return radiance;
}

#endif
