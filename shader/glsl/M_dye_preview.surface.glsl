#ifndef VL_M_DYE_PREVIEW_SURFACE_GLSL
#define VL_M_DYE_PREVIEW_SURFACE_GLSL

#include "materialFunction/mf_pbrInputs.glsl"

// 谪星 LOD2 染色预览：与 G66 pbr_character_simple_dyetex 保持同一套数据语义。
// 顶点色 A = (group << 3) | backface；UV1 采样 DyeMap 图集；DyeMap 槽是 16x16 palette。
MaterialInputs EvaluateMaterialInputs(in MaterialFunctionContext context)
{
    MaterialInputs inputs = EvaluateMFPbrInputs(context);
    inputs.specular = u_specular;
    // group 0 的水晶/蕾丝/FX 没有 DyeMap；bake 把原 u_color_a 写进顶点 RGB 作为底色 tint。
    inputs.baseColor *= context.vertexColor.rgb;
#if USE_DYE_PALETTE
    int packed = int(context.vertexColor.a * 255.0 + 0.5);
    int group = (packed >> 3) & 15;
    if (group > 0)
    {
        vec3 originalBaseColor = inputs.baseColor;
        vec4 dyeMask = texture(dyeMaskMap, context.texCoord1);
        if (group >= 14)
        {
            float mask = dyeMask.r;
            float changeMask = mask <= 0.99 ? 1.0 : 0.0;
            int idx = int(mask / 0.25);
            if (idx >= 0 && idx < 4)
            {
                float grad = (mask - float(idx) * 0.25) * 4.0;
                vec4 c = texture(
                    paletteMap,
                    vec2((float(idx) + 0.5) / 16.0, (float(group - 1) + 0.5) / 16.0));
                vec3 colorGray = inputs.baseColor;
                vec3 changed = colorGray * c.rgb * grad;
                changed = mix(colorGray, changed, c.a);
                inputs.baseColor = mix(inputs.baseColor, changed, changeMask * grad);
            }
            return inputs;
        }
        int code = int(dyeMask.r * 16.0);
        vec4 colorPick = vec4(0.0);
        if (dyeMask.r >= 0.01 && code < 8)
        {
            colorPick = texture(
                paletteMap,
                vec2((float(code) + 0.5) / 16.0, (float(group - 1) + 0.5) / 16.0));
#if DYE_PREVIEW_DEBUG == 2
            // 诊断：直接显示该像素查到的 palette 颜色；黑色=没有色码。
            inputs.baseColor = colorPick.rgb;
            return inputs;
#elif DYE_PREVIEW_DEBUG == 3
            // 诊断：R=group/16, G=color code/8, B=palette alpha。
            inputs.baseColor = vec3(float(group) / 16.0, float(code) / 8.0, colorPick.a);
            return inputs;
#endif
            // palette 已按 sRGB 上传，采样结果直接是线性色；不再重复 srgb2linear。
            inputs.baseColor = mix(
                inputs.baseColor,
                inputs.baseColor * colorPick.rgb,
                colorPick.a);
        }
#if DYE_PREVIEW_DEBUG == 2
        inputs.baseColor = colorPick.rgb;
        return inputs;
#endif
#if DYE_PREVIEW_DEBUG == 1
        float hue = float(group) / 12.0;
        vec3 wheel = clamp(abs(mod(hue * 6.0 + vec3(0.0, 4.0, 2.0), 6.0) - 3.0) - 1.0, 0.0, 1.0);
        inputs.baseColor = wheel;
        return inputs;
#endif
        // 与源 shader 相同的叠加优先级：A > B > G，每个像素只叠一层。
        float threshold = 0.5 / 63.0;
        int level = dyeMask.a >= threshold
            ? 3
            : (dyeMask.b >= threshold ? 2 : 1);
        float intensity = dyeMask.a >= threshold
            ? dyeMask.a
            : (dyeMask.b >= threshold ? dyeMask.b : dyeMask.g);
        if (intensity >= threshold)
        {
            vec4 layer = texture(
                paletteMap,
                vec2((float(7 + level) + 0.5) / 16.0, (float(group - 1) + 0.5) / 16.0));
            inputs.baseColor = mix(
                inputs.baseColor,
                originalBaseColor * layer.rgb,
                layer.a * intensity);
        }
    }
#if DYE_PREVIEW_DEBUG == 1
    else
    {
        inputs.baseColor = vec3(0.05);
        return inputs;
    }
#endif
#endif
    return inputs;
}

#endif
