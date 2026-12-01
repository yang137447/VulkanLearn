#ifndef VL_M_CLOTH_UE4_SURFACE_GLSL
#define VL_M_CLOTH_UE4_SURFACE_GLSL

#include "materialFunction/mf_pbrInputs.glsl"

MaterialInputs EvaluateMaterialInputs(in MaterialFunctionContext context)
{
    MaterialInputs inputs = EvaluateMFPbrInputs(context);
    inputs.opacity = 1.0;
    inputs.opacityMask = 1.0;
    inputs.specular = u_specular;
    inputs.modelInputs.cloth.fuzzColor = u_fuzzColor.rgb;
    inputs.modelInputs.cloth.weight = u_cloth;
#if USE_CLOTH_MAP
    inputs.modelInputs.cloth.weight *= texture(clothMap, context.texCoord).r;
#endif
#if USE_FUZZ_COLOR_MAP
    inputs.modelInputs.cloth.fuzzColor *= texture(fuzzColorMap, context.texCoord).rgb;
#endif
    return inputs;
}

#endif
