#version 450

#include "../common/commonUbo.glsl"
#include "../common/atmosphereTransmittanceLut.glsl"

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 1) uniform sampler2D atmosphereTransmittance;
layout(set = 3, binding = 0) uniform sampler2D opaqueColor;
layout(set = 3, binding = 1) uniform sampler2D sceneDepth;
layout(set = 3, binding = 2) uniform sampler2D volumetricCloudColor;

float ViewDepth(float depth)
{
    vec4 view = uboVP.invProjection * vec4(0.0, 0.0, depth, 1.0);
    return -view.z / view.w;
}

vec4 UpsampleCloud(vec2 uv, float depth)
{
    ivec2 lowSize = textureSize(volumetricCloudColor, 0);
    ivec2 depthSize = textureSize(sceneDepth, 0);
    vec2 coordinate = uv * vec2(lowSize) - 0.5;
    ivec2 origin = ivec2(floor(coordinate));
    vec2 fraction = fract(coordinate);
    float targetDepth = depth < 1.0 ? ViewDepth(depth) : 0.0;
    vec4 sum = vec4(0.0);
    float totalWeight = 0.0;
    for (int row = 0; row < 2; ++row)
    for (int column = 0; column < 2; ++column)
    {
        ivec2 lowPixel = clamp(origin + ivec2(column, row), ivec2(0), lowSize - 1);
        vec2 sampleUV = (vec2(lowPixel) + 0.5) / vec2(lowSize);
        float sourceDepth = texelFetch(sceneDepth, ivec2(sampleUV * vec2(depthSize)), 0).r;
        if ((sourceDepth >= 1.0) != (depth >= 1.0))
            continue;
        if (depth < 1.0 && abs(ViewDepth(sourceDepth) - targetDepth) > max(100.0, targetDepth * 0.05))
            continue;
        float weight = (column == 0 ? 1.0 - fraction.x : fraction.x) *
            (row == 0 ? 1.0 - fraction.y : fraction.y);
        sum += weight * texelFetch(volumetricCloudColor, lowPixel, 0);
        totalWeight += weight;
    }
    return totalWeight > 1e-5 ? sum / totalWeight : vec4(0.0);
}

vec3 ApplyAerialPerspective(vec3 scene, float depth)
{
    vec4 viewPos = uboVP.invProjection * vec4(inUV * 2.0 - 1.0, depth, 1.0);
    vec3 sceneOffset = mat3(uboVP.invView) * (viewPos.xyz / viewPos.w);
    float distanceCm = length(sceneOffset);
    vec3 ray = sceneOffset / max(distanceCm, 1e-6);
    float originKm = clamp(uboVP.cameraPosition.y * 1e-5, 0.0, atmosphereThicknessKm);
    vec3 sun = uboVP.sunDirectionIntensity.xyz;
    vec3 transmission;
    vec3 radiance;
    AtmosphereIntegrateAerialSegment(atmosphereTransmittance, originKm, ray.y, sun.y,
        clamp(dot(ray, sun), -1.0, 1.0), distanceCm * 1e-5, transmission, radiance);
    return scene * transmission + radiance * uboVP.sunDirectionIntensity.w;
}

void main()
{
    if (uboVP.environmentType != 2 || uboVP.debugViewMode != 0)
        discard;
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(sceneDepth, pixel, 0).r;
    bool aerial = uboVP.cloudControls.x > 0.5 && depth < 1.0;
    bool cloudEnabled = uboVP.cloudLayer.z > 0.0 && uboVP.cloudLayer.w > 0.0;
    vec4 cloud = cloudEnabled ? UpsampleCloud(inUV, depth) : vec4(0.0);
    if (!aerial && cloud.a <= 0.0)
        discard;
    vec4 scene = texelFetch(opaqueColor, pixel, 0);
    vec3 color = aerial ? ApplyAerialPerspective(scene.rgb, depth) : scene.rgb;
    outColor = vec4(color * (1.0 - cloud.a) + cloud.rgb, scene.a);
}
