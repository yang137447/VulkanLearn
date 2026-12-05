#version 450

#include "../common/commonUbo.glsl"
#include "../common/atmosphereTransmittanceLut.glsl"
#include "../common/volumetricCloudDensity.glsl"

layout(location = 0) in vec2 inPassUV;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 1) uniform sampler2D atmosphereTransmittance;
layout(set = 3, binding = 0) uniform sampler2D sceneDepth;

bool CloudSphereBounds(float altitude, float projection, float shellAltitude, out vec2 bounds)
{
    float delta = (shellAltitude - altitude) * (2.0 * atmosphereGroundKm + shellAltitude + altitude);
    float discriminant = projection * projection + delta;
    if (discriminant <= 0.0)
        return false;
    float root = sqrt(discriminant);
    float farMagnitude = root + abs(projection);
    bounds = projection >= 0.0 ? vec2(-farMagnitude, delta / farMagnitude)
                              : vec2(-delta / farMagnitude, farMagnitude);
    return true;
}

float CloudLightTransmission(vec3 positionKm, vec3 lightDirection, float detailWeight)
{
    float distance = clamp((uboVP.cloudLayer.x + uboVP.cloudLayer.y - positionKm.y) /
        max(lightDirection.y, 0.01), 0.0, 6.0);
    int steps = detailWeight > 0.0 ? 5 : 1;
    float segment = distance / float(steps);
    float column = 0.0;
    for (int index = 0; index < steps; ++index)
        column += CloudDensity(positionKm + lightDirection * ((float(index) + 0.5) * segment), detailWeight);
    return exp(-column * segment * uboVP.cloudLayer.w);
}

void main()
{
    outColor = vec4(0.0);
    if (uboVP.environmentType != 2 || uboVP.cloudLayer.z <= 0.0 ||
        uboVP.cloudLayer.w <= 0.0 || uboVP.debugViewMode != 0)
        return;

    ivec2 extent = textureSize(sceneDepth, 0);
    ivec2 pixel = clamp(ivec2(inPassUV * vec2(extent)), ivec2(0), extent - 1);
    float depth = texelFetch(sceneDepth, pixel, 0).r;
    vec4 view = uboVP.invProjection * vec4(inPassUV * 2.0 - 1.0, depth, 1.0);
    vec3 offset = mat3(uboVP.invView) * view.xyz / view.w;
    vec3 ray = normalize(offset);
    vec3 origin = uboVP.cameraPosition * 1e-5;
    float base = uboVP.cloudLayer.x;
    float top = base + uboVP.cloudLayer.y;
    vec3 radialOrigin = origin + vec3(0.0, atmosphereGroundKm, 0.0);
    vec3 up = normalize(radialOrigin);
    float altitude = origin.y + dot(origin.xz, origin.xz) / (length(radialOrigin) + radialOrigin.y);
    float projection = dot(radialOrigin, ray);
    vec2 outer;
    if (!CloudSphereBounds(altitude, projection, top, outer))
        return;
    float start = max(0.0, outer.x);
    bool hitsGround;
    float end = min(outer.y, AtmosphereRayLimit(clamp(altitude, 0.0, atmosphereThicknessKm),
        dot(up, ray), hitsGround));
    if (depth < 1.0)
        end = min(end, length(offset) * 1e-5);
    vec2 inner;
    if (CloudSphereBounds(altitude, projection, base, inner) && inner.y > start)
    {
        if (inner.x <= start)
            start = inner.y;
        else
            end = min(end, inner.x);
    }
    const float maxEntryDistanceKm = 320.0;
    const float maxTraceLengthKm = 24.0;
    end = min(end, start + maxTraceLengthKm);
    if (start > maxEntryDistanceKm || end <= start)
        return;

    vec3 sun = uboVP.sunDirectionIntensity.xyz;
    vec3 moon = uboVP.zenithColor.xyz;
    bool sunUp = sun.y > 0.0;
    bool moonUp = uboVP.cloudControls.z > 0.5 && moon.y > 0.0;
    vec3 light = sunUp ? sun : moon;
    float lightPower = sunUp ? 1.0 : moonUp ? 0.008 * clamp(uboVP.scatteringControls.w / 0.26, 0.0, 2.0) : 0.0;
    float viewLight = clamp(dot(ray, light), -1.0, 1.0);
    float edgeLight = 0.46 + 0.32 * pow(max(viewLight, 0.0), 8.0);
    vec3 ambient = vec3(0.075, 0.12, 0.18) * smoothstep(-0.16, 0.22, sun.y) +
        vec3(0.10, 0.15, 0.22) * (sunUp ? 0.0 : lightPower);
    int steps = int(clamp(ceil((end - start) / 0.35), 32.0, 128.0));
    float segment = (end - start) / float(steps);
    vec3 radiance = vec3(0.0);
    float transmission = 1.0;
    float weightedDistance = 0.0;
    int index = 0;
    int emptySteps = 0;
    bool fineMarch = steps <= 32;
    while (index < steps)
    {
        if (!fineMarch)
        {
            int probeSteps = min(3, steps - index);
            float probeDistance = start + (float(index) + 0.5 * float(probeSteps)) * segment;
            vec3 probePosition = origin + ray * probeDistance;
            probePosition.y = AtmosphereAltitudeAlongRay(altitude, projection, probeDistance);
            float probeDetail = 1.0 - smoothstep(16.0, 64.0, probeDistance);
            if (CloudDensity(probePosition, probeDetail, true) < 0.001)
            {
                index += probeSteps;
                continue;
            }
            fineMarch = true;
            emptySteps = 0;
        }
        float distance = start + (float(index) + 0.5) * segment;
        ++index;
        vec3 samplePosition = origin + ray * distance;
        samplePosition.y = AtmosphereAltitudeAlongRay(altitude, projection, distance);
        float detailWeight = 1.0 - smoothstep(16.0, 64.0, distance);
        float density = CloudDensity(samplePosition, detailWeight);
        if (density < 0.001)
        {
            ++emptySteps;
            fineMarch = steps <= 32 || emptySteps < 3;
            continue;
        }
        emptySteps = 0;
        float opacity = 1.0 - exp(-density * segment * uboVP.cloudLayer.w);
        float weight = transmission * opacity;
        if (lightPower > 0.0)
        {
            float lightUp = dot(radialOrigin + ray * distance, light) /
                (atmosphereGroundKm + samplePosition.y);
            vec3 sunlight = lightPower * AtmosphereSampleTransmittance(
                atmosphereTransmittance, samplePosition.y, lightUp);
            float lightTransmission = CloudLightTransmission(samplePosition, light, detailWeight);
            radiance += weight * sunlight * (0.12 + edgeLight * lightTransmission);
        }
        radiance += weight * ambient;
        weightedDistance += weight * distance;
        transmission *= 1.0 - opacity;
        if (transmission < 0.005)
            break;
    }
    float opacity = 1.0 - transmission;
    if (opacity <= 1e-5)
        return;
    vec3 airTransmission;
    vec3 airRadiance;
    float cloudDistance = weightedDistance / opacity;
    AtmosphereIntegrateAerialSegment(atmosphereTransmittance, clamp(altitude, 0.0, atmosphereThicknessKm),
        dot(up, ray), dot(up, sun), clamp(dot(ray, sun), -1.0, 1.0), cloudDistance,
        airTransmission, airRadiance);
    float airVisibility = dot(airTransmission, vec3(0.2126, 0.7152, 0.0722));
    float farBlend = smoothstep(24.0, 64.0, cloudDistance);
    float contrast = mix(1.0, smoothstep(0.15, 0.65, airVisibility), farBlend);
    outColor = vec4((radiance * airTransmission + opacity * airRadiance) *
        uboVP.sunDirectionIntensity.w, opacity) * contrast;
}
