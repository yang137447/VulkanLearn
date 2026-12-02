#ifndef VL_COMMON_UE4_CLOTH_GLSL
#define VL_COMMON_UE4_CLOTH_GLSL

float Ue4ClothGrazingFresnel(vec3 color)
{
    return clamp(50.0 * color.g, 0.0, 1.0);
}

vec3 Ue4ClothFresnel(vec3 color, float fresnelWeight)
{
    return mix(color, vec3(Ue4ClothGrazingFresnel(color)), fresnelWeight);
}

LightingLobes EvaluateUe4ClothLightLobes(
    vec3 normal,
    vec3 view,
    vec3 light,
    vec3 radiance,
    vec3 diffuseColor,
    vec3 f0,
    float roughness,
    vec3 fuzzColor,
    float cloth)
{
    LightingLobes lobes = CreateLightingLobes();
    float noL = clamp(dot(normal, light), 0.0, 1.0);
    float rawNoV = dot(normal, view);
    vec3 halfSum = view + light;
    float halfLengthSquared = dot(halfSum, halfSum);
    if (noL <= 0.0 || rawNoV <= 0.0 || halfLengthSquared <= 0.0)
        return lobes;

    float noV = min(rawNoV + 1e-5, 1.0);
    vec3 halfDirection = halfSum * inversesqrt(halfLengthSquared);
    float noH = clamp(dot(normal, halfDirection), 0.0, 1.0);
    float voH = clamp(dot(view, halfDirection), 0.0, 1.0);
    float fresnelWeight = pow(1.0 - voH, 5.0);
    float alpha = roughness * roughness;
    float alphaSquared = alpha * alpha;
    float cosineSquared = noH * noH;
    float sineSquared = (1.0 - noH) * (1.0 + noH);

    float ggxDenominator = sineSquared + cosineSquared * alphaSquared;
    float ggx = alphaSquared / (PI * ggxDenominator * ggxDenominator);
    float smith = VisibilitySmithJointApproxUe(alphaSquared, noV, noL);
    vec3 baseSpecular = ggx * smith * Ue4ClothFresnel(f0, fresnelWeight);

    float inverseRatio = alphaSquared / (cosineSquared + sineSquared * alphaSquared);
    float inverseGgx = (1.0 + 4.0 * inverseRatio * inverseRatio) /
        (PI * (1.0 + 4.0 * alphaSquared));
    float clothVisibility = 0.25 / (noL + noV - noL * noV);
    vec3 fuzzSpecular = inverseGgx * clothVisibility *
        Ue4ClothFresnel(fuzzColor, fresnelWeight);

    lobes.diffuse = radiance * noL * diffuseColor / PI;
    lobes.specular = radiance * noL * mix(baseSpecular, fuzzSpecular, cloth);
    return lobes;
}

#endif
