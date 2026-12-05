#ifndef VL_VOLUMETRIC_CLOUD_DENSITY_GLSL
#define VL_VOLUMETRIC_CLOUD_DENSITY_GLSL

float CloudHash(vec3 point)
{
    point = fract(point * 0.1031);
    point += dot(point, point.yzx + 33.33);
    return fract((point.x + point.y) * point.z);
}

float CloudNoise(vec3 point)
{
    vec3 cell = floor(point);
    vec3 fraction = fract(point);
    fraction = fraction * fraction * (3.0 - 2.0 * fraction);
    vec4 low = vec4(CloudHash(cell), CloudHash(cell + vec3(1, 0, 0)),
        CloudHash(cell + vec3(0, 1, 0)), CloudHash(cell + vec3(1, 1, 0)));
    vec4 high = vec4(CloudHash(cell + vec3(0, 0, 1)), CloudHash(cell + vec3(1, 0, 1)),
        CloudHash(cell + vec3(0, 1, 1)), CloudHash(cell + vec3(1, 1, 1)));
    vec4 plane = mix(low, high, fraction.z);
    return mix(mix(plane.x, plane.y, fraction.x), mix(plane.z, plane.w, fraction.x), fraction.y);
}

float CloudDensity(vec3 positionKm, float detailWeight, bool upperBound)
{
    float height = (positionKm.y - uboVP.cloudLayer.x) / uboVP.cloudLayer.y;
    if (height <= 0.0 || height >= 1.0)
        return 0.0;
    positionKm.xz -= uboVP.cloudDrift.xy;
    float profile = smoothstep(0.0, 0.19, height) * (1.0 - smoothstep(0.51, 1.0, height));
    float weather = CloudNoise(vec3(positionKm.xz * 0.26, 17.25));
    float shape = CloudNoise(positionKm * vec3(0.73, 1.5, 0.73) + vec3(5, 3, 1));
    float baseShape = 0.47 * weather + 0.41 * shape + 0.06 * (1.0 + detailWeight);
    float threshold = mix(0.84, 0.17, uboVP.cloudLayer.z);
    if (!upperBound && detailWeight > 0.0 && baseShape > threshold)
        baseShape -= 0.12 * detailWeight * (1.0 - CloudNoise(positionKm * 3.4 + vec3(23, 2, 11)));
    return profile * smoothstep(threshold, threshold + 0.22, baseShape);
}

float CloudDensity(vec3 positionKm, float detailWeight)
{
    return CloudDensity(positionKm, detailWeight, false);
}

float CloudDensity(vec3 positionKm)
{
    return CloudDensity(positionKm, 1.0);
}

#endif
