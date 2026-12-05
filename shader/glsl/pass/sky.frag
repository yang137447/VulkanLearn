#version 450

#include "../common/commonUbo.glsl"
#include "../common/proceduralSky.glsl"
#include "../common/atmosphereSkyViewLut.glsl"
#include "../common/atmosphereBrightStars.glsl"

layout(set = 0, binding = 1) uniform samplerCube environmentCube;
layout(set = 0, binding = 2) uniform sampler2D atmosphereSkyView;
layout(set = 0, binding = 3) uniform sampler2D atmosphereTransmittance;

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

vec3 GetViewRayWS(vec2 uv)
{
    vec2 ndc = uv * 2.0f - 1.0f;
    vec4 clipPos = vec4(ndc, 1.0f, 1.0f);
    vec4 viewPos = uboVP.invProjection * clipPos;
    vec3 viewDir = normalize(viewPos.xyz / viewPos.w);
    return normalize((uboVP.invView * vec4(viewDir, 0.0f)).xyz);
}

vec3 CelestialDiskRadiance(vec3 worldDir)
{
    float altitude = uboVP.cloudControls.y;
    bool ground;
    AtmosphereRayLimit(altitude, worldDir.y, ground);
    vec3 sun = uboVP.sunDirectionIntensity.xyz;
    vec3 moon = uboVP.zenithColor.xyz;
    float sunRadius = uboVP.sunColorAngularRadius.w;
    float moonRadius = uboVP.zenithColor.w;
    float sunDistance = length(cross(worldDir, sun));
    float moonDistance = length(cross(worldDir, moon));
    float sunEdge = max(fwidth(sunDistance) * 0.5, 1e-6);
    float moonEdge = max(fwidth(moonDistance) * 0.5, 1e-6);
    if (ground)
        return vec3(0.0);
    float solarDisk = dot(worldDir, sun) > 0.0
        ? 1.0 - smoothstep(sin(sunRadius) - sunEdge, sin(sunRadius) + sunEdge, sunDistance) : 0.0;
    float lunarDisk = dot(worldDir, moon) > 0.0
        ? 1.0 - smoothstep(sin(moonRadius) - moonEdge, sin(moonRadius) + moonEdge, moonDistance) : 0.0;
    if (solarDisk == 0.0 && lunarDisk == 0.0)
        return vec3(0.0);

    vec3 acrossDisk = (worldDir - moon * dot(worldDir, moon)) / sin(moonRadius);
    vec3 surfaceNormal = acrossDisk - moon * sqrt(max(0.0, 1.0 - dot(acrossDisk, acrossDisk)));
    float moonLight = max(0.0, dot(surfaceNormal, uboVP.horizonColor.xyz));
    vec3 disks = vec3(solarDisk / (atmospherePi * sin(sunRadius) * sin(sunRadius)) +
        lunarDisk * moonLight * (0.12 / atmospherePi));
    return disks * AtmosphereSampleTransmittance(atmosphereTransmittance, altitude, worldDir.y);
}

vec3 NightSkyRadiance(vec3 direction, vec3 sky, float pixelAngle)
{
    float altitude = uboVP.cloudControls.y;
    float night = 1.0 - smoothstep(sin(radians(-18.0)), sin(radians(-4.0)), uboVP.sunDirectionIntensity.y);
    if (night <= 0.0 || direction.y < sin(AtmosphereHorizonElevation(altitude)))
        return vec3(0.0);

    vec3 transmittance = AtmosphereSampleTransmittance(atmosphereTransmittance, altitude, direction.y);
    vec3 moon = uboVP.zenithColor.xyz;
    vec3 halo = vec3(0.0);
    if (moon.y > 0.0)
    {
        float angleSquared = dot(direction - moon, direction - moon);
        const float asymmetry = 0.985;
        float phase = (1.0 - asymmetry * asymmetry) * 0.07957747155 /
            pow((1.0 - asymmetry) * (1.0 - asymmetry) + asymmetry * angleSquared, 1.5);
        vec3 moonTransmission = AtmosphereSampleTransmittance(atmosphereTransmittance, altitude, moon.y);
        halo = (uboVP.scatteringControls.w / 120000.0) * phase *
            (1.0 - transmittance) * moonTransmission;
    }

    vec3 equatorial = vec3(dot(direction, uboVP.sunColorAngularRadius.xyz),
        dot(direction, uboVP.groundColor.xyz), dot(direction, uboVP.scatteringControls.xyz));
    float width = max(pixelAngle, 0.0004);
    float stars = 0.0;
    for (int index = 0; index < brightStars.length(); ++index)
    {
        vec3 entry = brightStars[index];
        vec2 position = radians(entry.xy);
        vec3 star = vec3(cos(position.y) * cos(position.x), cos(position.y) * sin(position.x), sin(position.y));
        vec3 delta = equatorial - star;
        float profile = 1.0 - smoothstep(0.0, width * width * 2.25, dot(delta, delta));
        stars += profile * pow(10.0, -0.4 * entry.z);
    }
    float background = dot(sky + halo, vec3(0.2126, 0.7152, 0.0722));
    float contrast = 1.0 / (1.0 + background * 350.0);
    return night * (halo + stars * 0.014 * contrast * transmittance);
}

void main()
{
    vec3 worldDir = GetViewRayWS(inUV);
    if (uboVP.environmentType == 2)
    {
        vec3 sky = AtmosphereSampleSkyDirection(atmosphereSkyView, worldDir,
            uboVP.sunDirectionIntensity.xyz, uboVP.cloudControls.y);
        if (uboVP.cloudControls.z > 0.5)
        {
            sky += CelestialDiskRadiance(worldDir);
            if (uboVP.cloudControls.w > 0.5)
                sky += NightSkyRadiance(worldDir, sky, max(length(dFdx(worldDir)), length(dFdy(worldDir))));
        }
        outColor = vec4(sky * uboVP.sunDirectionIntensity.w, 1.0);
        return;
    }
    // 背景天空直接读取每帧最新状态；低频 IBL 派生资源按独立预算渐进更新，
    // 因而视觉天空可以连续变化而不必同步执行全量重建。
    vec3 skyColor = uboVP.environmentType == 1
        ? EvaluateProceduralSky(worldDir)
        : textureLod(environmentCube, worldDir, 0.0).rgb;
    skyColor *= uboVP.environmentIntensity;
    outColor = vec4(skyColor, 1.0f);
}
