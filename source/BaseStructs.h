#pragma once

#include <array>
#include <cstddef>
#include <vector>
#include <vulkan/vulkan.hpp>
#include <Eigen/Dense>

#include "render/rhi/rhiResourceHandles.h"

// 编辑器视图模式复用 debugViewMode 的整数通道。Wireframe 是独立编号，
// 不与 Buffer Visualization 的 Emissive=2 共用；它只切管线，不向渲染
// UBO 或 Material 的调试字段写入该值。
inline constexpr int kRenderViewModeLit = 0;
inline constexpr int kRenderViewModeUnlit = 1;
inline constexpr int kRenderViewModeWireframe = 100;

inline bool IsWireframeRenderViewMode(int viewMode)
{
    return viewMode == kRenderViewModeWireframe;
}

inline int RenderViewModeToDebugViewMode(int viewMode)
{
    // 全局 UBO 的 debugViewMode=2 是 Emissive 调试，M_terrain.u_debugMode=2
    // 是层索引调试；Wireframe 两者都不能写，统一映射回 Lit。
    return IsWireframeRenderViewMode(viewMode)
        ? kRenderViewModeLit
        : viewMode;
}

struct Buffer
{
  uint32_t bufferSize = 0;
  std::vector<VL::RHIBufferHandle> bufferHandles;
  std::vector<vk::Buffer> buffers;
  std::vector<vk::DeviceMemory> bufferMemories;
  std::vector<void*> buffersMapped;
  std::vector<vk::DescriptorBufferInfo> bufferInfos;

  bool HasResources() const
  {
    return !bufferHandles.empty() ||
      !buffers.empty() ||
      !bufferMemories.empty() ||
      !buffersMapped.empty() ||
      !bufferInfos.empty();
  }
};

struct alignas(16) SkyParametersGPU
{
    Eigen::Vector4f sunDirectionIntensity = Eigen::Vector4f(-0.381299f, 0.421436f, 0.822803f, 1.0f);
    Eigen::Vector4f sunColorAngularRadius = Eigen::Vector4f(22.0f, 17.5f, 10.0f, 0.18f);
    Eigen::Vector4f zenithColor = Eigen::Vector4f(0.09f, 0.32f, 0.95f, 0.0f);
    Eigen::Vector4f horizonColor = Eigen::Vector4f(0.85f, 0.78f, 0.58f, 0.0f);
    Eigen::Vector4f groundColor = Eigen::Vector4f(0.06f, 0.07f, 0.055f, 0.0f);
    Eigen::Vector4f scatteringControls = Eigen::Vector4f(0.42f, 0.35f, 96.0f, 0.45f);
    Eigen::Vector4f cloudControls = Eigen::Vector4f::Zero();
};

// Runtime SDK 10 / Games 9 wind state consumed by the shared SpeedTree
// vertex deformation path. The public SDK shader contract is represented by
// the state vectors below, with converted bounding-box min/max retained for
// the height and packed-offset calculations.
struct alignas(16) SpeedTreeWindStateGPU
{
    // Profile state stores a world-space direction. Object UBO assembly replaces
    // xyz with the normalized object-local direction before GPU upload.
    Eigen::Vector4f windVector = Eigen::Vector4f(1.0f, 0.0f, 0.0f, 0.0f);
    Eigen::Vector4f treeExtentsSharedHeightStart = Eigen::Vector4f::Zero();
    Eigen::Vector4f treeBoundsMin = Eigen::Vector4f::Zero();
    Eigen::Vector4f treeBoundsMax = Eigen::Vector4f::Zero();
    // branch 1 limit, branch 2 limit, instance wind independence, import scale
    Eigen::Vector4f branchStretchLimits = Eigen::Vector4f(0.0f, 0.0f, 0.5f, 1.0f);
    Eigen::Vector4f sharedNoisePosTurbulenceIndependence = Eigen::Vector4f::Zero();
    Eigen::Vector4f sharedBendOscillationTurbulenceFlexibility = Eigen::Vector4f::Zero();
    Eigen::Vector4f branch1NoisePosTurbulenceIndependence = Eigen::Vector4f::Zero();
    Eigen::Vector4f branch1BendOscillationTurbulenceFlexibility = Eigen::Vector4f::Zero();
    Eigen::Vector4f branch2NoisePosTurbulenceIndependence = Eigen::Vector4f::Zero();
    Eigen::Vector4f branch2BendOscillationTurbulenceFlexibility = Eigen::Vector4f::Zero();
    Eigen::Vector4f rippleNoisePosTurbulenceIndependence = Eigen::Vector4f::Zero();
    Eigen::Vector4f ripplePlanarDirectionalFlexibilityShimmer = Eigen::Vector4f::Zero();
};

static_assert(sizeof(SpeedTreeWindStateGPU) == 208, "SpeedTreeWindStateGPU must match the 13 GLSL vec4 fields");

struct alignas(16) UBOGlobal
{
    Eigen::Matrix4f view;
    Eigen::Matrix4f projection;
    Eigen::Matrix4f invView;
    Eigen::Matrix4f invProjection;
    Eigen::Matrix4f viewProjection;
    Eigen::Matrix4f invViewProjection;
    std::array<Eigen::Matrix4f, 4> lightViewProj;
    Eigen::Vector4f cascadeSplits = Eigen::Vector4f::Zero();
    std::array<Eigen::Vector4f, 4> shadowBias{};
    // x：级联过渡比例
    // y：阴影距离淡出比例
    // z：活动级联数
    // w：动态阴影距离
    Eigen::Vector4f csmParameters = Eigen::Vector4f::Zero();
    alignas(16) Eigen::Vector3f cameraPosition;
    int debugViewMode = 0;
    Eigen::Matrix4f previousViewProjection = Eigen::Matrix4f::Identity();

    // 环境相关
    float environmentIntensity;
    // 与 uboGlobalFields.glsl 对齐：0 = HDRI，1 = 程序化天空。
    int environmentType = 0;
    alignas(16) std::array<Eigen::Vector4f, 9> environmentSH{};
    SkyParametersGPU skyParameters;
    // 局部光阴影（八面体点光 / 透视聚光）。xyz = 灯位置 cm，w = far cm。
    Eigen::Vector4f localShadowLightPos = Eigen::Vector4f::Zero();
    // x = mode（0 = 透视/hardware depth，1 = 八面体），y = 八面体象限 0..7，
    // z = 接收面 bias cm，w 保留。
    Eigen::Vector4f localShadowParams = Eigen::Vector4f::Zero();
    // 体积雾参数，字段含义见 shader/glsl/common/uboGlobalFields.glsl。
    // x=density(1/m) y=heightFalloff(1/m) z=baseHeight(cm) w=anisotropy
    Eigen::Vector4f fogParams0 = Eigen::Vector4f::Zero();
    // rgb=albedo，w=intensity
    Eigen::Vector4f fogParams1 = Eigen::Vector4f::Zero();
    // x=near(cm) y=far(cm) z=layerCount w=enabled
    Eigen::Vector4f fogParams2 = Eigen::Vector4f::Zero();
    // 预留
    Eigen::Vector4f fogParams3 = Eigen::Vector4f::Zero();
    // xy = 场景逻辑渲染宽高（像素），zw = 1/宽、1/高；地形 TCS 用它把 patch
    // 边投影到屏幕空间，按目标像素数决定细分因子，避免远处过采样。
    Eigen::Vector4f viewportParams = Eigen::Vector4f::Zero();
    // SSR 历史可用性：0 = 无历史，非零 = 帧序号相位，供屏幕空间反射的抖动采样
    // 使用；放在末尾以保持既有字段偏移不变。
    alignas(16) uint32_t frameHistoryAvailable = 0;
    // CSM PCSS 参数：x = tan(sourceAngle / 2)，y = blocker search 半径（texel），
    // z = 预留，w = 1 表示启用 PCSS。紧随其后追加，同样不移动既有字段偏移。
    // 注意 GLSL 侧同一顺序（vec4 需 16 字节对齐，故位于 1216）。
    Eigen::Vector4f shadowFilteringParameters = Eigen::Vector4f::Zero();
};

static_assert(offsetof(SkyParametersGPU, sunDirectionIntensity) == 0, "SkyParametersGPU sunDirectionIntensity must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, sunColorAngularRadius) == 16, "SkyParametersGPU sunColorAngularRadius must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, zenithColor) == 32, "SkyParametersGPU zenithColor must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, horizonColor) == 48, "SkyParametersGPU horizonColor must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, groundColor) == 64, "SkyParametersGPU groundColor must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, scatteringControls) == 80, "SkyParametersGPU scatteringControls must match GLSL std140 layout");
static_assert(offsetof(SkyParametersGPU, cloudControls) == 96, "SkyParametersGPU cloudControls must match GLSL std140 layout");

static_assert(offsetof(UBOGlobal, cascadeSplits) == 640, "UBOGlobal cascadeSplits must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, shadowBias) == 656, "UBOGlobal shadowBias must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, csmParameters) == 720, "UBOGlobal csmParameters must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, debugViewMode) == 748, "UBOGlobal debugViewMode must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, previousViewProjection) == 752, "UBOGlobal previousViewProjection must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, environmentIntensity) == 816, "UBOGlobal environmentIntensity must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, environmentType) == 820, "UBOGlobal environmentType must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, environmentSH) == 832, "UBOGlobal environmentSH must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) == 976, "UBOGlobal skyParameters must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, localShadowLightPos) == 1088, "UBOGlobal localShadowLightPos must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, localShadowParams) == 1104, "UBOGlobal localShadowParams must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, fogParams0) == 1120, "UBOGlobal fogParams0 must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, fogParams1) == 1136, "UBOGlobal fogParams1 must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, fogParams2) == 1152, "UBOGlobal fogParams2 must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, fogParams3) == 1168, "UBOGlobal fogParams3 must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, viewportParams) == 1184, "UBOGlobal viewportParams must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, frameHistoryAvailable) == 1200, "UBOGlobal frameHistoryAvailable must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, shadowFilteringParameters) == 1216, "UBOGlobal shadowFilteringParameters must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, sunDirectionIntensity) == 976, "UBOGlobal sunDirectionIntensity must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, sunColorAngularRadius) == 992, "UBOGlobal sunColorAngularRadius must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, zenithColor) == 1008, "UBOGlobal zenithColor must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, horizonColor) == 1024, "UBOGlobal horizonColor must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, groundColor) == 1040, "UBOGlobal groundColor must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, scatteringControls) == 1056, "UBOGlobal scatteringControls must match GLSL std140 layout");
static_assert(offsetof(UBOGlobal, skyParameters) + offsetof(SkyParametersGPU, cloudControls) == 1072, "UBOGlobal cloudControls must match GLSL std140 layout");
struct alignas(16) UBOModel
{
    Eigen::Matrix4f model;
    Eigen::Matrix4f previousModel;
    // Current limitation: SpeedTree wind state is stored in the shared
    // UBOModel. A foliage-only Profile/Instance buffer would avoid allocating
    // and uploading these 208 bytes for ordinary meshes.
    SpeedTreeWindStateGPU speedTreeWind;
    // x=1 表示该 DrawPacket 是当前编辑器选中的可见子模型。
    Eigen::Vector4f selectionData = Eigen::Vector4f::Zero();
};

static_assert(offsetof(UBOModel, speedTreeWind) == 128, "UBOModel speedTreeWind must match GLSL std140 layout");
static_assert(offsetof(UBOModel, selectionData) == 336, "UBOModel selectionData must match GLSL std140 layout");
static_assert(sizeof(UBOModel) == 352, "UBOModel size must match the GLSL std140 block");

struct alignas(4) LightSSBOHeader
{
    int directionalLightOffset;
    int directionalLightCount;
    int pointLightOffset;
    int pointLightCount;
    int spotLightOffset;
    int spotLightCount;
    int pad0;
    int pad1;
};

struct alignas(16) LightGPU
{
    // xyz 为线性 RGB tint；w 为方向光 lux，或点光/聚光 cd * 100^2。
    // 仅 GPU 打包吸收厘米距离平方因子，不能作为规范光强回写 World。
    Eigen::Vector4f colorIntensity;
    Eigen::Vector4f positionRadius;
    Eigen::Vector4f directionPad;
    Eigen::Vector4f coneAngleOuterInnerPadPad;
    // x = 局部阴影 slice（<0 表示无阴影），y = 1 聚光 / 2 八面体点光，
    // z = far cm，w = 接收面 bias cm。
    Eigen::Vector4f shadowParams = Eigen::Vector4f(-1.0f, 0.0f, 0.0f, 0.0f);
};
