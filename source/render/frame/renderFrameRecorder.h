#pragma once

#include <chrono>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <Eigen/Dense>
#include <vulkan/vulkan.hpp>

#include "render/shadow/shadowCasterCull.h"
#include "render/offline/offlineDisplayVulkan.h"
#include "render/offline/offlineRenderCoordinator.h"

struct Renderpass;
class PipelineFactory;

namespace VL
{
struct RenderScene;
struct ResolvedRenderScene;
struct UiRenderSnapshot;
class RendererFrameResources;
class CsmRuntime;
class GpuPassTimer;
class DynamicMeshUpdateQueue;
class RendererBackendVulkan;
class PassRuntime;
class PassRuntimeServices;
class TerrainFeedbackRuntime;
class HairRuntime;
class UiOverlayRendererVulkan;
class TerrainCaptureFrameBridge;
class SurfelGiRuntime;
struct UiRenderSnapshotQueue;
struct OfflinePublishedResult;

// Explicit RT-side view of RenderSystem state. Every field is a reference (or a
// value-type callback) into the owner; the recorder never caches state.
struct RenderFrameRecorderContext
{
    RendererBackendVulkan& backend;
    PassRuntime& passRuntime;
    PassRuntimeServices& passServices;
    RenderScene& renderScene;
    ResolvedRenderScene& resolvedScene;
    GpuPassTimer& gpuTimer;
    UiOverlayRendererVulkan& uiOverlayRenderer;
    UiRenderSnapshotQueue* uiSnapshotQueue;
    std::shared_ptr<const UiRenderSnapshot>& currentUiSnapshot;
    TerrainFeedbackRuntime& terrainRuntime;
    HairRuntime& hairRuntime;
    DynamicMeshUpdateQueue& dynamicMeshQueue;
    OfflineRenderCoordinator* offlineCoordinator;
    OfflineDisplayVulkan& offlineDisplay;
    std::atomic<bool>& offlineMode;
    std::atomic<OfflineAov>& offlineAov;
    std::atomic<float>& offlineExposure;
    ShadowCasterCullStats* frameShadowCasterCullStats;
    uint32_t& currentFrame;
    uint32_t& swapChainImageIndex;
    uint64_t& submittedCameraGeneration;
    std::optional<Eigen::Matrix4f>& submittedViewProjection;
    uint64_t& submittedFrameSerial;
    std::atomic<bool>& gpuPassStatsLoggingEnabled;
    uint32_t& shadowCasterCullStatsFramesSinceLog;
    std::optional<std::string>& pendingScreenshotPath;
    std::mutex& pendingScreenshotPathMutex;
    vk::Extent2D renderExtent;
    std::function<void()> advanceSceneWind;
    std::function<void(vk::CommandBuffer&)> updateGlobalUBO;
    std::function<void(vk::CommandBuffer&, uint32_t)> recordEnvironmentIbl;
    std::function<void(vk::CommandBuffer&, uint32_t)> recordSkinDeform;
    std::function<std::shared_ptr<const OfflinePublishedResult>()>
        captureOfflineResult;
    std::function<void()> logShadowCasterCullStats;
    std::function<void()> refreshRenderScene;
    // 局部光阴影选灯必须在任何 UploadLightsForPass 之前完成。
    std::function<void()> prepareLocalShadowLights;
    // 粒子 graphic pass 的灯光/IBL descriptor；光照聚类网格换代时重建。
    std::function<void()> configureParticleSceneLighting;
    // 本帧唯一一次粒子模拟推进（compute + 排序）。
    std::function<void(vk::CommandBuffer&, uint32_t)> recordParticleSimulation;
    std::function<void(vk::CommandBuffer&, const Renderpass&)>
        recordParticleSoftDepth;
    std::function<void()> logLocalShadowCasterStatistics;
    // 帧命令成功提交后确认 GPU query 批次；命令被丢弃时作废本帧录制。
    // 只有确认过的完整批次才允许在下一帧读回。
    std::function<void()> submitFrameGpuQueries;
    std::function<void()> abandonFrameGpuQueries;
    SurfelGiRuntime* surfelGiRuntime = nullptr;
    PipelineFactory* surfelGiPipelineFactory = nullptr;
};
// Owns the per-frame CPU plumbing that does not depend on RenderSystem's
// lifetime: dynamic-mesh queue drain, global/shadow UBO construction and the
// exposure timing clock. RenderSystem keeps the RT ownership and safe points.
class RenderFrameRecorder
{
public:
    void RecordAndSubmitCurrentRenderScene(
        RenderFrameRecorderContext& ctx);
    void CloseTerrainCaptureAfterDeviceIdle();

    void ApplyQueuedDynamicMeshUpdates(
        VL::DynamicMeshUpdateQueue& queue,
        const VL::RenderScene& renderScene,
        const VL::ResolvedRenderScene& resolvedScene,
        uint32_t frameSlot);

    void UpdateExposureFrameTiming(VL::GpuPassTimer& gpuPassTimer);
    void UpdateExposureFrameTiming(VL::GpuPassTimer& gpuPassTimer, const RenderFrameRecorderContext* ctx,
        const struct RendererFrameContext* frame, const struct RenderFrameIdentity* identity);
    float ExposureDeltaSeconds() const noexcept { return exposureDeltaSeconds; }

    void UpdateGlobalUBO(
        vk::CommandBuffer& commandBuffer,
        VL::RendererFrameResources& frameResources,
        uint32_t swapChainImageIndex,
        const VL::RenderScene& renderScene,
        bool hasRenderScene,
        const std::function<void()>& refreshRenderScene,
        VL::CsmRuntime& csmRuntime,
        uint32_t currentFrame,
        uint32_t viewportWidth,
        uint32_t viewportHeight);
    void UpdateGlobalUBOWithProjectionTransform(
        vk::CommandBuffer& commandBuffer,
        VL::RendererFrameResources& frameResources,
        uint32_t swapChainImageIndex,
        const VL::RenderScene& renderScene,
        bool hasRenderScene,
        const std::function<void()>& refreshRenderScene,
        VL::CsmRuntime& csmRuntime,
        uint32_t currentFrame,
        uint32_t viewportWidth,
        uint32_t viewportHeight,
        float projectionScaleX,
        float projectionScaleY,
        float projectionOffsetX,
        float projectionOffsetY);
    void UpdateShadowGlobalUBO(
        vk::CommandBuffer& commandBuffer,
        VL::RendererFrameResources& frameResources,
        uint32_t swapChainImageIndex,
        const VL::RenderScene& renderScene,
        bool hasRenderScene,
        const std::function<void()>& refreshRenderScene,
        VL::CsmRuntime& csmRuntime,
        uint32_t currentFrame,
        uint32_t passSizeWidth,
        uint32_t passSizeHeight,
        uint32_t cascadeIndex);

private:
    std::shared_ptr<TerrainCaptureFrameBridge> terrainCaptureBridge;
    // RT-only: one warning per mesh key, otherwise a missing object spams every
    // frame while its World entry is being torn down.
    std::unordered_set<std::string> reportedMissingDynamicMeshKeys;
    std::unordered_map<std::string, int> missingDynamicMeshAttempts;

    float exposureDeltaSeconds = 1.0f / 60.0f;
    bool exposureClockInitialized = false;
    std::chrono::steady_clock::time_point exposureLastFrameTime;
    Eigen::Vector3f historyCameraPosition = Eigen::Vector3f::Zero();
    Eigen::Vector3f historyCameraForward = Eigen::Vector3f::Zero();
    Eigen::Matrix4f historyProjection = Eigen::Matrix4f::Identity();
};

} // namespace VL
