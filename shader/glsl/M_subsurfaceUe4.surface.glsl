#ifndef VL_M_SUBSURFACE_UE4_SURFACE_GLSL
#define VL_M_SUBSURFACE_UE4_SURFACE_GLSL

#include "materialFunction/mf_pbrInputs.glsl"

MaterialInputs EvaluateMaterialInputs(in MaterialFunctionContext context)
{
    MaterialInputs inputs = EvaluateMFPbrInputs(context);
    inputs.opacity = u_opacity;
    inputs.opacityMask = 1.0;
    inputs.specular = u_specular;
    inputs.modelInputs.subsurface.color = u_subsurfaceColor.rgb;
    return inputs;
}

#endif
