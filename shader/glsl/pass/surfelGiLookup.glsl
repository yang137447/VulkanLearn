#ifndef VL_SURFEL_GI_LOOKUP_GLSL
#define VL_SURFEL_GI_LOOKUP_GLSL

#ifdef VL_SURFEL_GI_TILE_FEEDBACK
layout(set = 0, binding = 2) uniform sampler2D surfelGiBasis;
layout(set = 0, binding = 3) uniform sampler2D surfelGiBasisUpper;
layout(set = 0, binding = 4) uniform sampler2D surfelGiBasisThird;
layout(set = 0, binding = 5) uniform sampler2D surfelGiBasisFourth;
#else
layout(set = 3, binding = 17) uniform sampler2D surfelGiBasis;
layout(set = 3, binding = 18) uniform sampler2D surfelGiBasisUpper;
layout(set = 3, binding = 19) uniform sampler2D surfelGiBasisThird;
layout(set = 3, binding = 20) uniform sampler2D surfelGiBasisFourth;
#endif

const int SURFEL_GI_NO_COVERAGE = 0;
const int SURFEL_GI_PENDING = 1;
const int SURFEL_GI_PUBLISHED = 2;
const int SURFEL_GI_PROFILE_FULL = 96;
const int SURFEL_GI_PROFILE_NO_SEGMENTS = 97;
const int SURFEL_GI_PROFILE_CELL_ONLY = 98;
const int SURFEL_GI_PROFILE_DEPTH_MOMENTS = 99;
const int SURFEL_GI_DEBUG_DEPTH_MOMENTS = 109;
const int SURFEL_GI_PROFILE_HYBRID = 110;
const int SURFEL_GI_DEBUG_HYBRID = 111;
const int SURFEL_GI_DEBUG_COMPARE_HYBRID = 112;
const int SURFEL_GI_DEBUG_COMPARE_DEFAULT = 113;
const int SURFEL_GI_DEBUG_ZONES = 114;
const int SURFEL_GI_DEBUG_RECEIVER = 115;
const int SURFEL_GI_DEBUG_RECEIVER_REJECTION = 116;
const int SURFEL_GI_DEBUG_GEOMETRIC_REJECTION = 117;
const int SURFEL_GI_DEBUG_GEOMETRIC_NORMAL = 118;
const int SURFEL_GI_DEBUG_GEOMETRIC_LIGHT = 119;
const int SURFEL_GI_PROFILE_GEOMETRIC = 120;
const int SURFEL_GI_DEBUG_COMPARE_GEOMETRIC_GATE = 121;
const int SURFEL_GI_PROFILE_GEOMETRIC_EAGER = 122;

vec3 SurfelGiRejectionColor(int stage)
{
    if (stage == 0) return vec3(0, 0, 1);
    if (stage == 1) return vec3(0, 1, 1);
    if (stage == 2) return vec3(1, 1, 0);
    if (stage == 3) return vec3(1, 0, 1);
    if (stage == 4) return vec3(1, 0, 0);
    if (stage == 5) return vec3(0, 1, 0);
    return vec3(1);
}
const float SURFEL_GI_SIGNATURE = 31418.0;
const float SURFEL_GI_ZONED_SIGNATURE = 31419.0;

vec4 SurfelGiTexel(sampler2D basis, int index)
{
    return texelFetch(basis, ivec2(index % 256, index / 256), 0);
}

vec4 SurfelGiHeader(sampler2D basis)
{
    if (textureSize(basis, 0).x != 256)
        return vec4(0.0);
    return SurfelGiTexel(basis, 0);
}

vec4 SurfelGiBlockHeader(int block)
{
    if (block == 0) return SurfelGiHeader(surfelGiBasis);
    if (block == 1) return SurfelGiHeader(surfelGiBasisUpper);
    if (block == 2) return SurfelGiHeader(surfelGiBasisThird);
    return SurfelGiHeader(surfelGiBasisFourth);
}

bool IsSurfelGiSignature(float signature)
{
    return signature == SURFEL_GI_SIGNATURE || signature == SURFEL_GI_ZONED_SIGNATURE;
}

int LocateSurfelGiCell(sampler2D layoutBasis, int layoutBlock, float signature, vec3 position,
                       out int block, out int cellIndex, out bool prefersClearance)
{
    vec4 grid = SurfelGiTexel(layoutBasis, 1);
    ivec3 dimensions = ivec3(SurfelGiTexel(layoutBasis, 2).xyz);
    vec3 cellPosition = (position - grid.xyz) / grid.w;
    if (any(isnan(cellPosition)) || any(lessThan(cellPosition, vec3(0.0))) ||
        any(greaterThanEqual(cellPosition, vec3(dimensions))))
        return SURFEL_GI_NO_COVERAGE;

    ivec3 cell = ivec3(cellPosition);
    vec3 splitInfo = SurfelGiTexel(layoutBasis, 3).xyz;
    int axis = int(splitInfo.x);
    int split = int(splitInfo.y);
    prefersClearance = splitInfo.z > 0.0;
    int headerSize = 4;
    if (signature == SURFEL_GI_ZONED_SIGNATURE)
    {
        headerSize = 5;
        ivec3 zones = ivec3(SurfelGiTexel(layoutBasis, 4).xyz);
        if (cell.y >= zones.z)
        {
            block = 3;
            cell.y -= zones.z;
            dimensions.y -= zones.z;
        }
        else
        {
            dimensions.y = zones.z;
            if (cell.z < zones.x)
            {
                block = 0;
                dimensions.z = zones.x;
            }
            else if (cell.z < zones.y)
            {
                block = 1;
                cell.z -= zones.x;
                dimensions.z = zones.y - zones.x;
            }
            else
            {
                block = 2;
                cell.z -= zones.y;
                dimensions.z -= zones.y;
            }
        }
    }
    else
    {
        block = split != 0 && cell[axis] >= split ? 1 : 0;
        if (block == 1)
        {
            cell[axis] -= split;
            dimensions[axis] -= split;
        }
        else if (split != 0)
            dimensions[axis] = split;
    }
    if (block != layoutBlock && SurfelGiBlockHeader(block).w != signature)
        return SURFEL_GI_PENDING;
    cellIndex = headerSize + cell.x + dimensions.x * (cell.y + dimensions.y * cell.z);
    return SURFEL_GI_PUBLISHED;
}

int LocateSurfelGiCell(vec3 position, out int block, out int cellIndex, out vec3 toLight,
                       out bool prefersClearance)
{
    vec4 lowerHeader = SurfelGiHeader(surfelGiBasis);
    if (IsSurfelGiSignature(lowerHeader.w))
    {
        toLight = lowerHeader.xyz;
        return LocateSurfelGiCell(surfelGiBasis, 0, lowerHeader.w, position, block, cellIndex, prefersClearance);
    }
    vec4 upperHeader = SurfelGiHeader(surfelGiBasisUpper);
    if (IsSurfelGiSignature(upperHeader.w))
    {
        toLight = upperHeader.xyz;
        return LocateSurfelGiCell(surfelGiBasisUpper, 1, upperHeader.w, position, block, cellIndex, prefersClearance);
    }
    vec4 thirdHeader = SurfelGiHeader(surfelGiBasisThird);
    if (thirdHeader.w == SURFEL_GI_ZONED_SIGNATURE)
    {
        toLight = thirdHeader.xyz;
        return LocateSurfelGiCell(surfelGiBasisThird, 2, thirdHeader.w, position, block, cellIndex, prefersClearance);
    }
    vec4 fourthHeader = SurfelGiHeader(surfelGiBasisFourth);
    if (fourthHeader.w == SURFEL_GI_ZONED_SIGNATURE)
    {
        toLight = fourthHeader.xyz;
        return LocateSurfelGiCell(surfelGiBasisFourth, 3, fourthHeader.w, position, block, cellIndex, prefersClearance);
    }
    return SURFEL_GI_NO_COVERAGE;
}

vec4 SurfelGiBlockTexel(int block, int index)
{
    if (block == 0) return SurfelGiTexel(surfelGiBasis, index);
    if (block == 1) return SurfelGiTexel(surfelGiBasisUpper, index);
    if (block == 2) return SurfelGiTexel(surfelGiBasisThird, index);
    return SurfelGiTexel(surfelGiBasisFourth, index);
}

bool SurfelTileCellIsEmpty(vec3 position)
{
    int block;
    int cellIndex;
    vec3 toLight;
    bool prefersClearance;
    int status = LocateSurfelGiCell(position, block, cellIndex, toLight, prefersClearance);
    return status == SURFEL_GI_NO_COVERAGE ||
        (status == SURFEL_GI_PUBLISHED && SurfelGiBlockTexel(block, cellIndex).y <= 0.0);
}

#ifndef VL_SURFEL_GI_TILE_FEEDBACK
vec3 DebugPublishedSurfels(vec3 position, vec3 normal)
{
    vec3 background = vec3(0.044 + 0.06 * abs(normal.y));
    int block;
    int cellIndex;
    vec3 toLight;
    bool prefersClearance;
    if (LocateSurfelGiCell(position, block, cellIndex, toLight, prefersClearance) != SURFEL_GI_PUBLISHED)
        return background;
    ivec4 indices = ivec4(SurfelGiBlockTexel(block, cellIndex));
    float best = 1.0;
    int nearest = -1;
    for (int candidate = 0; candidate < indices.y; ++candidate)
    {
        int index = int(SurfelGiBlockTexel(block, indices.x + candidate).x);
        vec4 point = SurfelGiBlockTexel(block, index);
        vec3 delta = position - point.xyz;
        vec3 axis = SurfelGiBlockTexel(block, index + 1).xyz;
        float planeDistance = dot(delta, axis);
        float radius = clamp(0.45 * sqrt(point.w / 3.141593), 1.5, 8.0);
        float distance = max(0.0, dot(delta, delta) - planeDistance * planeDistance) / (radius * radius);
        if (distance < best && abs(planeDistance) <= 0.5 && dot(normal, axis) > 0.25)
        {
            best = distance;
            nearest = index;
        }
    }
    if (nearest < 0)
        return background;
    vec3 color = SurfelGiBlockTexel(block, nearest + 2).w > 0.5 ?
        vec3(1.0, 0.26, 0.025) : vec3(0.04, 0.72, 1.0);
    return best < 0.09 ? mix(color, vec3(1.0), 0.6) : color * (best > 0.72 ? 0.42 : 1.0);
}

vec3 DebugSurfelGiCoverage(vec3 position, bool showZones)
{
    int block;
    int cellIndex;
    vec3 toLight;
    bool prefersClearance;
    int status = LocateSurfelGiCell(position, block, cellIndex, toLight, prefersClearance);
    if (status == SURFEL_GI_PENDING)
        return vec3(1.0, 0.42, 0.0);
    if (status == SURFEL_GI_PUBLISHED)
    {
        vec4 indices = SurfelGiBlockTexel(block, cellIndex);
        if (indices.y > 0)
        {
            if (showZones)
            {
                if (block == 0) return vec3(0.05, 0.16, 1.0);
                if (block == 2) return vec3(0.64, 0.05, 1.0);
                if (block == 3) return vec3(0.0, 0.86, 1.0);
            }
            return vec3(0.0, 1.0, 0.25);
        }
    }
    return vec3(0.0);
}

bool SurfelGiIntersectsSegment(sampler2D basis, vec3 start, vec3 delta, int triangle)
{
    vec3 vertexFirst = SurfelGiTexel(basis, triangle).xyz;
    vec3 vertexSecond = SurfelGiTexel(basis, triangle + 1).xyz;
    vec3 vertexThird = SurfelGiTexel(basis, triangle + 2).xyz;
    vec3 minimumPoint = min(vertexFirst, min(vertexSecond, vertexThird));
    vec3 maximumPoint = max(vertexFirst, max(vertexSecond, vertexThird));
    vec3 end = start + delta;
    if (any(lessThan(maximumPoint, min(start, end))) ||
        any(greaterThan(minimumPoint, max(start, end))))
        return false;

    vec3 edgeFirst = vertexSecond - vertexFirst;
    vec3 edgeSecond = vertexThird - vertexFirst;
    vec3 determinantCross = cross(delta, edgeSecond);
    float determinant = dot(edgeFirst, determinantCross);
    if (abs(determinant) < 1e-6)
        return false;
    vec3 relativeStart = start - vertexFirst;
    float first = dot(relativeStart, determinantCross) / determinant;
    if (first < -1e-5 || first > 1.00001)
        return false;
    vec3 relativeCross = cross(relativeStart, edgeFirst);
    float second = dot(delta, relativeCross) / determinant;
    float fraction = dot(edgeSecond, relativeCross) / determinant;
    return second >= -1e-5 && first + second <= 1.00001 &&
           fraction > 1e-5 && fraction < 0.99999;
}

float SurfelGiMomentVisibility(sampler2D basis, int offset, vec3 fromSurfel, vec3 normal, float radius)
{
    float distance = length(fromSurfel);
    if (distance <= 1e-5)
        return 1.0;
    vec3 direction = fromSurfel / distance;
    vec3 reference = abs(normal.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(reference, normal));
    vec3 bitangent = cross(normal, tangent);
    vec2 plane = vec2(dot(direction, tangent), dot(direction, bitangent));
    float angle = dot(plane, plane) > 1e-8 ? atan(plane.y, plane.x) : 0.0;
    int azimuth = min(3, int(fract(angle / (2.0 * PI)) * 4.0));
    int elevation = min(3, int(clamp(dot(direction, normal), 0.0, 1.0) * 4.0));
    int bin = elevation * 4 + azimuth;
    vec4 packed = SurfelGiTexel(basis, offset + bin / 2);
    vec2 moments = (bin & 1) == 0 ? packed.xy : packed.zw;
    float excess = max(0.0, (distance - 0.25) / (2.0 * radius) - moments.x);
    float variance = max(1e-5, moments.y - moments.x * moments.x);
    return variance / (variance + excess * excess);
}

bool SurfelGiClearanceCoversSegment(sampler2D basis, int offset, vec3 fromSurfel,
                                    vec3 normal, float distanceSquared)
{
    vec3 reference = abs(normal.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = cross(reference, normal);
    bool tangentPositive = dot(fromSurfel, tangent) >= 0.0;
    bool bitangentPositive = dot(fromSurfel, cross(normal, tangent)) >= 0.0;
    int quadrant = bitangentPositive ? (tangentPositive ? 0 : 1) : (tangentPositive ? 3 : 2);
    vec4 clearance = SurfelGiTexel(basis, offset);
    return distanceSquared < clearance[quadrant];
}

vec3 EvaluateSurfelGiCell(sampler2D basis, int cellIndex, vec3 position, vec3 normal, vec3 toLight,
                          int profileMode, out bool usedClearance)
{
    usedClearance = false;
    vec3 directionalIrradiance = vec3(0.0);
    if (uboLight.directionalLightCount == 1)
    {
        Light light = uboLight.lights[uboLight.directionalLightOffset];
        if (light.colorIntensity.w > 0.0 &&
            dot(-light.directionPad.xyz, toLight) >= 0.99999)
            directionalIrradiance = light.colorIntensity.rgb * light.colorIntensity.w;
    }
    bool hasDirectional = any(greaterThan(directionalIrradiance, vec3(0.0)));
    bool hasEmission = SurfelGiTexel(basis, 2).w > 0.0;
    bool diagnoseRejection = profileMode == SURFEL_GI_DEBUG_RECEIVER_REJECTION;
    if (!hasDirectional && !hasEmission && profileMode != SURFEL_GI_DEBUG_RECEIVER && !diagnoseRejection)
        return vec3(0.0);

    float radius = SurfelGiTexel(basis, 1).w;
    ivec4 indices = ivec4(SurfelGiTexel(basis, cellIndex));
    if (profileMode == SURFEL_GI_PROFILE_CELL_ONLY)
        return vec3(float(indices.y) * 1e-6);
    bool useDepthMoments = profileMode == SURFEL_GI_PROFILE_DEPTH_MOMENTS ||
                           profileMode == SURFEL_GI_DEBUG_DEPTH_MOMENTS;
    bool useClearance = profileMode == SURFEL_GI_PROFILE_HYBRID ||
                        profileMode == SURFEL_GI_DEBUG_HYBRID;
    vec3 directionalBasis = vec3(0.0);
    vec3 emissiveIrradiance = vec3(0.0);
    float weightSum = 0.0;
    float staticWeight = 0.0;
    float incrementalSupport = 0.0;
    int receiverStage = indices.y > 0 ? 1 : 0;
    for (int candidate = 0; candidate < indices.y; ++candidate)
    {
        int sampleIndex = int(SurfelGiTexel(basis, indices.x + candidate).x);
        vec4 pointAndArea = SurfelGiTexel(basis, sampleIndex);
        vec3 delta = pointAndArea.xyz - position;
        float distanceSquared = dot(delta, delta);
        if (distanceSquared >= radius * radius)
            continue;
        if (diagnoseRejection)
            receiverStage = max(receiverStage, 2);
        vec4 normalAndVisibilityOffset = SurfelGiTexel(basis, sampleIndex + 1);
        vec3 sampleNormal = normalAndVisibilityOffset.xyz;
        if (dot(sampleNormal, normal) < 0.98)
            continue;
        if (diagnoseRejection)
            receiverStage = max(receiverStage, 3);
        if (abs(dot(delta, sampleNormal)) > 0.1)
            continue;
        if (diagnoseRejection)
            receiverStage = max(receiverStage, 4);
        float visibility = 1.0;
        if (useDepthMoments && normalAndVisibilityOffset.w > 0.0 && indices.w > 0)
            visibility = SurfelGiMomentVisibility(
                basis, int(normalAndVisibilityOffset.w), -delta, sampleNormal, radius);
        else if (profileMode != SURFEL_GI_PROFILE_NO_SEGMENTS && indices.w > 0)
        {
            bool clear = useClearance && normalAndVisibilityOffset.w < 0.0 &&
                SurfelGiClearanceCoversSegment(basis, int(-normalAndVisibilityOffset.w),
                                               -delta, sampleNormal, distanceSquared);
            usedClearance = usedClearance || clear;
            if (!clear)
            {
                vec3 start = position + sampleNormal * 0.15;
                for (int occluder = 0; occluder < indices.w; ++occluder)
                {
                    int triangle = int(SurfelGiTexel(basis, indices.z + occluder).x);
                    if (SurfelGiIntersectsSegment(basis, start, delta, triangle))
                    {
                        visibility = 0.0;
                        break;
                    }
                }
            }
        }
        if (visibility <= 0.02)
            continue;
        if (diagnoseRejection)
            receiverStage = 5;
        float falloff = 1.0 - distanceSquared / (radius * radius);
        float weight = pointAndArea.w * falloff * falloff * visibility;
        vec4 response = SurfelGiTexel(basis, sampleIndex + 2);
        if (hasDirectional)
            directionalBasis += response.xyz * weight;
        if (response.w >= 2.0)
            incrementalSupport = max(incrementalSupport, falloff * falloff);
        else
            staticWeight += weight;
        if (hasEmission)
            emissiveIrradiance += SurfelGiTexel(basis, sampleIndex + 3).xyz * weight;
        weightSum += weight;
    }
    if (diagnoseRejection)
        return SurfelGiRejectionColor(weightSum > 1e-4 ? 6 : receiverStage);
    if (weightSum <= 1e-4)
        return vec3(0.0);
    vec3 irradiance = (directionalBasis * directionalIrradiance + emissiveIrradiance) / weightSum;
    irradiance *= mix(smoothstep(0.0, 0.24, incrementalSupport), 1.0, staticWeight / weightSum);
    if (profileMode == SURFEL_GI_DEBUG_RECEIVER)
        return vec3(1.0, any(greaterThan(irradiance, vec3(1e-6))) ? 1.0 : 0.0, 0.0);
    return irradiance;
}

vec3 EvaluateLocatedSurfelGi(int block, int cellIndex, vec3 position, vec3 normal, vec3 toLight,
                             int mode, out bool usedClearance)
{
    if (block == 1)
        return EvaluateSurfelGiCell(surfelGiBasisUpper, cellIndex, position, normal, toLight, mode, usedClearance);
    if (block == 2)
        return EvaluateSurfelGiCell(surfelGiBasisThird, cellIndex, position, normal, toLight, mode, usedClearance);
    if (block == 3)
        return EvaluateSurfelGiCell(surfelGiBasisFourth, cellIndex, position, normal, toLight, mode, usedClearance);
    return EvaluateSurfelGiCell(surfelGiBasis, cellIndex, position, normal, toLight, mode, usedClearance);
}

vec3 EvaluateSurfelGi(vec3 position, vec3 normal, int profileMode, out bool usedClearance)
{
    usedClearance = false;
    int block;
    int cellIndex;
    vec3 toLight;
    bool prefersClearance;
    if (LocateSurfelGiCell(position, block, cellIndex, toLight, prefersClearance) != SURFEL_GI_PUBLISHED)
        return profileMode == SURFEL_GI_DEBUG_RECEIVER_REJECTION ? SurfelGiRejectionColor(0) : vec3(0.0);
    int mode = profileMode == 0 && prefersClearance ? SURFEL_GI_PROFILE_HYBRID : profileMode;
    return EvaluateLocatedSurfelGi(block, cellIndex, position, normal, toLight, mode, usedClearance);
}

vec3 EvaluateSurfelGi(vec3 position, vec3 normal, int profileMode)
{
    bool usedClearance;
    return EvaluateSurfelGi(position, normal, profileMode, usedClearance);
}

vec3 DebugSurfelGiComparison(vec3 position, vec3 normal, int candidateMode)
{
    vec3 exact = EvaluateSurfelGi(position, normal, SURFEL_GI_PROFILE_FULL);
    bool usedClearance;
    vec3 candidate = EvaluateSurfelGi(position, normal, candidateMode, usedClearance);
    bool differs = any(notEqual(exact, candidate)) ||
                   any(isnan(exact)) || any(isinf(exact)) || any(isnan(candidate)) || any(isinf(candidate));
    return vec3(differs ? 1.0 : 0.0, any(greaterThan(exact, vec3(1e-6))) ? 1.0 : 0.0,
                usedClearance ? 1.0 : 0.0);
}
#endif

#endif
