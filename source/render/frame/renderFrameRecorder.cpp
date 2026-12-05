#include "render/diagnostics/terrainLitCaptureHooks.h"
#include "render/frame/renderFrameRecorder.h"
#include "render/frame/terrainCaptureFrameBridge.h"
#include "render/frame/terrainCompositedQualityFrame.h"
#include "render/frame/frameSubmitFault.h"
#include "render/backend/frameTimingEvidence.h"
#include "render/frame/terrainCompositedLoading.h"
#include "render/rendergraph/renderGraphDepthOwner.h"
#include "render/lightCulling/lightCullingRenderer.h"
#include "render/volumetricFog/volumetricFogRenderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "BaseStructs.h"
#include "commonFunction.h"
#include "core/logStore.h"
#include "passBarrier.h"
#include "profiler.h"
#include "renderGraph.h"
#include "material.h"
#include "materialInstance.h"
#include "renderSystem.h"
#include "ui/uiRenderSnapshot.h"
#include "ui/uiOverlayRendererVulkan.h"
#include "vulkanDebug.h"
#include "hair/hairSimulationPass.h"
#include "render/skinning/skinDeformPass.h"
#include "render/backend/rendererBackendVulkan.h"
#include "render/backend/rendererObjectResourceRegistry.h"
#include "render/backend/rendererObjectResourceManager.h"
#include "render/pass/passRuntime.h"
#include "render/offline/offlineWorldAssets.h"
#include "render/offline/offlineDisplayExposure.h"
#include "render/backend/gpuPassTimer.h"
#include "render/backend/rendererFrameResources.h"
#include "render/backend/resolvedRenderScene.h"
#include "render/camera/cameraExposure.h"
#include "render/frontend/renderScene.h"
#include "render/postprocess/postProcessControls.h"
#include "render/postprocess/ssrDepthPyramid.h"
#include "render/postprocess/surfelGiRuntime.h"
#include "render/resource/rendererResourceCache.h"
#include "render/resource/terrainPageBakeGpu.h"
#include "render/resource/terrainCompositedService.h"
#include "render/resource/terrainFeedbackGpu.h"
#include "render/resource/terrainCompositedFeedbackGpu.h"
#include "render/resource/rendererTerrainLoader.h"
#include "terrain/terrainVertexUpdateQueue.h"
#include "render/shadow/csmRuntime.h"
#include "render/terrain/terrainFeedbackRuntime.h"
#include "render/hair/hairRuntime.h"
#include "renderableObject.h"

namespace VL
{
void RenderFrameRecorder::CloseTerrainCaptureAfterDeviceIdle()
{
    if (terrainCaptureBridge)
    {
        terrainCaptureBridge->CloseAfterDeviceIdle();
        terrainCaptureBridge.reset();
        return;
    }
    if (const auto hooks = AcquireTerrainCaptureHooks())
        hooks->CloseAfterDeviceIdle();
}

namespace
{
struct FrameAbortIntent
{
    FrameSubmitFault fault;
};

std::optional<FrameBindingIdentity> CurrentImageBindingIdentity(const RenderGraph& graph, uint32_t image)
{
    std::optional<FrameBindingIdentity> identity;
    for (const auto& entry : graph.GetRenderpasses())
    {
        const auto& pass = entry.second;
        const bool consumesWorld = std::any_of(pass.inputDescriptorPlan.begin(), pass.inputDescriptorPlan.end(),
            [](const auto& input) { return input.source == "worldTexture"; });
        if (!consumesWorld)
            continue;
        if (image >= pass.worldBindingImageOwners.size() || !pass.worldBindingImageOwners[image].Snapshot())
            return {};
        const auto& snapshot = pass.worldBindingImageOwners[image].Snapshot();
        if (identity && (identity->worldGeneration != snapshot->worldGeneration ||
            identity->revision != snapshot->revision))
            return {};
        identity = FrameBindingIdentity{snapshot->worldGeneration, snapshot->revision};
    }
    return identity;
}
}

// RT-only CPU accounting for pass recording. Only consumed when --gpu-stats is
// enabled; it separates "which pass is expensive to record" from the GPU
// timestamp table, which cannot see CPU-side draw/pipeline preparation.
struct PassCpuRecordTimings
{
    std::map<std::string, double> microseconds;
    uint32_t frames = 0;

    struct Scope
    {
        PassCpuRecordTimings* owner = nullptr;
        const std::string* name = nullptr;
        std::chrono::steady_clock::time_point start;

        // 只借用 pass 名（调用方的 renderPassName 活得更久）；--gpu-stats 关闭时
        // 不复制字符串，避免给 RT 录制热路径加一次分配。
        Scope(PassCpuRecordTimings* target, const std::string& passName)
            : owner(target), name(&passName),
              start(std::chrono::steady_clock::now())
        {
        }
        ~Scope()
        {
            if (owner == nullptr) return;
            owner->microseconds[*name] +=
                std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - start).count();
        }
    };

    void Log() const
    {
        if (frames == 0 || microseconds.empty())
            return;
        std::vector<std::pair<std::string, double>> sorted(
            microseconds.begin(), microseconds.end());
        std::sort(sorted.begin(), sorted.end(),
            [](const auto& left, const auto& right)
            {
                return left.second > right.second;
            });
        std::ostringstream message;
        message << "pass CPU record (avg ms/frame):";
        size_t emitted = 0;
        for (const auto& entry : sorted)
        {
            if (emitted++ == 8) break;
            message << ' ' << entry.first << ' '
                    << (entry.second / 1000.0 / static_cast<double>(frames));
        }
        const std::string line = message.str();
        VL::ProcessLog().Append(VL::LogSeverity::Info, "GPU", line);
        std::cout << "[Diagnostics][Info] " << line << std::endl;
    }
};

void RenderFrameRecorder::UpdateGlobalUBO(
    vk::CommandBuffer& commandBuffer,
    VL::RendererFrameResources& frameResources,
    uint32_t swapChainImageIndex,
    const VL::RenderScene& renderScene,
    bool hasRenderScene,
    const std::function<void()>& refreshRenderScene,
    VL::CsmRuntime& csmRuntime,
    uint32_t currentFrame,
    uint32_t viewportWidth,
    uint32_t viewportHeight)
{
    UpdateGlobalUBOWithProjectionTransform(
        commandBuffer,
        frameResources,
        swapChainImageIndex,
        renderScene,
        hasRenderScene,
        refreshRenderScene,
        csmRuntime,
        currentFrame,
        viewportWidth,
        viewportHeight,
        1.0f,
        1.0f,
        0.0f,
        0.0f);
}

void RenderFrameRecorder::UpdateGlobalUBOWithProjectionTransform(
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
    float projectionOffsetY)
{
    PROFILE_FUNCTION();
    if (!hasRenderScene)
    {
        refreshRenderScene();
    }

    UBOGlobal ubo;
    const VL::CameraSnapshot& camera = renderScene.camera;
    Eigen::Matrix4f projection = camera.projection;
    Eigen::Matrix4f previousViewProjection = camera.previousViewProjection;
    if (!std::isfinite(projectionScaleX) || projectionScaleX <= 0.0f ||
        !std::isfinite(projectionScaleY) || projectionScaleY <= 0.0f ||
        !std::isfinite(projectionOffsetX) ||
        !std::isfinite(projectionOffsetY))
    {
        projectionScaleX = 1.0f;
        projectionScaleY = 1.0f;
        projectionOffsetX = 0.0f;
        projectionOffsetY = 0.0f;
    }
    projection.row(0) =
        projectionScaleX * camera.projection.row(0) +
        projectionOffsetX * camera.projection.row(3);
    projection.row(1) =
        projectionScaleY * camera.projection.row(1) +
        projectionOffsetY * camera.projection.row(3);
    previousViewProjection.row(0) =
        projectionScaleX * camera.previousViewProjection.row(0) +
        projectionOffsetX * camera.previousViewProjection.row(3);
    previousViewProjection.row(1) =
        projectionScaleY * camera.previousViewProjection.row(1) +
        projectionOffsetY * camera.previousViewProjection.row(3);
    ubo.view = camera.view;
    ubo.projection = projection;
    ubo.invView = ubo.view.inverse();
    ubo.invProjection = ubo.projection.inverse();
    ubo.viewProjection = ubo.projection * ubo.view;
    ubo.invViewProjection = ubo.viewProjection.inverse();
    ubo.previousViewProjection = previousViewProjection;
    // 零表示历史不可读，非零值也提供给粗糙反射作为逐帧采样相位。
    ubo.frameHistoryAvailable = renderScene.frameHistoryAvailable
        ? 1u + static_cast<uint32_t>(renderScene.frameIndex & 1023u) : 0u;
    const VL::CsmSettings& frameSettings =
        csmRuntime.GetFrameSettings();
    if (frameSettings.castShadows)
    {
        if (!csmRuntime.GetFrameData().valid)
        {
            csmRuntime.BuildFrameData(renderScene, currentFrame, 1, 1);
        }
        const VL::ShadowCascadeFrameData& cascadeData =
            csmRuntime.GetFrameData();
        ubo.lightViewProj = cascadeData.lightViewProj;
        ubo.cascadeSplits = cascadeData.cascadeSplits;
        ubo.shadowBias = cascadeData.bias;
        ubo.csmParameters = cascadeData.csmParameters;
    }
    else
    {
        // Zero cascade splits is the GPU-side disabled flag consumed by
        // CalculateCsmShadow; keep every shadow field explicitly neutral.
        ubo.cascadeSplits = Eigen::Vector4f::Zero();
        ubo.shadowBias.fill(Eigen::Vector4f::Zero());
        ubo.csmParameters = Eigen::Vector4f::Zero();
        for (Eigen::Matrix4f& lightViewProj : ubo.lightViewProj)
        {
            lightViewProj = Eigen::Matrix4f::Identity();
        }
    }
    ubo.cameraPosition = camera.position;
    // environmentSH 由 GPU 在环境代际 commit 时广播，常规 CPU 上传会跳过该区间。
    ubo.debugViewMode =
        RenderViewModeToDebugViewMode(renderScene.debugViewMode);
    ubo.environmentIntensity = renderScene.environment.intensity;
    ubo.environmentType = renderScene.environment.type == VL::EnvironmentType::ProceduralSky ? 1 : 0;
    ubo.skyParameters = renderScene.environment.skyParameters;
    // 体积雾参数跟随冻结场景快照；enabled=0 时 compute 仍会写零值，
    // 保证 fog texture 不含上一帧残留。
    const VL::FogSettings& fog = renderScene.environment.fog;
    const bool fogEnabled = VL::IsFogEnabled(fog);
    ubo.fogParams0 = Eigen::Vector4f(
        fog.density, fog.heightFalloff, fog.baseHeight, fog.anisotropy);
    ubo.fogParams1 = Eigen::Vector4f(
        fog.albedo.x(), fog.albedo.y(), fog.albedo.z(), fog.intensity);
    ubo.fogParams2 = Eigen::Vector4f(
        camera.clipNear,
        camera.clipFar,
        static_cast<float>(VL::kMaxVolumetricFogLayers),
        fogEnabled ? 1.0f : 0.0f);
    ubo.fogParams3 = Eigen::Vector4f::Zero();
    const float renderWidth = static_cast<float>(std::max(viewportWidth, 1u));
    const float renderHeight = static_cast<float>(std::max(viewportHeight, 1u));
    ubo.viewportParams = Eigen::Vector4f(
        renderWidth,
        renderHeight,
        1.0f / renderWidth,
        1.0f / renderHeight);
    const float cameraExposureScale = VL::ExposureScale(camera.exposure);
    const bool autoExposureEnabled =
        camera.exposure.mode == VL::ExposureMode::Auto;
    std::string exposureMessage;
    (void)VL::SetPassVectorComponent(
        "toneMapping",
        "u_toneMappingParams",
        0,
        cameraExposureScale,
        "Tone mapping pass material instance is expired.",
        exposureMessage);
    (void)VL::SetPassVector(
        "toneMapping",
        "u_exposureSettings",
        Eigen::Vector4f(autoExposureEnabled ? 1.0f : 0.0f, 0, 0, 0),
        exposureMessage);
    // Bloom 阈值属于曝光后空间，与最终合成共用同一冻结相机，输出仍保留场景线性单位。
    (void)VL::SetPassVectorComponent(
        "bloomPrefilter",
        "u_bloomPrefilterParams",
        3,
        cameraExposureScale,
        "Bloom prefilter material instance is expired.",
        exposureMessage);
    (void)VL::SetPassVector(
        "bloomPrefilter",
        "u_exposureSettings",
        Eigen::Vector4f(autoExposureEnabled ? 1.0f : 0.0f, 0, 0, 0),
        exposureMessage);
    frameResources.UpdateGlobalUniformBuffer(commandBuffer, swapChainImageIndex, ubo);
}

void RenderFrameRecorder::UpdateExposureFrameTiming(
    VL::GpuPassTimer& gpuPassTimer)
{
    UpdateExposureFrameTiming(gpuPassTimer, nullptr, nullptr, nullptr);
}

void RenderFrameRecorder::UpdateExposureFrameTiming(
    VL::GpuPassTimer& gpuPassTimer, const RenderFrameRecorderContext* ctx,
    const RendererFrameContext* frame, const RenderFrameIdentity* identity)
{
    const auto now = std::chrono::steady_clock::now();
    if (!exposureClockInitialized)
    {
        exposureLastFrameTime = now;
        exposureClockInitialized = true;
        exposureDeltaSeconds = 1.0f / 60.0f;
        // 首帧也发布 CPU 时长，避免 Performance 页在第一个读回窗口前空着 FPS。
        gpuPassTimer.SetCpuFrameTiming(exposureDeltaSeconds);
        return;
    }

    const double elapsed = std::chrono::duration<double>(
        now - exposureLastFrameTime).count();
    exposureLastFrameTime = now;
    if (FrameTimingEvidenceRequested())
    {
        const bool available = ctx && frame && identity;
        RuntimeEvidence::Record("CPU_RAW", CpuFrameTimingPayload(available ? identity : nullptr,
            available ? std::optional<uint32_t>(frame->frameIndex) : std::nullopt,
            available ? std::optional<bool>(frame->ready) : std::nullopt,
            available ? frame->completedEpoch : 0,
            !available ? "identity-unavailable" : ctx->offlineMode ? "offline-none" :
                gpuPassTimer.WantsFrameQueries(frame->frameIndex) ? "planned" : "disabled-or-unsupported",
            elapsed * 1000.0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                now.time_since_epoch()).count()));
    }
    static const bool rawTimingEnabled = std::getenv("VL_GPU_TIMING_RAW") != nullptr;
    if (rawTimingEnabled)
    {
        std::cout << "[CPU_RAW] {\"event\":\"frame-timing\",\"renderFrameIntervalMs\":" << elapsed * 1000.0 << ',';
        if (ctx && frame && identity)
        {
            WriteRawFrameIdentity(std::cout, *identity);
            std::cout << ",\"frameSlot\":" << frame->frameIndex << ",\"completedEpoch\":" << frame->completedEpoch
                << ",\"acquiredReady\":" << (frame->ready ? "true" : "false")
                << ",\"gpuQueryState\":\"" << (ctx->offlineMode ? "offline-none" :
                    gpuPassTimer.WantsFrameQueries(frame->frameIndex) ? "planned" : "disabled-or-unsupported")
                << "\",\"sampleMonotonicNs\":" << std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count()
                << ",\"phase\":\"record-begin\",\"submitEpochPlanned\":true}\n";
        }
        else
            std::cout << "\"identityVersion\":2,\"renderFrame\":null,\"frame\":null,\"worldGeneration\":null"
                << ",\"submitEpoch\":null,\"frameSlot\":null,\"acquiredReady\":null"
                << ",\"gpuQueryState\":\"identity-unavailable\",\"phase\":\"identity-unavailable\",\"sampleMonotonicNs\":"
                << std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() << "}\n";
    }
    // 眼适应不应因断点、窗口拖拽或首帧长暂停瞬间跳到目标值。
    exposureDeltaSeconds = static_cast<float>(
        std::clamp(elapsed, 1.0 / 240.0, 0.1));
    // Performance 通道复用这一个 frame delta，不另建帧率时钟；
    // 因此它和自动曝光看到的 CPU 帧间隔完全一致（含同样的 1/240..0.1 s 收敛区间）。
    gpuPassTimer.SetCpuFrameTiming(exposureDeltaSeconds);
}

void RenderFrameRecorder::UpdateShadowGlobalUBO(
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
    uint32_t cascadeIndex)
{
    PROFILE_FUNCTION();
    if (!hasRenderScene)
    {
        refreshRenderScene();
    }

    csmRuntime.BuildFrameData(renderScene, currentFrame, passSizeWidth, passSizeHeight);
    const uint32_t activeCascadeIndex =
        std::min(
            cascadeIndex,
            csmRuntime.GetFrameSettings().cascadeCount - 1);

    UBOGlobal ubo;
    const VL::ShadowCascadeFrameData& cascadeData =
        csmRuntime.GetFrameData();
    ubo.view = cascadeData.view[activeCascadeIndex];
    ubo.projection = cascadeData.projection[activeCascadeIndex];
    ubo.invView = ubo.view.inverse();
    ubo.invProjection = ubo.projection.inverse();
    ubo.viewProjection = ubo.projection * ubo.view;
    ubo.invViewProjection = ubo.viewProjection.inverse();
    ubo.previousViewProjection = ubo.viewProjection;
    ubo.lightViewProj = cascadeData.lightViewProj;
    ubo.cascadeSplits = cascadeData.cascadeSplits;
    ubo.shadowBias = cascadeData.bias;
    ubo.csmParameters = cascadeData.csmParameters;
    // environmentSH 由 GPU 在环境代际 commit 时广播，常规 CPU 上传会跳过该区间。
    ubo.debugViewMode =
        RenderViewModeToDebugViewMode(renderScene.debugViewMode);
    ubo.environmentIntensity = renderScene.environment.intensity;
    ubo.environmentType = renderScene.environment.type == VL::EnvironmentType::ProceduralSky ? 1 : 0;
    ubo.skyParameters = renderScene.environment.skyParameters;
    // 阴影 pass 不消费体积雾；显式清零，避免把未初始化字段上传。
    ubo.fogParams0 = Eigen::Vector4f::Zero();
    ubo.fogParams1 = Eigen::Vector4f::Zero();
    ubo.fogParams2 = Eigen::Vector4f::Zero();
    ubo.fogParams3 = Eigen::Vector4f::Zero();
    {
        Eigen::Matrix3f rotT = ubo.view.block<3, 3>(0, 0);
        Eigen::Vector3f trans = ubo.view.block<3, 1>(0, 3);
        ubo.cameraPosition = -(rotT.transpose() * trans);
    }

    frameResources.UpdateGlobalUniformBuffer(commandBuffer, swapChainImageIndex, ubo);
}

void RenderFrameRecorder::ApplyQueuedDynamicMeshUpdates(
    VL::DynamicMeshUpdateQueue& queue,
    const VL::RenderScene& renderScene,
    const VL::ResolvedRenderScene& resolvedScene,
    uint32_t frameSlot)
{
    auto updates = queue.Drain();
    if (updates.empty())
        return;

    // Resolved draws own strong references to their RenderableObject, so a
    // lookup through this frame's resolved scene cannot dangle even if GT
    // removes the cache entry concurrently.
    std::unordered_map<std::string, std::shared_ptr<RenderableObject>>
        renderablesByMeshKey;
    for (const VL::ResolvedMaterialGroup& materialGroup :
         resolvedScene.materialGroups)
    {
        for (const VL::ResolvedMaterialInstanceGroup& instanceGroup :
             materialGroup.materialInstances)
        {
            for (const VL::ResolvedDrawPacket& draw : instanceGroup.draws)
            {
                if (draw.drawPacketIndex >=
                        renderScene.drawPackets.size() ||
                    !draw.renderableObject)
                {
                    continue;
                }
                const std::string& meshKey =
                    renderScene.drawPackets[draw.drawPacketIndex]
                        .mesh.key;
                if (meshKey.empty()) continue;
                renderablesByMeshKey.emplace(meshKey, draw.renderableObject);
            }
        }
    }

    for (auto& [meshKey, update] : updates)
    {
        const auto found = renderablesByMeshKey.find(meshKey);
        if (found == renderablesByMeshKey.end() || !found->second)
        {
            // A GT tick can queue content before its snapshot reaches RT.
            // Keep it for a couple of frames; a mesh key that never appears is
            // dropped with one diagnostic.
            const auto attempts = ++missingDynamicMeshAttempts[meshKey];
            if (attempts <= 2)
            {
                queue.RequeueIfAbsent(
                    meshKey, std::move(update));
                continue;
            }
            missingDynamicMeshAttempts.erase(meshKey);
            if (reportedMissingDynamicMeshKeys.insert(meshKey).second)
            {
                std::cerr
                    << "[DynamicMesh] Dropping update for missing mesh key: "
                    << meshKey << std::endl;
            }
            continue;
        }
        missingDynamicMeshAttempts.erase(meshKey);
        try
        {
            if (update.replacesIndices)
            {
                found->second->UpdateDynamicMesh(
                    update.vertices, update.indices, frameSlot);
            }
            else
            {
                found->second->UpdateVertices(update.vertices, frameSlot);
            }
        }
        catch (const std::exception& error)
        {
            if (reportedMissingDynamicMeshKeys.insert(
                    meshKey + "#error").second)
            {
                std::cerr
                    << "[DynamicMesh] Update failed for mesh key '"
                    << meshKey << "': " << error.what() << std::endl;
            }
        }
    }
}

void RenderFrameRecorder::RecordAndSubmitCurrentRenderScene(
    RenderFrameRecorderContext& ctx)
{
    RenderGraph& renderGraph = RenderGraph::GetInstance();
    bool capturedFrameHistory = false;

    if (ctx.uiSnapshotQueue != nullptr)
    {
        std::shared_ptr<const VL::UiRenderSnapshot> latestUiSnapshot =
            ctx.uiSnapshotQueue->ConsumeLatest();
        if (latestUiSnapshot != nullptr)
        {
            ctx.currentUiSnapshot = std::move(latestUiSnapshot);
            ctx.uiOverlayRenderer.SynchronizeTextures(*ctx.currentUiSnapshot);
        }
    }
    // 统计 query pool 在 backend BeginFrame 之前创建：此时本帧命令缓冲尚未开始录制。
    // 未开启采集时这里只做两次原子读取，不创建任何 Vulkan 对象。
    if (!ctx.offlineMode)
    {
        ctx.gpuTimer.PrepareFrame(ctx.currentFrame % MAX_FRAMES_IN_FLIGHT);
    }
    // Backend owns swapchain frame synchronization. RenderSystem only records
    // pass work into the command buffer it receives for this image.
    VL::RendererFrameContext frameContext;
    {
        PROFILE_SCOPE("RT.BeginFrame");
        frameContext = ctx.backend.BeginFrame(ctx.currentFrame);
    }
    ObservePostAbortCompletedFrame(frameContext.completedEpoch);
    if (terrainCaptureBridge)
        terrainCaptureBridge->ConsumeCompleted(frameContext.completedEpoch);
    const auto terrainCaptureHooks = AcquireTerrainCaptureHooks();
    const auto frameIdentity = RenderFrameIdentity::FromContext(ctx);
    if (!frameContext.ready)
    {
        if (FrameTimingEvidenceRequested())
            RuntimeEvidence::Record("CPU_RAW", CpuFrameTimingPayload(&frameIdentity, std::nullopt,
                false, frameContext.completedEpoch, "none", std::nullopt,
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count(), true));
        static const bool rawTimingEnabled = std::getenv("VL_GPU_TIMING_RAW") != nullptr;
        if (rawTimingEnabled)
        {
            std::cout << "[CPU_RAW] {\"event\":\"frame-skipped\",\"renderFrameIntervalMs\":null,";
            WriteRawFrameIdentity(std::cout, frameIdentity);
            std::cout << ",\"acquiredReady\":false,\"frameSlot\":null,\"gpuQueryState\":\"none\""
                << ",\"reason\":\"acquire-not-ready\",\"submitEpochPlanned\":true,\"sampleMonotonicNs\":"
                << std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count() << "}\n";
        }
        // acquire 失败没有提交；保留帧号和截图请求，等待 GT 重建 swapchain。
        return;
    }
    try
    {
    // 相机历史同样绑定真实提交，不能使用可能未被渲染的 GT 快照历史。
    ctx.renderScene.camera.previousViewProjection =
        ctx.submittedViewProjection && ctx.submittedCameraGeneration == ctx.renderScene.worldGeneration
        ? *ctx.submittedViewProjection : ctx.renderScene.camera.viewProjection;
    const auto& historyCamera = ctx.renderScene.camera;
    // 使用上一实际提交帧的相机；跨 World、重建图和大幅切镜均不读取旧图。
    ctx.renderScene.frameHistoryAvailable = !ctx.offlineMode && renderGraph.HasFrameHistory() &&
        ctx.renderScene.debugViewMode == kRenderViewModeLit &&
        ctx.submittedCameraGeneration == ctx.renderScene.worldGeneration &&
        historyProjection.isApprox(historyCamera.projection) &&
        historyCamera.forward.dot(historyCameraForward) > 0.85f &&
        (historyCamera.position - historyCameraPosition).squaredNorm() < 500.0f * 500.0f;
    {
        PROFILE_SCOPE("RT.CollectRetiredUiTextures");
        ctx.uiOverlayRenderer.CollectRetiredTextures();
    }
    // 每帧重新累计：诊断输出只描述刚刚录制完的这一帧。
    *ctx.frameShadowCasterCullStats = {};
    uint32_t frameIndex = frameContext.frameIndex;
    ctx.swapChainImageIndex = frameContext.swapchainImageIndex;
    // GT publishes dynamic mesh content instead of writing host-visible buffers.
    // Apply it to this image's slot before any pass records a draw.
    {
        PROFILE_SCOPE("RT.ApplyDynamicMesh");
        const auto terrain = RendererResourceCache::GetInstance().GetTerrainStreaming();
        if (terrain && terrain->terrainVertices)
        {
            std::set<std::string> resolvedKeys;
            for (const auto& material : ctx.resolvedScene.materialGroups)
                for (const auto& instance : material.materialInstances)
                    for (const auto& draw : instance.draws)
                        if (draw.renderableObject &&
                            draw.drawPacketIndex < ctx.renderScene.drawPackets.size())
                            resolvedKeys.insert(
                                ctx.renderScene.drawPackets[draw.drawPacketIndex].mesh.key);
            terrain->terrainVertices->Replay(ctx.renderScene.worldGeneration,
                ctx.swapChainImageIndex % RenderableObject::DynamicMeshFrameSlotCount,
                [&ctx, &resolvedKeys](const std::string& key, const std::vector<Vertex>& vertices) {
                    if (!resolvedKeys.count(key))
                        return false;
                    ctx.dynamicMeshQueue.QueueVertices(key, vertices);
                    return true;
                });
        }
        ApplyQueuedDynamicMeshUpdates(
            ctx.dynamicMeshQueue,
            ctx.renderScene,
            ctx.resolvedScene,
            ctx.swapChainImageIndex % RenderableObject::DynamicMeshFrameSlotCount);
    }
    // ghost 权重按 swapchain 槽写入；必须在拿到本帧 slot 之后更新，避免覆盖
    // 另一 frame-in-flight 仍在读取的 buffer。
    // 草稿 binding 先于 ghost/选中状态应用，保证本帧 shader 读到同一份组号表。
    {
        PROFILE_SCOPE("RT.HairGroupPreview");
        ctx.hairRuntime.ApplyTressfxGroupBindingPreviewRequests(ctx.renderScene, ctx.resolvedScene);
    }
    {
        PROFILE_SCOPE("RT.HairBrushPreview");
        ctx.hairRuntime.ApplyTressfxBrushPreviewRequests(ctx.renderScene, ctx.resolvedScene, ctx.swapChainImageIndex);
    }
    vk::CommandBuffer commandBuffer = frameContext.commandBuffer;
    // 每帧固定同一个 World-local streaming state；不要让世界交换发生在
    // BeginFrame 消费和帧末回读之间时出现两份 ring/page table。
    const std::shared_ptr<VL::TerrainStreamingState> terrainFeedbackStreaming =
        VL::RendererResourceCache::GetInstance().GetTerrainStreaming();
    static const bool qualityDepthResolverInstalled = [] {
        TerrainCompositedQualityFrame::SetDepthOwnerResolver(
            [](const RenderResource& depth) {
                return CaptureRenderGraphDepthOwner(depth.image);
            });
        return true;
    }();
    (void)qualityDepthResolverInstalled;
    auto terrainQualityTransaction = TerrainCompositedQualityFrame::BeginFrame(
        ctx, frameContext, terrainFeedbackStreaming ? terrainFeedbackStreaming->composited : nullptr);
    // 本帧提交 epoch 必须与 SubmitFrame 记录的 epoch 相同（ctx.currentFrame + 1），
    // feedback frameTag 也由它推导。先把 GPU 上下文回灌给 page manager，
    // 新驻留页才能以“本帧提交”而不是过期 feedback epoch 起算安全窗。
    const uint64_t feedbackSubmittedEpoch =
        static_cast<uint64_t>(ctx.currentFrame) + 1;
    struct SurfelGiUploadFrame
    {
        SurfelGiRuntime* runtime;
        const RendererFrameContext& frame;
        uint64_t epoch;
        uint32_t rows = 0;
        bool receiverFeedback = false;
        ~SurfelGiUploadFrame()
        {
            if (runtime && rows != 0 && frame.disposition.Phase() == AcquiredFramePhase::Submitted)
                runtime->ConfirmUpload(rows, epoch);
            if (runtime && receiverFeedback && frame.disposition.Phase() == AcquiredFramePhase::Submitted)
                runtime->ConfirmReceiverFeedback(epoch);
        }
    } surfelGiUpload{ctx.surfelGiRuntime, frameContext, feedbackSubmittedEpoch};
    // Console 的预算命令只写 atomic；这里在渲染线程、任何驻留变更之前消费，
    // 保证本帧 feedback/淘汰/上传都看到同一个 residentCapacity。
    if (terrainFeedbackStreaming)
    {
        const uint32_t requestedCapacity =
            terrainFeedbackStreaming->ConsumeRequestedResidentCapacity();
        if (requestedCapacity != 0)
        {
            // 降预算也必须遵守 GPU 安全窗：窗口内的可见页暂时允许超预算，
            // 不能为了立刻回到预算而淘汰本帧/上一帧仍在采样的页。
            terrainFeedbackStreaming->pageManager.SetResidentCapacityAtEpoch(
                requestedCapacity,
                frameContext.completedEpoch);
        }
        else if (terrainFeedbackStreaming->pageManager.ResidentCount() >
                 terrainFeedbackStreaming->pageManager.ResidentCapacity())
        {
            // 上一次降预算若因安全窗暂时超预算，后续帧继续尝试收敛；
            // 没有安全候选时该方法仍是 no-op，不会形成死循环。
            terrainFeedbackStreaming->pageManager.SetResidentCapacityAtEpoch(
                terrainFeedbackStreaming->pageManager.ResidentCapacity(),
                frameContext.completedEpoch);
        }

    }
    // epoch 上下文必须先于 ApplyFeedback：ApplyFeedback 内新驻留的页要用
    // “本帧即将提交”的 epoch 作为安全窗起点，而不是上一帧已消费的旧值。
    if (terrainFeedbackStreaming)
    {
        terrainFeedbackStreaming->pageManager.SetGpuEpochContext(
            feedbackSubmittedEpoch,
            terrainFeedbackStreaming->lastConsumedFeedbackEpoch,
            ctx.backend.GetFrameFenceCount());
    }
    // P3：消费已完成回读 -> ApplyFeedback（命中推进 epoch、miss 入请求队列）。
    {
        PROFILE_SCOPE("RT.TerrainFeedback");
        ctx.terrainRuntime.ConsumeTerrainFeedback(
            terrainFeedbackStreaming,
            frameContext.completedEpoch,
            frameIndex);
    }
    if (terrainFeedbackStreaming)
    {
        // Consume 可能推进 lastConsumedFeedbackEpoch；再次写回上下文，使
        // page manager 的统计/加载期回退值与本帧实际消费进度一致。
        terrainFeedbackStreaming->pageManager.SetGpuEpochContext(
            feedbackSubmittedEpoch,
            terrainFeedbackStreaming->lastConsumedFeedbackEpoch,
            ctx.backend.GetFrameFenceCount());
    }
    const uint8_t feedbackFrameTag =
        VL::TerrainFeedbackFrameTagForEpoch(feedbackSubmittedEpoch);
    // 本帧上传事务：只有 SubmitFrame 成功后才 Commit；任何提前返回/异常
    // 都会在析构里 Abort，保留 dirty 与 pin，避免 GPU 与 CPU 内容错位。
    VL::TerrainUploadTransaction terrainUploadTransaction;
    struct CompositedFrameTransaction
    {
        std::shared_ptr<TerrainCompositedService> service;
        bool committed = false;
        ~CompositedFrameTransaction()
        {
            if (service && !committed)
                service->Abort();
        }
    } compositedTransaction{
        terrainFeedbackStreaming ? terrainFeedbackStreaming->composited : nullptr};
    uint32_t terrainUploadPageCount = 0;
    uint32_t terrainGpuBakeJobCount = 0;
    const bool renderToViewport = ctx.currentUiSnapshot && ctx.currentUiSnapshot->sceneViewportEnabled;
    const RenderResource* viewportOutput = renderToViewport
        ? renderGraph.GetSceneViewportOutput(ctx.swapChainImageIndex) : nullptr;
    if (renderToViewport && viewportOutput == nullptr)
        throw std::runtime_error("Editor scene viewport has no graph-owned output target.");
    // 自动曝光按帧推进：它读上一帧的直方图并产出本帧的 EV，因此必须在录制之前更新。
    UpdateExposureFrameTiming(ctx.gpuTimer, &ctx, &frameContext, &frameIdentity);

    try
    {
        VulkanDebug::ScopedRegion frameRegion(
            commandBuffer,
            "Frame:" + std::to_string(frameIndex) + " Image:" + std::to_string(ctx.swapChainImageIndex),
            VulkanDebug::DebugCategory::eDefault);

        // Tick every tree species once so shadow and geometry consume the same
        // per-object wind state for the complete frame.
        if (ctx.offlineMode)
        {
            const auto result = ctx.captureOfflineResult();
            const auto preview = ctx.offlineCoordinator
                ? ctx.offlineCoordinator->CapturePreview() : nullptr;
            // RT 只消费冻结的完整 film 或视口专用部分预览；导出接口不见预览。
            ctx.offlineDisplay.Record(commandBuffer, ctx.swapChainImageIndex,
                result ? result->film : nullptr, preview, ctx.offlineAov,
                // 曝光取 master 的解析结果（手动/Auto 两模式），视口三个参数保留我方的：
                // 编辑器视口输出与 graph 代数是本分支引入的，master 侧没有。
                ResolveOfflineDisplayExposure(
                    result.get(),
                    ctx.offlineExposure,
                    ctx.renderScene.camera),
                viewportOutput, renderGraph.GetOwnerGeneration(), ctx.renderExtent);
        }
        else
        {
        // 读回发生在这里：backend BeginFrame 已等待本 frame slot 的 fence，上一批查询必然就绪。
        // 随后在命令缓冲里重置该槽位的查询范围，早于本帧任何被计时命令。
        ctx.gpuTimer.BeginFrame(commandBuffer, frameIndex, frameIdentity, frameContext.completedEpoch);
        ctx.advanceSceneWind();
        // shadowSlice/shadowFar 必须在 geometry/forward 的 UploadLightsForPass
        // 之前写回冻结快照；LocalShadow pass 也消费同一份选灯结果。
        ctx.prepareLocalShadowLights();
        // Procedural sky IBL needs the latest camera and sky parameters in global UBO,
        // but environmentSH is GPU-owned and must not be overwritten by this upload.
        ctx.updateGlobalUBO(commandBuffer);
        // Generate the procedural sky cubemap and write environmentSH before graphics
        // passes read global lighting data.
        ctx.recordEnvironmentIbl(commandBuffer, ctx.swapChainImageIndex);
        // guide 模拟必须在任何 pass 读取 current positions 之前完成本帧 dispatch。
        // 只有本帧确实在采集时才做 HasWork 扫描；关闭 --gpu-stats 且未执行 gpustats
        // 时，统计路径对每帧的正常渲染只增加一次原子读取和一次分支。
        const auto& hairSimulation = renderGraph.GetHairSimulation();
        const bool hairWillRecord =
            ctx.gpuTimer.IsFrameActive() &&
            hairSimulation &&
            hairSimulation->HasWork(ctx.resolvedScene, ctx.renderScene);
        const bool hairTimed = hairWillRecord &&
            ctx.gpuTimer.BeginPass(commandBuffer, "hairSimulation");
        ctx.hairRuntime.RecordHairSimulation(
            commandBuffer, frameIndex, ctx.resolvedScene, ctx.renderScene);
        if (hairWillRecord)
        {
            ctx.gpuTimer.EndPass(commandBuffer, hairTimed);
        }

        // GPU 预蒙皮必须早于任何 Shadow/Geometry pass：本帧 palette 先在 CPU 侧
        // 写入 image 槽，compute 再一次性生成顶点结果，后续顶点着色器只读。
        const auto& skinDeform = renderGraph.GetSkinDeform();
        const bool skinDeformWillRecord =
            ctx.gpuTimer.IsFrameActive() &&
            skinDeform &&
            skinDeform->HasWork(ctx.resolvedScene);
        const bool skinDeformTimed = skinDeformWillRecord &&
            ctx.gpuTimer.BeginPass(commandBuffer, "skinnedDeform");
        ctx.recordSkinDeform(commandBuffer, ctx.swapChainImageIndex);
        if (skinDeformWillRecord)
        {
            ctx.gpuTimer.EndPass(commandBuffer, skinDeformTimed);
        }

        // scene pass 之前提交本帧地形页：Build -> 打包进 staging ring ->
        if (compositedTransaction.service)
        {
            const bool uploadTimed =
                ctx.gpuTimer.BeginPass(commandBuffer, "terrainCompositedProductionAndCopy");
            compositedTransaction.service->RecordUploads(
                commandBuffer, frameIndex, frameContext.completedEpoch, frameIdentity.renderFrame);
            ctx.gpuTimer.EndPass(commandBuffer, uploadTimed);
        }
        if (ctx.surfelGiRuntime)
        {
            surfelGiUpload.rows = ctx.surfelGiRuntime->RecordFrame(
                commandBuffer, ctx.backend, RendererResourceCache::GetInstance(), ctx.gpuTimer,
                ctx.renderScene.worldGeneration, frameContext.completedEpoch, ctx.renderScene.camera);
        }
        renderGraph.SafeUpdateCurrentImageWorldBindings(
            ctx.backend, RendererResourceCache::GetInstance(), ctx.swapChainImageIndex);
        RendererObjectResourceManager materialDescriptors;
        for (const auto& materialGroup : ctx.resolvedScene.materialGroups)
            for (const auto& instanceGroup : materialGroup.materialInstances)
                for (const auto& draw : instanceGroup.draws)
                    if (draw.objectResourceEntry)
                        materialDescriptors.RefreshMaterialTexturesForImage(
                            ctx.backend, *instanceGroup.materialInstance,
                            ctx.swapChainImageIndex, draw.objectResourceEntry->GetResources());
        // 同一个主帧 command buffer 录制。剩余 dirty 页下一帧继续。
        if (terrainFeedbackStreaming &&
            terrainFeedbackStreaming->uploadRing)
        {
            VL::TerrainUploadBatch uploadBatch =
                terrainFeedbackStreaming->pageManager.BuildUploadBatch(
                    terrainFeedbackStreaming->maxUploadPagesPerFrame,
                    VL::TerrainPageBakeGpu::MaxJobsPerFrame);
            if (!uploadBatch.Empty())
            {
                try
                {
                    const VL::TerrainUploadStagingOffsets offsets =
                        terrainFeedbackStreaming->uploadRing->Write(
                            frameIndex,
                            uploadBatch);
                    // compute 先烘焙 job 对应的物理槽位；buffer→image copy
                    // 与页表上传仍在同一个主帧 command buffer、scene pass 之前。
                    if (terrainFeedbackStreaming->pageBake &&
                        !uploadBatch.gpuBakeJobs.empty())
                    {
                        terrainFeedbackStreaming->pageBake->Record(
                            commandBuffer,
                            frameIndex,
                            uploadBatch.gpuBakeJobs,
                            terrainFeedbackStreaming->pageResources);
                    }
                    VL::RecordTerrainPageUploads(
                        commandBuffer,
                        terrainFeedbackStreaming->pageResources,
                        uploadBatch,
                        terrainFeedbackStreaming->uploadRing->Buffer(frameIndex),
                        offsets);
                    terrainUploadPageCount =
                        static_cast<uint32_t>(
                            uploadBatch.atlasUploads.size() +
                            uploadBatch.gpuBakeJobs.size());
                    terrainGpuBakeJobCount =
                        static_cast<uint32_t>(uploadBatch.gpuBakeJobs.size());
                    terrainUploadTransaction.Begin(
                        terrainFeedbackStreaming,
                        std::move(uploadBatch));
                }
                catch (...)
                {
                    // 录制失败时 batch 仍持有 pin；必须回滚，不能留给下一帧。
                    terrainFeedbackStreaming->pageManager.AbortUploadBatch(
                        uploadBatch);
                    throw;
                }
            }
        }

        // feedback pass 的 u_frameTag 必须与下面回读登记的 epoch tag 一致。
        ctx.terrainRuntime.PrepareTerrainFeedbackPass(
            feedbackFrameTag, ctx.renderExtent);

        // compute 必须在 particle pass 之前完成；这里录制的是本帧唯一一次
        // 模拟推进，图形 pass 只消费其结果。
        ctx.recordParticleSimulation(commandBuffer, frameIndex);

        const auto& renderPassOrdered = renderGraph.GetRenderpassesOrdered();
        static PassCpuRecordTimings passCpuTimings;
        for (size_t passIndex = 0; passIndex < renderPassOrdered.size(); ++passIndex)
        {
            const auto& renderPassName = renderPassOrdered[passIndex];
            std::string renderPassScopeName = "RenderPass:" + renderPassName;
            PROFILE_SCOPE(renderPassScopeName.c_str());
            PassCpuRecordTimings::Scope passCpuScope(
                ctx.gpuPassStatsLoggingEnabled ? &passCpuTimings : nullptr,
                renderPassName);
            const auto& renderPass = renderGraph.GetRenderpasses().at(renderPassName);
            if (ctx.renderScene.environment.type == VL::EnvironmentType::None)
            {
                const auto instance = renderPass.materialInstance.lock();
                const auto material = instance ? instance->GetBaseMaterial().lock() : nullptr;
                if (material && material->GetShaderVariantKey().shaderName == "pass/sky")
                    continue;
            }

            // 参考网格是编辑器视口的显示辅助：视口不可见（运行页面、无 UI、资源编辑器
            // 全屏）时整个 pass 不录制，运行时画面与截图保持与接入前一致。
            if (renderPass.type == VL::RenderGraphPassType::EditorGrid &&
                !renderToViewport)
            {
                continue;
            }

            // pass 本身可能开启 render pass 实例，因此 timestamp 必须在实例外 bracket：
            // BeginPass 在 ScopedRegion 之前写 begin timestamp，EndPass 在录制完成后写
            // end timestamp；两端都在 pass 实例外，因此不受 render pass 内部阶段限制。
            const bool passTimed =
                ctx.gpuTimer.BeginPass(commandBuffer, renderPassName);

            VulkanDebug::ScopedRegion passRegion(
                commandBuffer,
                renderPassName,
                VulkanDebug::DebugCategory::ePass);

            if (renderPass.type == VL::RenderGraphPassType::AutoExposure)
            {
                PassBarrier::PrepareForPass(commandBuffer, renderGraph, passIndex, ctx.swapChainImageIndex);
                renderGraph.GetAutoExposure()->Record(commandBuffer, ctx.swapChainImageIndex,
                    ctx.renderScene.camera.exposure,
                    ExposureDeltaSeconds());
                ctx.gpuTimer.EndPass(commandBuffer, passTimed);
                continue;
            }
            // 体积雾注入是独立 compute：没有 framebuffer，也不需要 pass material。
            // 图屏障先把 fog texture2DArray 的全部层转到 GENERAL。
            if (renderPass.type == VL::RenderGraphPassType::VolumetricFog)
            {
                PassBarrier::PrepareForPass(
                    commandBuffer, renderGraph, passIndex, ctx.swapChainImageIndex);
                const auto& volumetricFog = renderGraph.GetVolumetricFog();
                if (volumetricFog)
                {
                    volumetricFog->Record(
                        commandBuffer, ctx.swapChainImageIndex, renderPass);
                }
                ctx.gpuTimer.EndPass(commandBuffer, passTimed);
                continue;
            }
            if (renderPass.type ==
                VL::RenderGraphPassType::ParticleSoftDepth)
            {
                PassBarrier::PrepareForPass(
                    commandBuffer,
                    renderGraph,
                    passIndex,
                    ctx.swapChainImageIndex);
                ctx.recordParticleSoftDepth(commandBuffer, renderPass);
                ctx.gpuTimer.EndPass(commandBuffer, passTimed);
                continue;
            }
            // tile 光照聚类：compute 只写帧拥有的 SSBO，没有 framebuffer。
            // 本帧灯光必须先落入 SSBO——geometry/forward 里的
            // UploadLightsForPass 发生在本 pass 之后，不能依赖它。
            if (renderPass.type == VL::RenderGraphPassType::LightCulling)
            {
                ctx.passServices.UploadLightsForPass(
                    ctx.swapChainImageIndex,
                    ctx.renderScene.lights);
                PassBarrier::PrepareForPass(
                    commandBuffer, renderGraph, passIndex, ctx.swapChainImageIndex);
                const auto& lightCulling = renderGraph.GetLightCulling();
                if (lightCulling)
                {
                    lightCulling->Record(
                        commandBuffer, ctx.swapChainImageIndex, renderPass);
                }
                ctx.gpuTimer.EndPass(commandBuffer, passTimed);
                continue;
            }
            if (renderPass.type == VL::RenderGraphPassType::SsrDepthPyramid)
            {
                PassBarrier::PrepareForPass(commandBuffer, renderGraph, passIndex, ctx.swapChainImageIndex);
                renderGraph.GetSsrDepthPyramid()->Record(commandBuffer, ctx.swapChainImageIndex);
                ctx.gpuTimer.EndPass(commandBuffer, passTimed);
                continue;
            }
            VL::PassRuntimeContext passContext{
                commandBuffer,
                renderPass,
                renderGraph,
                passIndex,
                ctx.swapChainImageIndex,
                ctx.renderScene,
                ctx.resolvedScene,
                ctx.passServices,
                renderToViewport
            };
            // 阴影 pass 把 before/after draw 数写回这里；非阴影 pass 不接收统计指针。
            VL::ShadowCasterCullStats shadowCasterCullStats;
            shadowCasterCullStats.cascadeIndex = renderPass.shadowCascadeIndex;
            if (renderPass.type == VL::RenderGraphPassType::Shadow)
            {
                passContext.shadowCasterCullStats = &shadowCasterCullStats;
            }
            const bool captureGeometry = terrainCaptureHooks &&
                renderPass.type == VL::RenderGraphPassType::Geometry;
            if (captureGeometry)
            {
                if (!terrainCaptureBridge)
                    terrainCaptureBridge = std::make_shared<TerrainCaptureFrameBridge>();
                if (auto* lit = dynamic_cast<ITerrainLitCaptureHooks*>(terrainCaptureHooks.get()))
                {
                    if (!compositedTransaction.service)
                        throw std::logic_error("Lit capture requires an actual recording terrain World");
                    lit->SetReferencePoolOwner(compositedTransaction.service->DiagnosticReferencePoolOwner());
                }
                terrainCaptureBridge->BeforeGeometry(passContext, ctx, frameContext,
                    compositedTransaction.service, terrainCaptureHooks);
            }
            ctx.passRuntime.RecordPass(renderPassName, passContext);
            if (terrainCaptureHooks)
                RecordOptionalTerrainLitAfterPass(passContext);
            if (captureGeometry)
                terrainCaptureBridge->AfterGeometry(commandBuffer);
            if (PassBarrier::CaptureFrameHistory(commandBuffer, renderGraph, passIndex, ctx.swapChainImageIndex))
                capturedFrameHistory = true;
            if (renderPass.type == VL::RenderGraphPassType::Shadow &&
                shadowCasterCullStats.cascadeIndex <
                    VL::CsmSettings::MaxCascadeCount)
            {
                ctx.frameShadowCasterCullStats[shadowCasterCullStats.cascadeIndex] =
                    shadowCasterCullStats;
            }
            ctx.gpuTimer.EndPass(commandBuffer, passTimed);
            if (renderPassName == "deferredLighting" && ctx.surfelGiRuntime)
            {
                const auto& resources = renderGraph.GetResourcesResolve();
                const auto depth = resources.find("sceneDepth");
                const auto material = resources.find("gbufferB");
                const auto normal = resources.find("gbufferA");
                const auto velocity = resources.find("gbufferVelocity");
                const auto& compiledResources = renderGraph.GetCompiledRenderGraph().resources;
                const auto transferable = std::find_if(compiledResources.begin(), compiledResources.end(),
                    [](const auto& resource) {
                        return resource.name == "sceneDepth" &&
                            std::find(resource.usage.begin(), resource.usage.end(), "transferSrc") != resource.usage.end();
                    });
                if (ctx.surfelGiRuntime->UsesTileFeedback() && ctx.surfelGiPipelineFactory &&
                    depth != resources.end() && material != resources.end() && normal != resources.end() &&
                    velocity != resources.end() &&
                    std::find(renderPass.inputResources.begin(), renderPass.inputResources.end(), "gbufferVelocity") !=
                        renderPass.inputResources.end() &&
                    std::find(renderPass.inputResources.begin(), renderPass.inputResources.end(), "gbufferA") !=
                        renderPass.inputResources.end() &&
                    std::find(renderPass.inputResources.begin(), renderPass.inputResources.end(), "sceneDepth") !=
                        renderPass.inputResources.end() &&
                    std::find(renderPass.inputResources.begin(), renderPass.inputResources.end(), "gbufferB") !=
                        renderPass.inputResources.end())
                    surfelGiUpload.receiverFeedback = ctx.surfelGiRuntime->RecordTileFeedback(
                        commandBuffer, ctx.backend, *ctx.surfelGiPipelineFactory,
                        depth->second.at(ctx.swapChainImageIndex), material->second.at(ctx.swapChainImageIndex),
                        normal->second.at(ctx.swapChainImageIndex),
                        velocity->second.at(ctx.swapChainImageIndex),
                        ctx.renderScene.worldGeneration, ctx.renderScene.camera);
                else if (depth != resources.end() && transferable != compiledResources.end())
                    surfelGiUpload.receiverFeedback = ctx.surfelGiRuntime->RecordReceiverFeedback(
                        commandBuffer, ctx.backend, depth->second.at(ctx.swapChainImageIndex),
                        ctx.renderScene.worldGeneration, ctx.renderScene.camera);
            }
            if (renderPass.type == VL::RenderGraphPassType::TerrainFeedback)
            {
                const bool qualityTimed =
                    ctx.gpuTimer.BeginPass(commandBuffer, "terrainQualityAfterFeedback");
                terrainQualityTransaction.RecordAfterFeedback(passContext);
                ctx.gpuTimer.EndPass(commandBuffer, qualityTimed);
            }
        }

        // 与 GPU 表同周期（120 帧）输出；只有 --gpu-stats 打开时才打印。
        if (ctx.gpuPassStatsLoggingEnabled)
        {
            ++ctx.shadowCasterCullStatsFramesSinceLog;
            if (ctx.shadowCasterCullStatsFramesSinceLog >=
                VL::kGpuPassTimingWindowFrames)
            {
                ctx.shadowCasterCullStatsFramesSinceLog = 0;
                ctx.logShadowCasterCullStats();
            }
            ++passCpuTimings.frames;
            if (passCpuTimings.frames >= VL::kGpuPassTimingWindowFrames)
            {
                passCpuTimings.Log();
                passCpuTimings.frames = 0;
                passCpuTimings.microseconds.clear();
            }
        }
        ctx.logLocalShadowCasterStatistics();
        }

        if (!ctx.offlineMode && viewportOutput)
        {
            TerrainCompositedLoadingTarget loadingTarget;
            loadingTarget.view = viewportOutput->GetShaderDescriptorView();
            loadingTarget.format = viewportOutput->format;
            loadingTarget.extent = vk::Extent2D(viewportOutput->width, viewportOutput->height);
            loadingTarget.layout = vk::ImageLayout::eColorAttachmentOptimal;
            loadingTarget.owner = CaptureRenderGraphDepthOwner(viewportOutput->image);
            loadingTarget.ownerGeneration = renderGraph.GetOwnerGeneration();
            terrainQualityTransaction.RecordLoading(ctx, commandBuffer, loadingTarget);
        }
        else if (!ctx.offlineMode)
        {
            TerrainCompositedLoadingTarget loadingTarget;
            loadingTarget.view = ctx.backend.GetSwapchainImageViews().at(ctx.swapChainImageIndex);
            loadingTarget.format = ctx.backend.GetSwapchainImageFormat();
            loadingTarget.extent = ctx.backend.GetSwapchainExtent();
            loadingTarget.layout = vk::ImageLayout::ePresentSrcKHR;
            loadingTarget.owner = ctx.backend.CapturePresentTargetLifetime();
            loadingTarget.ownerGeneration = ctx.backend.GetPresentTargetGeneration();
            terrainQualityTransaction.RecordLoading(ctx, commandBuffer, loadingTarget);
        }
        if (ctx.uiOverlayRenderer.IsInitialized() && ctx.currentUiSnapshot != nullptr)
        {
            if (viewportOutput != nullptr)
            {
                // 场景 attachment 写入先完成，RmlUi 图像再采样；布局和句柄只在 RT 消费。
                vk::ImageMemoryBarrier barrier;
                barrier.setImage(viewportOutput->image)
                    .setSubresourceRange({vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
                    .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
                    .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
                    .setOldLayout(vk::ImageLayout::eColorAttachmentOptimal)
                    .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
                    .setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite)
                    .setDstAccessMask(vk::AccessFlagBits::eShaderRead);
                commandBuffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                    vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, barrier);
            }
            VulkanDebug::ScopedRegion uiRegion(
                commandBuffer,
                "UI Overlay",
                VulkanDebug::DebugCategory::eDefault);
            const RenderResource* debugDepth = nullptr;
            if (!ctx.offlineMode && ctx.currentUiSnapshot->debugDepthTest)
                debugDepth = PassBarrier::BeginSceneDepthRead(commandBuffer, renderGraph, ctx.swapChainImageIndex);
            ctx.uiOverlayRenderer.Record(
                commandBuffer,
                ctx.swapChainImageIndex,
                *ctx.currentUiSnapshot,
                viewportOutput ? viewportOutput->imageView : vk::ImageView{},
                viewportOutput ? viewportOutput->sampler : vk::Sampler{},
                debugDepth ? debugDepth->GetShaderDescriptorView() : vk::ImageView{},
                debugDepth ? debugDepth->sampler : vk::Sampler{});
            if (debugDepth) PassBarrier::EndSceneDepthRead(commandBuffer, renderGraph, ctx.swapChainImageIndex);
        }
    }
    catch (const WorldBindingDescriptorRetry& retry)
    {
        if (retry.imageIndex != frameContext.swapchainImageIndex ||
            std::string_view(retry.operation) == "unbound")
            throw std::logic_error("Descriptor retry has no matching acquired-image operation");
        // Debug/render scope 已结束，先弃录制再让外层事务 Abort；尚未登记 feedback/screenshot。
        ctx.backend.DiscardFrameCommands(frameContext);
        ctx.gpuTimer.AbortFrame();
        if (ctx.abandonFrameGpuQueries) ctx.abandonFrameGpuQueries();
        if (terrainCaptureBridge)
            terrainCaptureBridge->AbortProvenUnsubmitted(frameContext.disposition.Phase());
        throw;
    }
    catch (...)
    {
        if (terrainCaptureBridge && terrainCaptureBridge->HasCurrent() &&
            !terrainCaptureBridge->SubmitWasAttempted())
        {
            // helper/实际 draw 异常也先弃命令，再展开外层 Service/Terrain 事务。
            ctx.backend.DiscardFrameCommands(frameContext);
            ctx.gpuTimer.AbortFrame();
            if (ctx.abandonFrameGpuQueries) ctx.abandonFrameGpuQueries();
            terrainCaptureBridge->AbortProvenUnsubmitted(frameContext.disposition.Phase());
        }
        throw;
    }

    if (!ctx.offlineMode)
    {
        auto fault = TakeFrameSubmitFault(
            compositedTransaction.service, ctx.renderScene.worldGeneration, feedbackSubmittedEpoch,
            frameIdentity.renderFrame);
        if (fault)
        {
            // 所有 render/debug scope 已闭合；先废弃命令，再展开 terrain/quality RAII。
            ctx.backend.DiscardFrameCommands(frameContext);
            ctx.gpuTimer.AbortFrame();
            if (ctx.abandonFrameGpuQueries) ctx.abandonFrameGpuQueries();
            if (terrainCaptureBridge)
                terrainCaptureBridge->AbortProvenUnsubmitted(frameContext.disposition.Phase());
            throw FrameAbortIntent{std::move(*fault)};
        }
        if (terrainFeedbackStreaming)
        {
            // terrainFeedback 是 graph-owned 的 per-swapchain-image RT；
            // 帧末把当前 image 拷进该 frameIndex 的 host-visible ring 槽。
            const auto& resolveResources =
                renderGraph.GetResourcesResolve();
            const auto feedbackIt =
                resolveResources.find("terrainFeedback");
            if (terrainFeedbackStreaming->feedbackRing &&
                feedbackIt != resolveResources.end() &&
                ctx.swapChainImageIndex < feedbackIt->second.size())
            {
                terrainFeedbackStreaming->feedbackRing->RecordCopy(
                    commandBuffer,
                    feedbackIt->second[ctx.swapChainImageIndex].image,
                    frameIndex,
                    feedbackSubmittedEpoch,
                    feedbackFrameTag);
            }
            // L4b：4 张层页 attachment 与覆盖页 RT 在同一次录制里回读。
            // 只有真正使用 layer mode 1 时才记录，mode 0 不产生额外拷贝。
            if (terrainFeedbackStreaming->composited &&
                terrainFeedbackStreaming->composited->HasSurfaces() &&
                terrainFeedbackStreaming->compositedFeedbackRing)
            {
                std::array<vk::Image, VL::TerrainCompositedFeedbackSlotCount>
                    layerImages{};
                bool allPresent = true;
                for (uint32_t slot = 0;
                     slot < VL::TerrainCompositedFeedbackSlotCount;
                     ++slot)
                {
                    const auto layerIt = resolveResources.find(
                        "terrainCompositedFeedback" + std::to_string(slot));
                    if (layerIt == resolveResources.end() ||
                        ctx.swapChainImageIndex >= layerIt->second.size())
                    {
                        allPresent = false;
                        break;
                    }
                    layerImages[slot] =
                        layerIt->second[ctx.swapChainImageIndex].image;
                }
                if (allPresent)
                {
                    terrainFeedbackStreaming->compositedFeedbackRing->RecordCopy(
                        commandBuffer,
                        layerImages,
                        frameIndex,
                        feedbackSubmittedEpoch,
                        feedbackFrameTag);
                }
            }
        }
    }

    std::optional<std::string> screenshotPath;
    {
        std::lock_guard<std::mutex> lock(ctx.pendingScreenshotPathMutex);
        screenshotPath = std::move(ctx.pendingScreenshotPath);
        ctx.pendingScreenshotPath.reset();
    }

    bool screenshotRecorded = false;
    std::string screenshotRecordError;
    if (screenshotPath.has_value())
    {
        screenshotRecorded = ctx.backend.RecordSwapchainScreenshot(
            frameContext,
            screenshotPath.value(),
            screenshotRecordError);
        if (!screenshotRecorded)
        {
            std::cout << "[Diagnostics][Warning] Screenshot record failed: " <<
                screenshotRecordError << std::endl;
        }
    }

    // 本帧查询随 SubmitFrame 进入 GPU；下次复用该 frame slot 时（fence 已等待）再读回。
    ctx.gpuTimer.EndFrame();
    // RenderSystem only records pass commands. Queue, semaphore, fence,
    // swapchain, present, and retire epoch details stay backend-owned.
    {
        PROFILE_SCOPE("RT.SubmitPresent");
        if (terrainCaptureBridge)
            terrainCaptureBridge->SubmitAttempted();
        ctx.backend.SubmitFrame(frameContext, ctx.currentFrame);
        // 提交成功是 query 批次的唯一确认点：此后本帧 timestamp 才允许下一轮读回。
        if (ctx.submitFrameGpuQueries) ctx.submitFrameGpuQueries();
        if (terrainCaptureBridge)
        {
            terrainCaptureBridge->Submitted(frameContext.disposition.Phase(), feedbackSubmittedEpoch);
            terrainCaptureBridge->DetachCurrent();
        }
        ctx.gpuTimer.FrameSubmitted();
        terrainQualityTransaction.Submitted(feedbackSubmittedEpoch);
    }
    renderGraph.SetFrameHistoryAvailable(capturedFrameHistory &&
        ctx.renderScene.debugViewMode == kRenderViewModeLit);
    if (capturedFrameHistory)
    {
        historyCameraPosition = historyCamera.position;
        historyCameraForward = historyCamera.forward;
        historyProjection = historyCamera.projection;
    }
    // 提交成功后才确认 dirty：失败路径由 TerrainUploadTransaction 析构 Abort。
    terrainUploadTransaction.Commit();
    if (compositedTransaction.service)
        compositedTransaction.service->Commit(feedbackSubmittedEpoch);
    if (compositedTransaction.service && feedbackSubmittedEpoch % 120 == 0)
    {
        const char* qualityOutput = std::getenv("VULKANLEARN_RVT_QUALITY_DIR");
        if (qualityOutput && *qualityOutput)
            compositedTransaction.service->ReportStats();
    }
    compositedTransaction.committed = true;
    if (terrainFeedbackStreaming)
    {
        terrainFeedbackStreaming->uploadedPagesTotal += terrainUploadPageCount;
        terrainFeedbackStreaming->lastUploadedPages = terrainUploadPageCount;
        terrainFeedbackStreaming->gpuBakedPagesTotal += terrainGpuBakeJobCount;
        terrainFeedbackStreaming->lastGpuBakedPages = terrainGpuBakeJobCount;
        ctx.terrainRuntime.PublishTerrainStreamingStats(
            terrainFeedbackStreaming,
            frameContext.completedEpoch);
    }
    ++ctx.submittedFrameSerial;
    ctx.submittedCameraGeneration = ctx.renderScene.worldGeneration;
    ctx.submittedViewProjection = ctx.renderScene.camera.viewProjection;
    if (!ctx.offlineMode)
        for (const auto& material : ctx.resolvedScene.materialGroups)
            for (const auto& instance : material.materialInstances)
                for (const auto& draw : instance.draws)
                {
                    const auto& packet = ctx.renderScene.drawPackets.at(draw.drawPacketIndex);
                    if (packet.skinPose && draw.objectResourceEntry)
                        draw.objectResourceEntry->GetResources().submittedSkin.Commit(
                            packet.skinPose, packet.model, ctx.submittedFrameSerial);
                }
    if (!ctx.offlineMode && renderGraph.GetAutoExposure())
        renderGraph.GetAutoExposure()->OnFrameSubmitted();

    if (screenshotRecorded)
    {
        std::string screenshotError;
        if (ctx.backend.CompleteSwapchainScreenshot(screenshotError))
        {
            std::cout << "[Diagnostics][Info] Screenshot saved: " <<
                screenshotPath.value() << std::endl;
        }
        else
        {
            std::cout << "[Diagnostics][Warning] Screenshot failed: " <<
                screenshotError << std::endl;
        }
    }

    ObservePostAbortSubmittedFrame(ctx.renderScene.worldGeneration, feedbackSubmittedEpoch, frameIdentity.renderFrame);
    if (NeedsDescriptorRecoveryWitness())
    {
        const auto bindings = CurrentImageBindingIdentity(renderGraph, ctx.swapChainImageIndex);
        ObserveDescriptorRecoverySubmittedFrame(frameIdentity, bindings ? &*bindings : nullptr);
    }
    ctx.currentFrame = ctx.currentFrame + 1;
    }
    catch (const WorldBindingDescriptorRetry& retry)
    {
        if (frameContext.disposition.Phase() != AcquiredFramePhase::Discarded)
            throw std::logic_error("Descriptor retry escaped protected pre-submit discard scope");
        const auto result = ctx.backend.FrameAbandonAfterAcquire(frameContext, ctx.currentFrame);
        ++ctx.currentFrame;
        ObserveRecoveredDescriptorFrame(frameIdentity, result,
            {retry.worldGeneration, retry.bindingRevision}, retry.operation, retry.originalResult,
            static_cast<uint32_t>(retry.cause));
        if (taskFrameWorkerActive)
            throw DescriptorFrameSkipped(result);
        return;
    }
    catch (const FrameAbortIntent& intent)
    {
        // 到此三个事务已析构，未发生 ServiceCommit；恢复失败的 Vulkan 异常保持 fatal。
        const auto result = ctx.backend.FrameAbandonAfterAcquire(frameContext, ctx.currentFrame);
        ++ctx.currentFrame;
        ObserveRecoveredFrameAbort(intent.fault, result, frameIdentity.renderFrame);
        if (taskFrameWorkerActive)
            throw TaskFrameAborted(result, intent.fault.failure.faultId);
        return;
    }
    catch (...)
    {
        // 提交前失败的帧命令同样不会到达 GPU：作废本帧 query 批次，
        // 否则下一次复用该 image 会读取从未写入的 timestamp 槽位。
        if (frameContext.disposition.Phase() != AcquiredFramePhase::Submitted)
        {
            ctx.gpuTimer.AbortFrame();
            if (ctx.abandonFrameGpuQueries) ctx.abandonFrameGpuQueries();
        }
        if (terrainCaptureBridge && terrainCaptureBridge->HasCurrent())
        {
            const auto original = std::current_exception();
            if (frameContext.disposition.Phase() == AcquiredFramePhase::Submitted)
                terrainCaptureBridge->Submitted(frameContext.disposition.Phase(),
                    uint64_t(ctx.currentFrame) + 1);
            else if (!terrainCaptureBridge->SubmitWasAttempted())
            {
                if (frameContext.disposition.Phase() == AcquiredFramePhase::Recording)
                    ctx.backend.DiscardFrameCommands(frameContext);
                terrainCaptureBridge->AbortProvenUnsubmitted(frameContext.disposition.Phase());
            }
            // 不确定的 queue 结果保持 owner 至真实退休/设备关闭，原始错误仍 fatal。
            terrainCaptureBridge->DetachCurrent();
            std::rethrow_exception(original);
        }
        throw;
    }
}

} // namespace VL


