#version 450

#include "generate/M_deferredLightingParamter.glsl"
#include "../engine/gbufferCodec.glsl"
#include "../engine/deferredLighting.glsl"
#include "../engine/decalComposite.glsl"
#include "../engine/materialDebugView.glsl"
#include "surfelGiLookup.glsl"

layout(location = 0) in vec2 inUV;
// 单输出：旧 SSS 流程曾把结果拆成 diffuse / nonDiffuse / transmission / sssSource 四路，
// 由 sssComposition 负责合成。SSS 系列实现于 2026-09-12 清理后无人消费那份拆分，
// 因此这里回到直接写 sceneColor；将来重建 SSS / ThinTranslucent 时，由该模型自带合成 pass，
// 不要重新让所有模型都为它多写一路输出。
layout(location = 0) out vec4 outSceneColor;

// Set 3 是 RenderGraph 为“当前 pass 输入”预留的 descriptor set。
// 这里的 binding 顺序必须和 config/renderGraphConfig.json 中 deferredLighting.input 完全一致。
layout(set = 3, binding = 0) uniform sampler2D gbufferA;
layout(set = 3, binding = 1) uniform sampler2D gbufferB;
layout(set = 3, binding = 2) uniform sampler2D gbufferC;
layout(set = 3, binding = 3) uniform sampler2D gbufferD;
layout(set = 3, binding = 4) uniform sampler2D gbufferE;
layout(set = 3, binding = 5) uniform sampler2D gbufferVelocity;
layout(set = 3, binding = 6) uniform sampler2D gbufferF;
layout(set = 3, binding = 7) uniform sampler2D sceneColorBase;
layout(set = 3, binding = 8) uniform sampler2D sceneDepth;
layout(set = 3, binding = 10) uniform sampler2D dbufferA;
layout(set = 3, binding = 11) uniform sampler2D dbufferB;
layout(set = 3, binding = 12) uniform sampler2D dbufferC;
layout(set = 3, binding = 13) uniform sampler2D dbufferMask;
layout(set = 3, binding = 14) uniform sampler2D dbufferD;
layout(set = 3, binding = 16) uniform sampler2D dbufferEmissive;
GBufferData SampleGBuffer(vec2 uv)
{
    GBufferData data;
    data.gbufferA = texture(gbufferA, uv);
    data.gbufferB = texture(gbufferB, uv);
    data.gbufferC = texture(gbufferC, uv);
    data.gbufferD = texture(gbufferD, uv);
    data.gbufferE = texture(gbufferE, uv);
    data.gbufferVelocity = texture(gbufferVelocity, uv);
    data.gbufferF = texture(gbufferF, uv);
    data.sceneColorBase = texture(sceneColorBase, uv);
    return data;
}

float SurfelDiagnosticDepth(ivec2 texel, ivec2 extent)
{
    if (any(lessThan(texel, ivec2(0))) || any(greaterThanEqual(texel, extent)))
        return 1.0;
    return texelFetch(sceneDepth, texel, 0).r;
}

bool SurfelDiagnosticTangent(ivec2 texel, ivec2 extent, ivec2 axis, float depth,
                             vec3 center, out vec3 tangent)
{
    float minus = SurfelDiagnosticDepth(texel - axis, extent);
    float minusTwo = SurfelDiagnosticDepth(texel - 2 * axis, extent);
    float plus = SurfelDiagnosticDepth(texel + axis, extent);
    float plusTwo = SurfelDiagnosticDepth(texel + 2 * axis, extent);
    float minusError = max(minus, minusTwo) < 1.0 ? abs((minus - depth) - (minusTwo - minus)) : 1.0;
    float plusError = max(plus, plusTwo) < 1.0 ? abs((plus - depth) - (plusTwo - plus)) : 1.0;
    bool useMinus = minusError < plusError ||
                    (minusError == plusError && abs(minus - depth) < abs(plus - depth));
    float neighbor = useMinus ? minus : plus;
    float error = useMinus ? minusError : plusError;
    if (error > max(2e-6, 0.25 * abs(neighbor - depth)))
        return false;

    ivec2 offset = useMinus ? -axis : axis;
    vec2 uv = (vec2(texel + offset) + 0.5) / vec2(extent);
    vec3 point = ReconstructWorldPositionFromSceneDepth(uv, neighbor);
    tangent = useMinus ? center - point : point - center;
    return true;
}

bool TrySurfelDiagnosticNormal(vec2 uv, float depth, vec3 position, vec3 materialNormal, out vec3 normal)
{
    ivec2 extent = textureSize(sceneDepth, 0);
    ivec2 texel = ivec2(uv * vec2(extent));
    vec3 horizontal;
    vec3 vertical;
    if (!SurfelDiagnosticTangent(texel, extent, ivec2(1, 0), depth, position, horizontal) ||
        !SurfelDiagnosticTangent(texel, extent, ivec2(0, 1), depth, position, vertical))
        return false;
    vec3 unnormalized = cross(horizontal, vertical);
    float areaSquared = dot(unnormalized, unnormalized);
    if (!(areaSquared > 1e-14) || isinf(areaSquared))
        return false;
    normal = unnormalized * inversesqrt(areaSquared);
    if (dot(normal, materialNormal) < 0.0)
        normal = -normal;
    return true;
}

vec3 EvaluateGeometricSurfelGi(vec2 uv, float depth, vec3 position, vec3 materialNormal, bool eager,
                              out bool skippedReconstruction)
{
    int block;
    int cellIndex;
    vec3 toLight;
    bool prefersClearance;
    if (!eager &&
        (LocateSurfelGiCell(position, block, cellIndex, toLight, prefersClearance) != SURFEL_GI_PUBLISHED ||
         SurfelGiBlockTexel(block, cellIndex).y <= 0.0))
    {
        skippedReconstruction = true;
        return vec3(0.0);
    }

    skippedReconstruction = false;
    vec3 normal;
    if (!TrySurfelDiagnosticNormal(uv, depth, position, materialNormal, normal))
        normal = materialNormal;
    if (eager)
        return EvaluateSurfelGi(position, normal, SURFEL_GI_PROFILE_FULL);

    bool usedClearance;
    return EvaluateLocatedSurfelGi(block, cellIndex, position, normal, toLight, SURFEL_GI_PROFILE_FULL,
                                   usedClearance);
}

bool LoadSurfelProbe(ivec2 texel, ivec2 extent, out vec2 uv, out float depth, out vec3 position, out vec3 normal)
{
    depth = SurfelDiagnosticDepth(texel, extent);
    if (depth >= 1.0 ||
        DecodeGBufferShadingModel(texelFetch(gbufferB, texel, 0).a) != SHADING_MODEL_DEFAULT_LIT)
        return false;
    uv = (vec2(texel) + 0.5) / vec2(extent);
    position = ReconstructWorldPositionFromSceneDepth(uv, depth);
    normal = DecodeGBufferDirection(texelFetch(gbufferA, texel, 0).rgb);
    return true;
}

bool LacksSurfelReceiver(vec3 position, vec3 normal)
{
    return EvaluateSurfelGi(position, normal, SURFEL_GI_DEBUG_RECEIVER).r == 0.0;
}

vec3 DebugSurfelTile(ivec2 texel, ivec2 extent, bool fast)
{
    if (any(notEqual(texel % 16, ivec2(0))))
        return vec3(0.0);
    int first = 0;
    int second = 0;
    int eligible = 0;
    vec3 firstPosition;
    vec3 firstNormal;
    for (int index = 0; index < (fast ? 4 : 16); ++index)
    {
        int probe = fast ? 5 + 2 * (index % 2) + 8 * (index / 2) : index;
        ivec2 probeTexel = texel + ivec2(2) + 4 * ivec2(probe % 4, probe / 4);
        vec2 uv;
        float depth;
        vec3 position;
        vec3 normal;
        if (!LoadSurfelProbe(probeTexel, extent, uv, depth, position, normal))
            continue;
        ++eligible;
        if (second != 0 || !(fast ? SurfelTileCellIsEmpty(position) : LacksSurfelReceiver(position, normal)))
            continue;
        vec3 geometricNormal;
        if (!fast && TrySurfelDiagnosticNormal(uv, depth, position, normal, geometricNormal))
            normal = geometricNormal;
        if (first == 0)
        {
            first = probe + 1;
            firstPosition = position;
            firstNormal = normal;
        }
        else
        {
            vec3 separation = position - firstPosition;
            if (dot(firstNormal, normal) < (fast ? 0.9 : 0.98) ||
                max(abs(dot(separation, normal)), abs(dot(separation, firstNormal))) > (fast ? 4.0 : 0.1))
                second = probe + 1;
        }
    }
    return vec3(first, second, eligible) / 16.0;
}

vec3 DebugSurfelTileReference(ivec2 texel, ivec2 extent)
{
    vec2 uv;
    float depth;
    vec3 position;
    vec3 normal;
    if (!LoadSurfelProbe(texel, extent, uv, depth, position, normal))
        return vec3(0.0);
    float viewDepth = (uboVP.view * vec4(position, 1.0)).z;
    bool edge = false;
    const ivec2 offsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
    for (int neighbor = 0; neighbor < 4; ++neighbor)
    {
        ivec2 neighborTexel = texel + offsets[neighbor];
        if (any(lessThan(neighborTexel, ivec2(0))) || any(greaterThanEqual(neighborTexel, extent)))
            continue;
        float neighborDepth = SurfelDiagnosticDepth(neighborTexel, extent);
        vec2 neighborUv = (vec2(neighborTexel) + 0.5) / vec2(extent);
        vec3 neighborPosition = ReconstructWorldPositionFromSceneDepth(neighborUv, neighborDepth);
        edge = edge || neighborDepth >= 1.0 ||
            abs((uboVP.view * vec4(neighborPosition, 1.0)).z - viewDepth) > 10.0;
    }
    return vec3(LacksSurfelReceiver(position, normal) ? 1.0 : 0.0, 1.0, edge ? 1.0 : 0.0);
}

void main()
{
    int debugMode = uboVP.debugViewMode;
    if (debugMode >= 123 && debugMode <= 126)
    {
        ivec2 extent = textureSize(sceneDepth, 0);
        ivec2 texel = ivec2(inUV * vec2(extent));
        vec3 result = vec3(0.0);
        if (debugMode == 123 || debugMode == 126)
            result = DebugSurfelTile(texel, extent, debugMode == 126);
        else if (debugMode == 124)
            result = DebugSurfelTileReference(texel, extent);
        outSceneColor = vec4(result, 1.0);
        return;
    }
    GBufferData gbuffer = SampleGBuffer(inUV);
    MaterialSurface surface = DecodeGBufferSurface(gbuffer);
    vec3 lookupNormal = surface.worldNormal;
    ApplyDecalDBuffer(
        surface,
        texture(dbufferA, inUV),
        texture(dbufferB, inUV),
        texture(dbufferC, inUV),
        texture(dbufferD, inUV),
        texture(dbufferMask, inUV));

    float deviceDepth = texture(sceneDepth, inUV).r;
    surface.worldPosition = ReconstructWorldPositionFromSceneDepth(inUV, deviceDepth);
    bool acceptsSurfelGi = deviceDepth < 1.0 && surface.shadingModel == SHADING_MODEL_DEFAULT_LIT;
    if (debugMode == 127)
    {
        outSceneColor = vec4(acceptsSurfelGi ?
            DebugPublishedSurfels(surface.worldPosition, lookupNormal) : vec3(0.0), 1.0);
        return;
    }
    bool profilesSurfelGi = (debugMode >= SURFEL_GI_PROFILE_FULL &&
                             debugMode <= SURFEL_GI_PROFILE_DEPTH_MOMENTS) ||
                            debugMode == SURFEL_GI_PROFILE_HYBRID ||
                            debugMode == SURFEL_GI_PROFILE_GEOMETRIC ||
                            debugMode == SURFEL_GI_PROFILE_GEOMETRIC_EAGER;
    if (debugMode == 92 || debugMode == SURFEL_GI_DEBUG_ZONES)
    {
        outSceneColor = vec4(acceptsSurfelGi ?
            DebugSurfelGiCoverage(surface.worldPosition, debugMode == SURFEL_GI_DEBUG_ZONES) : vec3(0.0), 1.0);
        return;
    }
    if (debugMode == SURFEL_GI_DEBUG_COMPARE_HYBRID || debugMode == SURFEL_GI_DEBUG_COMPARE_DEFAULT)
    {
        int candidateMode = debugMode == SURFEL_GI_DEBUG_COMPARE_DEFAULT ? 0 : SURFEL_GI_PROFILE_HYBRID;
        outSceneColor = vec4(acceptsSurfelGi ?
            DebugSurfelGiComparison(surface.worldPosition, lookupNormal, candidateMode) : vec3(0.0), 1.0);
        return;
    }
    if (debugMode == SURFEL_GI_DEBUG_RECEIVER)
    {
        vec2 receiver = acceptsSurfelGi ?
            EvaluateSurfelGi(surface.worldPosition, lookupNormal, debugMode).rg : vec2(0.0);
        outSceneColor = vec4(receiver, acceptsSurfelGi ? 1.0 : 0.0, 1.0);
        return;
    }
    if (debugMode == SURFEL_GI_DEBUG_RECEIVER_REJECTION ||
        debugMode == SURFEL_GI_DEBUG_GEOMETRIC_REJECTION || debugMode == SURFEL_GI_DEBUG_GEOMETRIC_NORMAL)
    {
        outSceneColor = vec4(0.0, 0.0, 0.0, 1.0);
        if (!acceptsSurfelGi)
            return;
        vec3 diagnosticNormal = lookupNormal;
        if (debugMode != SURFEL_GI_DEBUG_RECEIVER_REJECTION)
        {
            vec3 reconstructedNormal;
            bool rebuilt = TrySurfelDiagnosticNormal(inUV, deviceDepth, surface.worldPosition,
                lookupNormal, reconstructedNormal);
            if (debugMode == SURFEL_GI_DEBUG_GEOMETRIC_NORMAL)
            {
                outSceneColor.rgb = rebuilt ?
                    vec3(0.0, 1.0, dot(reconstructedNormal, lookupNormal) < 0.98 ? 1.0 : 0.0) :
                    vec3(1.0, 0.0, 0.0);
                return;
            }
            if (rebuilt)
                diagnosticNormal = reconstructedNormal;
        }
        outSceneColor.rgb = EvaluateSurfelGi(surface.worldPosition, diagnosticNormal, SURFEL_GI_DEBUG_RECEIVER_REJECTION);
        return;
    }

    if (debugMode == SURFEL_GI_DEBUG_COMPARE_GEOMETRIC_GATE)
    {
        outSceneColor = vec4(0.0, 0.0, 0.0, 1.0);
        if (!acceptsSurfelGi)
            return;
        bool ignored;
        bool skipped;
        vec3 eager = EvaluateGeometricSurfelGi(inUV, deviceDepth, surface.worldPosition, lookupNormal, true, ignored);
        vec3 gated = EvaluateGeometricSurfelGi(inUV, deviceDepth, surface.worldPosition, lookupNormal, false, skipped);
        outSceneColor.rgb = vec3(any(notEqual(eager, gated)) ? 1.0 : 0.0,
                                 any(greaterThan(eager, vec3(1e-6))) ? 1.0 : 0.0, skipped ? 1.0 : 0.0);
        return;
    }

    DeferredLightingResult lighting = ShadeDeferredSurfaceDetailed(
        surface,
        shadowMap,
        localShadowMap);
    vec3 surfelDiffuse = vec3(0.0);
    if (acceptsSurfelGi)
    {
        bool geometricLookup = debugMode == SURFEL_GI_DEBUG_GEOMETRIC_LIGHT ||
                               debugMode == SURFEL_GI_PROFILE_GEOMETRIC ||
                               debugMode == SURFEL_GI_PROFILE_GEOMETRIC_EAGER;
        bool skipped;
        vec3 irradiance = geometricLookup ?
            EvaluateGeometricSurfelGi(inUV, deviceDepth, surface.worldPosition, lookupNormal,
                debugMode == SURFEL_GI_PROFILE_GEOMETRIC_EAGER, skipped) :
            EvaluateSurfelGi(surface.worldPosition, lookupNormal, debugMode);
        surfelDiffuse = irradiance * (surface.baseColor * (1.0 - surface.metallic) / PI);
        lighting.indirectDiffuse += surfelDiffuse;
        ResolveDeferredLightingComposition(surface, lighting);
    }
    if (debugMode == 91 || debugMode == SURFEL_GI_DEBUG_DEPTH_MOMENTS ||
        debugMode == SURFEL_GI_DEBUG_HYBRID || debugMode == SURFEL_GI_DEBUG_GEOMETRIC_LIGHT)
    {
        outSceneColor = vec4(surfelDiffuse * surface.ambientOcclusion, 1.0);
        return;
    }
    vec4 finalColor = vec4(lighting.finalColor, surface.opacity);
    // 自发光 decal 在直接/间接光之后附加，不能被 CSM/局部阴影或 IBL 调制。
    finalColor.rgb += ResolveDecalEmissive(
        texture(dbufferEmissive, inUV));
    if (profilesSurfelGi)
    {
        outSceneColor = finalColor;
        return;
    }
    MaterialDebugLightingData debugLighting = CreateMaterialDebugLightingData(
        lighting.shadow,
        lighting.shadowCascadeIndex,
        lighting.directLighting,
        lighting.indirectDiffuse,
        lighting.indirectSpecular);
    outSceneColor = ResolveMaterialDebugView(
        surface,
        debugLighting,
        finalColor);
}
