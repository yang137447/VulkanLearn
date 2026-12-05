#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

#include <vulkan/vulkan.hpp>

#include "render/environment/environmentGpuTimer.h"
#include "render/environment/environmentUpdateDiagnostics.h"
#include "render/environment/environmentUpdateScheduler.h"
#include "render/environment/environmentUpdateState.h"

class Texture;

namespace VL
{

class RendererBackendVulkan;
class RendererResourceCache;
class ProceduralSkyCubeGenerator;
class EnvironmentIblBaker;
struct RenderScene;

// Owns the environment-derived resource schedule: generation state, per-frame
// GPU work plan, GPU timing and the diagnostics mirror published to the UI.
// The sky generator and IBL baker stay owned by RenderSystem; this module only
// sequences them and binds their outputs into the World texture cache.
class EnvironmentRuntime
{
public:
    void Initialize(RendererBackendVulkan& rendererBackend);
    void Shutdown(RendererBackendVulkan& rendererBackend);
    // Drop pending CPU work and the frozen source cube. Kept separate from
    // Shutdown() so renderer teardown keeps its original ordering.
    void ResetPendingWork();

    // World replacement / first scene initialize: drop pending work and the
    // frozen source cube so the next generation starts from the new snapshot.
    void Reset();

    EnvironmentUpdateDiagnostics GetDiagnostics() const;
    void RefreshDiagnostics();

    std::shared_ptr<Texture> GetEnvironmentCube(
        const RenderScene& renderScene,
        const RendererResourceCache& resourceCache,
        const ProceduralSkyCubeGenerator& proceduralSkyCubeGenerator) const;
    void PrepareResources(
        const RenderScene& renderScene,
        RendererResourceCache& resourceCache,
        const ProceduralSkyCubeGenerator& proceduralSkyCubeGenerator,
        const EnvironmentIblBaker& environmentIblBaker) const;

    void RecordIbl(
        vk::CommandBuffer commandBuffer,
        uint32_t swapchainImageIndex,
        const RenderScene& renderScene,
        const RendererResourceCache& resourceCache,
        ProceduralSkyCubeGenerator& proceduralSkyCubeGenerator,
        EnvironmentIblBaker& environmentIblBaker);

    // 帧命令成功提交 / 被丢弃的显式边界，转发给 environmentGpuTimer。
    // 丢弃的帧必须作废本帧 query，避免下一次复用 image 读取未写入的槽位。
    void FrameSubmitted() noexcept;
    void AbandonFrameQueries() noexcept;

private:
    EnvironmentGpuTimer environmentGpuTimer;
    EnvironmentUpdateScheduler environmentUpdateScheduler;
    EnvironmentUpdateState environmentUpdateState;
    std::shared_ptr<Texture> environmentUpdateSourceCube;
    std::optional<Eigen::Vector3f> submittedSkySun;
    std::optional<Eigen::Vector3f> submittedCubeSun;
    std::optional<Eigen::Vector3f> recordedSkySun;
    std::optional<Eigen::Vector3f> recordedCubeSun;
    uint64_t atmosphereCubeGeneration = 0;
    bool recordedAtmosphereFrame = false;
    mutable std::mutex environmentDiagnosticsMutex;
    EnvironmentUpdateDiagnostics environmentDiagnostics;
};

} // namespace VL
