#ifndef VL_PASS_TEMPLATE_SHADOW_DEPTH_VERT_GLSL
#define VL_PASS_TEMPLATE_SHADOW_DEPTH_VERT_GLSL

#ifndef VL_LOCAL_SHADOW
#define VL_LOCAL_SHADOW 0
#endif

#include "../../common/commonUbo.glsl"
#include "../../common/function.glsl"
#include "../materialContext.glsl"
#include "../skinnedVertexFactory.glsl"

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec4 inColor;
layout(location = 3) in vec2 inTexCoord;
// ShadowDepth 必须透传与 Base 相同的真实 UV1，确保 Alpha Clip 材质跨 Pass 使用同一 MF 输入。
layout(location = 7) in vec2 inTexCoord1;
layout(location = 4) in vec4 inTangent;
layout(location = 5) in vec4 inSpeedTreeWindBranch1;
layout(location = 6) in vec4 inSpeedTreeWindBranch2;
layout(location = 8) in vec4 inInstanceModel0;
layout(location = 9) in vec4 inInstanceModel1;
layout(location = 10) in vec4 inInstanceModel2;
layout(location = 11) in vec4 inInstanceModel3;
layout(location = 12) in vec4 inInstanceParams;

#if MATERIAL_USES_OPACITY_MASK
layout(location = 0) out MaterialVaryings v2f;
#endif
#if VL_LOCAL_SHADOW
// 局部阴影必须拿到世界位置来写八面体方向深度；和 MaterialVaryings
// 错开 location，保持 alpha-clip 路径的原有插值布局不变。
layout(location = 8) out vec3 vLocalShadowWorldPos;
#endif

void main()
{
    MaterialVertexInput vertexInput;
    vertexInput.localPosition = inPosition;
    vertexInput.localNormal = inNormal;
    vertexInput.vertexColor = inColor;
    vertexInput.texCoord = inTexCoord;
    vertexInput.texCoord1 = inTexCoord1;
    vertexInput.localTangent = inTangent;
    vertexInput.speedTreeWindBranch1 = inSpeedTreeWindBranch1;
    vertexInput.speedTreeWindBranch2 = inSpeedTreeWindBranch2;
    vertexInput.instanceParams = inInstanceParams;

#if defined(VL_SKINNED_MESH) && VL_SKINNED_MESH
    ApplySkinnedVertexFactory(vertexInput);
#endif
    MaterialVertex vertex = EvaluateMaterialVertex(vertexInput);
    mat4 instanceModel = mat4(
        inInstanceModel0, inInstanceModel1, inInstanceModel2, inInstanceModel3);
    mat4 modelMatrix = uboM.model * instanceModel;
    vec4 worldPosition = modelMatrix * vec4(vertex.localPosition, 1.0);
    gl_Position = uboVP.projection * uboVP.view * worldPosition;

#if VL_LOCAL_SHADOW
    vLocalShadowWorldPos = worldPosition.xyz;
#endif

#if MATERIAL_USES_OPACITY_MASK
    MaterialVertexOutput outputVertex;
    outputVertex.clipPosition = gl_Position;
    outputVertex.previousClipPosition = gl_Position;
    outputVertex.worldPosition = worldPosition.xyz;
    // Alpha Clip 的 MF 上下文与 Base 一致：先去除模型缩放，片元保留原始插值基。
    outputVertex.worldNormal =
        GetNormal_WS(modelMatrix, vertex.localNormal);
    outputVertex.vertexColor = vertex.vertexColor;
    outputVertex.texCoord = vertex.texCoord;
    outputVertex.texCoord1 = vertex.texCoord1;
    outputVertex.worldTangent = vec4(
        GetDirection_WS(modelMatrix, vertex.localTangent.xyz),
        vertex.localTangent.w * (determinant(mat3(modelMatrix)) < 0.0 ? -1.0 : 1.0));
    v2f = CreateMaterialVaryings(outputVertex);
#endif
}

#endif
