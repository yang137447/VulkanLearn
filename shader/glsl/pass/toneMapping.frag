#version 450
#include "../common/function.glsl"
#include "../common/commonUbo.glsl"

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outColor;

layout(set = 1, binding = 0) uniform UBOMIParamters {
    // x = 1 时读取本帧 Compute 最终曝光，与 Bloom 共用同一结果。
    vec4 u_exposureSettings;
    // x = exposure, y = bloomStrength, z = saturation, w = toneMappingMode
    vec4 u_toneMappingParams;
};

layout(set = 3, binding = 0) uniform sampler2D sceneColor;
layout(set = 3, binding = 1) uniform sampler2D bloomColor;
layout(set = 3, binding = 2) uniform sampler2D gbufferVelocity;
layout(set = 3, binding = 3) uniform sampler2D selectionMask;
layout(set = 3, binding = 4) uniform sampler2D autoExposure;
// 屏幕空间扰动：rg 是屏幕高度归一化的带符号偏移（已乘覆盖率累加）。
layout(set = 3, binding = 5) uniform sampler2D distortion;

// Tone Mapping Functions

vec3 LinearClamp(vec3 color) {
    return clamp(color, 0.0, 1.0);
}

// 工程版，分通道：更简单、更便宜，但高亮彩色区域更容易发生 色相偏移 或 去饱和方式不自然 。
// vec3 ToneMap_Reinhard(vec3 color) {
//     return color / (color + vec3(1.0));
// }
// 先压亮度，再保持原色相比例
vec3 ToneMap_Reinhard(vec3 color) {
    float luma = Luminance(color);
    float mappedLuma = luma / (luma + 1.0);
    return color * (mappedLuma / max(mappedLuma, 1e-5));
}

// Hable / Filmic
vec3 HablePartial(vec3 x) {
    float A = 0.15;
    float B = 0.50;
    float C = 0.10;
    float D = 0.20;
    float E = 0.02;
    float F = 0.30;
    return ((x*(A*x+C*B)+D*E)/(x*(A*x+B)+D*F))-E/F;
}

vec3 ToneMap_Hable(vec3 color) {
    vec3 white = vec3(11.2);
    vec3 curr = HablePartial(color);
    vec3 w = HablePartial(white);
    return clamp(curr / w, 0.0, 1.0);
}

// ACES fitted
vec3 ToneMap_ACES(vec3 color) {
    float a = 2.51;
    float b = 0.03;
    float c = 2.43;
    float d = 0.59;
    float e = 0.14;
    return clamp((color * (a * color + b)) / (color * (c * color + d) + e), 0.0, 1.0);
}

vec3 ApplyToneMap(vec3 color, int mode) {
    switch(mode) {
        case 0: return LinearClamp(color);
        case 1: return ToneMap_Reinhard(color);
        case 2: return ToneMap_Hable(color);
        case 3: return ToneMap_ACES(color);
        default: return ToneMap_ACES(color);
    }
}

vec3 ApplySaturation(vec3 color, float saturation) {
    float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
    return mix(vec3(luma), color, saturation);
}

vec2 DistortionSceneUv(vec2 uv, vec2 distortionOffset, vec2 sceneSize)
{
    // 与 bloomPrefilter.frag 保持同一公式：y 直接作为高度比例，
    // x 除以宽高比后才是等距的屏幕空间偏移。
    float aspect = sceneSize.x / max(sceneSize.y, 1.0);
    return clamp(
        uv + vec2(distortionOffset.x / aspect, distortionOffset.y),
        vec2(0.0),
        vec2(1.0));
}

bool IsRawDebugView(int debugMode)
{
    // UE Buffer Visualization 的材质/参数视图不是 HDR scene color，
    // 这里按模式固定契约绕过 bloom、曝光和 tone mapping。
    switch (debugMode)
    {
        case 1:
        case 3:
        case 4:
        case 5:
        case 6:
        case 7:
        case 11:
        case 12:
        case 13:
        case 14:
        case 15:
        case 19:
        case 20:
        case 21:
        case 22:
        case 23:
        case 24:
        case 28:
        case 29:
        case 30:
        case 31:
        case 32:
        case 35:
        case 36:
        case 40:
        case 41:
        case 42:
        case 43:
        case 44:
        case 45:
        case 46:
        case 48:
        case 49:
        case 50:
        case 51:
        case 52:
        case 53:
        case 54:
        case 55:
        case 56:
        case 61:
        case 62:
        case 63:
        case 64:
        case 65:
        case 66:
        case 67:
        case 68:
        case 69:
        case 70:
        case 73:
        case 80:
        case 81:
        case 82:
        case 83:
        case 84:
        case 85:
        case 86:
        case 87:
        case 88:
        case 89:
        case 92:
        case 112:
        case 113:
        case 114:
        case 115:
        case 116:
        case 117:
        case 118:
        case 121:
        case 123:
        case 124:
        case 125:
        case 126:
        case 127:
            return true;
        default:
            return false;
    }
}

float ResolveSelectionOutline(vec2 uv)
{
    ivec2 maskSize = textureSize(selectionMask, 0);
    vec2 texelSize = 1.0 / vec2(maskSize);
    float center = max(
        step(0.5, texture(gbufferVelocity, uv).b),
        step(0.5, texture(selectionMask, uv).r));
    float neighbor = 0.0;
    for (int radius = 1; radius <= 2; ++radius)
    {
        vec2 offset = texelSize * float(radius);
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv + vec2(offset.x, 0.0)).b), step(0.5, texture(selectionMask, uv + vec2(offset.x, 0.0)).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv - vec2(offset.x, 0.0)).b), step(0.5, texture(selectionMask, uv - vec2(offset.x, 0.0)).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv + vec2(0.0, offset.y)).b), step(0.5, texture(selectionMask, uv + vec2(0.0, offset.y)).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv - vec2(0.0, offset.y)).b), step(0.5, texture(selectionMask, uv - vec2(0.0, offset.y)).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv + offset).b), step(0.5, texture(selectionMask, uv + offset).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv - offset).b), step(0.5, texture(selectionMask, uv - offset).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv + vec2(offset.x, -offset.y)).b), step(0.5, texture(selectionMask, uv + vec2(offset.x, -offset.y)).r)));
        neighbor = max(neighbor, max(step(0.5, texture(gbufferVelocity, uv + vec2(-offset.x, offset.y)).b), step(0.5, texture(selectionMask, uv + vec2(-offset.x, offset.y)).r)));
    }
    // 选中区域外扩两像素，避免高分辨率下单像素轮廓难以辨认。
    return (1.0 - center) * min(neighbor, 1.0);
}

void main()
{
    vec3 bloom = texture(bloomColor, inUV).rgb;

    float exposure = u_toneMappingParams.x;
    float bloomStrength = u_toneMappingParams.y;
    float saturation = u_toneMappingParams.z;
    int mode = int(u_toneMappingParams.w);

    vec3 color;
    if (uboVP.debugViewMode == 90)
    {
        // 直接检查 deferred velocity 附件；零速度为中灰，XY 放大 20 倍以观察骨骼形变。
        color = clamp(vec3(0.5 + 20.0 * texture(gbufferVelocity, inUV).rg, 0.5), 0.0, 1.0);
    }
    else if (IsRawDebugView(uboVP.debugViewMode))
    {
        // sceneColor 中的 raw debug 值已完成编码，只保留最终 framebuffer
        // 的 sRGB 显示编码；HDR 光照类 debug 仍走下面的 Beauty 变换。
        color = clamp(texture(sceneColor, inUV).rgb, 0.0, 1.0);
    }
    else
    {
        // Bloom 已在 bloomPrefilter 中从同一扭曲场生成，这里只把未偏移的
        // Bloom 叠加到偏移后的 sceneColor 上，避免 Bloom 被二次扭曲。
        // autoExposure 仍消费未扭曲的 sceneColor，这是有意的曝光边界。
        vec2 sceneUV = DistortionSceneUv(
            inUV,
            texture(distortion, inUV).rg,
            vec2(textureSize(sceneColor, 0)));
        vec3 scene = texture(sceneColor, sceneUV).rgb;
        // Bloom 预过滤阶段已经完成曝光；这里仅曝光原始 sceneColor，
        // 再与曝光后的 Bloom 合成，避免 Bloom 被重复曝光。
        if (u_exposureSettings.x > 0.5)
        {
            exposure = texture(autoExposure, vec2(0.5)).r;
        }
        vec3 exposed = scene * exposure + bloom * bloomStrength;
        color = ApplyToneMap(exposed, mode);
        color = ApplySaturation(color, saturation);
    }

    // 轮廓只在最终合成阶段叠加，保持场景材质和 MI 调参结果不被染色。
    float selectionOutline = ResolveSelectionOutline(inUV);
    color = mix(color, vec3(1.0, 0.55, 0.08), selectionOutline * 0.9);
    
    outColor = vec4(color, 1.0);
}
