#ifndef VL_ATMOSPHERE_SKY_VIEW_LUT_GLSL
#define VL_ATMOSPHERE_SKY_VIEW_LUT_GLSL

#include "atmosphereTransmittanceLut.glsl"

const float atmospherePi = 3.141592653589793;
const float atmosphereHalfPi = 0.5 * atmospherePi;

float AtmosphereHorizonElevation(float altitude)
{
    return -atan(sqrt(altitude * (2.0 * atmosphereGroundKm + altitude)) / atmosphereGroundKm);
}

vec3 AtmosphereSampleSkyView(sampler2D lut, float altitude, float elevation, float sunAzimuthDelta)
{
    float horizon = AtmosphereHorizonElevation(altitude);
    bool hitsGround = elevation < horizon;
    float span = hitsGround ? atmosphereHalfPi + horizon : atmosphereHalfPi - horizon;
    vec2 size = vec2(textureSize(lut, 0));
    float halfRows = size.y * 0.5;
    float fraction = clamp(abs(elevation - horizon) / span, 0.0, 1.0);
    float row = (hitsGround ? pow(fraction, 1.0 / 3.0) : sqrt(fraction)) * (halfRows - 1.0);
    if (!hitsGround)
        row += halfRows;
    float azimuth = abs(sunAzimuthDelta);
    float column = clamp(azimuth / atmospherePi, 0.0, 1.0) * (size.x - 1.0);
    return textureLod(lut, (vec2(column, row) + 0.5) / size, 0.0).rgb;
}

vec3 AtmosphereSampleSkyDirection(sampler2D lut, vec3 direction, vec3 sunDirection, float altitude)
{
    vec2 sun = sunDirection.xz;
    vec2 view = direction.xz;
    float horizontal = length(sun) * length(view);
    float azimuth = horizontal > 1e-6 ? acos(clamp(dot(sun, view) / horizontal, -1.0, 1.0)) : 0.0;
    return AtmosphereSampleSkyView(lut, altitude, asin(clamp(direction.y, -1.0, 1.0)), azimuth);
}

#endif
