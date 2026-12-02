#ifndef VL_M_DYE_PREVIEW_VERTEX_GLSL
#define VL_M_DYE_PREVIEW_VERTEX_GLSL

#include "materialFunction/mf_defaultVertex.glsl"

// 谪星染色预览不需要改顶点位置；UV0/UV1 与顶点色由默认顶点入口直传。
MaterialVertex EvaluateMaterialVertex(in MaterialVertexInput vertexInput)
{
    return EvaluateMFDefaultVertex(vertexInput);
}

#endif
