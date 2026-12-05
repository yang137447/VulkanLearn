#ifndef VL_M_SURFEL_EMITTER_SURFACE_GLSL
#define VL_M_SURFEL_EMITTER_SURFACE_GLSL

#include "engine/materialInputs.glsl"

MaterialInputs EvaluateMaterialInputs(in MaterialFunctionContext context)
{
    MaterialInputs inputs = CreateDefaultMaterialInputs();
    inputs.baseColor = vec3(0.0);
    inputs.metallic = 0.0;
    inputs.specular = 0.0;
    inputs.roughness = 1.0;
    inputs.normal = normalize(context.worldNormal);
    inputs.tangent = context.worldTangent;
    inputs.emissiveColor = u_surfelEmission;
    return inputs;
}

#endif
