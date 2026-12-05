#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <set>
#include <vulkan/vulkan.hpp>

#include "render/resource/tressfxGeometryCache.h"
#include "render/resource/terrainCompositedWorldBindings.h"

class Material;
class MaterialInstance;
class RenderableObject;
class Texture;

namespace VL
{

class RendererObjectResourceEntry;
struct TerrainStreamingState;
struct WorldWind;
using AtmosphereFrameBake = std::function<void(vk::CommandBuffer, float, float, bool, bool)>;

// Renderer-side CPU resource cache. Global resources survive world reloads;
// world-local resources are prepared in isolated candidate packages and retired
// through ResourceRetireQueue when replaced.
class RendererResourceCache
{
public:
    struct WorldLocalResourcePackage
    {
        uint64_t ownerGeneration = 0;
        std::unordered_map<std::string, std::shared_ptr<Texture>> worldTextures;
        AtmosphereFrameBake atmosphereFrameBake;
        uint64_t worldTextureRevision = 0;
        DescriptorBindingSnapshot descriptorBindings;
        WorldDescriptorBudget descriptorBudget;
        std::unordered_map<std::string, std::shared_ptr<RenderableObject>> renderableObjects;
        std::unordered_map<std::string, std::shared_ptr<Material>> materials;
        std::unordered_map<std::string, std::shared_ptr<MaterialInstance>> materialInstances;
        std::unordered_map<std::string, std::shared_ptr<RendererObjectResourceEntry>> objectResources;
        std::unordered_map<std::string, std::shared_ptr<Texture>> textures;
        // World-local 地形流式状态（page manager + GPU page/layer 资源）。
        // 完整 World 候选拥有独立实例；扩展候选与 MI 预览只读共享同一实例；
        // 候选失败时随 package 析构。
        std::shared_ptr<TerrainStreamingState> terrainStreaming;
        // 动态资源身份随 package 传递；A 引入、B 复用的键在 B 最后释放时仍可回收。
        std::set<std::string> dynamicMeshes, dynamicMaterials, dynamicInstances, dynamicTextures;

        bool Empty() const noexcept;
    };

    using WorldLocalResourcePackageHandle =
        std::shared_ptr<WorldLocalResourcePackage>;
    using ImmutableWorldLocalResourceRefs =
        std::shared_ptr<const WorldLocalResourcePackage>;

    struct WorldLocalMaterialInstanceCapture
    {
        uint64_t ownerGeneration = 0;
        std::shared_ptr<MaterialInstance> materialInstance;
    };

    static RendererResourceCache& GetInstance()
    {
        static RendererResourceCache instance;
        return instance;
    }

    RendererResourceCache(const RendererResourceCache&) = delete;
    RendererResourceCache& operator=(const RendererResourceCache&) = delete;
    RendererResourceCache(RendererResourceCache&& other) noexcept;
    RendererResourceCache& operator=(RendererResourceCache&& other) noexcept;

    // Resolve 阶段持锁的 RAII 入口：递归锁允许后续 getter 在同一线程继续加锁，
    // 但 map 在整段 resolve 期间不会被 GT 候选/扩展或 package 交换修改。
    using RecursiveLock = std::unique_lock<std::recursive_mutex>;
    RecursiveLock LockForFrame() const;

    void Clear();

    // Creates an isolated cache for candidate construction. Global texture
    // bindings are copied for lookup; all later Bind calls affect only the
    // returned cache instance.
    RendererResourceCache BeginCandidate(uint64_t ownerGeneration) const;

    // MI preview 复用当前 World 的稳定资源，但独立创建可替换的材质、MI
    // 和对象 descriptor；旧 package 仍由 active owner 持有直到提交完成。
    RendererResourceCache BeginActiveWorldCandidate(
        uint64_t ownerGeneration) const;
    // 纯增量资产只新增资源键，保留已有对象 descriptor；不得替换共享的活动 Material。
    RendererResourceCache BeginWorldExtensionCandidate(uint64_t ownerGeneration) const;
    RendererResourceCache RebaseWorldExtensionCandidate(RendererResourceCache extension,
        ImmutableWorldLocalResourceRefs baseline) const;
    void TrackDynamicAdditions(ImmutableWorldLocalResourceRefs baseline);
    void PruneDynamicResources(const std::set<std::string>& meshes,
        const std::set<std::string>& materials, const std::set<std::string>& instances);

    // Keeps the currently active package alive without exposing mutable maps.
    ImmutableWorldLocalResourceRefs
    CaptureActiveWorldLocalResources() const;

    // 先固定 package shared_ptr，再校验 generation 并复制 MI；调用方不会
    // 持有 map 内部地址，因此 World package 交换或回收不会使预览目标悬空。
    std::optional<WorldLocalMaterialInstanceCapture>
    CaptureMaterialInstanceForGeneration(
        uint64_t expectedOwnerGeneration,
        std::string_view normalizedMaterialInstancePath) const;

    // The candidate must come from BeginCandidate(). Commit publishes any
    // missing process-global bindings prepared by the initial candidate and
    // swaps the world-local package pointer. Existing global bindings are
    // immutable, so inherited resources keep the same identity across World
    // generations. The caller owns retirement of the returned old package
    // after the appropriate GPU epoch.
    WorldLocalResourcePackageHandle CommitCandidate(
        RendererResourceCache&& candidate) noexcept;

    void BeginWorldLocalResourceLoad(uint64_t ownerGeneration);
    // Swapchain recreation keeps CPU-side resource bindings, but all
    // per-swapchain buffers and descriptor sets must be rebuilt.
    void ShutdownSwapchainDependentWorldResources();

    void BindGlobalTexture(std::string bindingName, std::shared_ptr<Texture> texture);
    void BindWorldTexture(std::string bindingName, std::shared_ptr<Texture> texture);
    void BindAtmosphereFrameBake(AtmosphereFrameBake bake);
    // Descriptor code still asks for global-set texture bindings. The binding
    // may point to a process-global texture such as BRDF LUT or a world-local
    // texture such as the active environment cubemap.
    std::shared_ptr<Texture> GetGlobalTexture(std::string_view bindingName) const;
    bool HasGlobalTexture(std::string_view bindingName) const;
    std::shared_ptr<Texture> GetWorldTexture(std::string_view bindingName) const;
    void ConfigureWorldDescriptorBudget(uint64_t generation, WorldDescriptorBudget budget);
    DescriptorBindingSnapshot CaptureDescriptorBindingVersion() const;
    PreparedWorldTextureBindings PrepareWorldTextureBindings(
        uint64_t generation, const DescriptorBindingSnapshot& oldIdentity,
        const WorldTextureMap& replacements, const WorldDescriptorBudget& budget);

    void BindRenderableObject(std::string objectKey, std::shared_ptr<RenderableObject> object);
    std::shared_ptr<RenderableObject> GetRenderableObject(std::string_view objectKey) const;
    // 运行时 spawn 的 per-placement 毛发在 actor 销毁后需要单独回收：从活动
    // World 包里摘除并返回对象，调用方按 GPU epoch 交给 ResourceRetireQueue。
    // 键不存在返回 nullptr。
    std::shared_ptr<RenderableObject> TakeRenderableObject(std::string_view objectKey);
    // 当前活动 World 包里的 placement-scoped renderable 数量（诊断/无泄漏核对用）。
    size_t CountPlacementScopedRenderableObjects() const;
    // Advances CPU TressFX guide solvers once per game frame. The active
    // package owns the objects, so world replacement cannot invalidate this
    // traversal while the caller is between frame publication boundaries.
    // 场景风只取 direction * strength（厘米/秒）：GT 不拥有渲染线程的阵风时钟，
    // 阵风相位由 GPU 路径施加，CPU 参考 backend 不复制它。
    void AdvanceTressfxSimulations(float deltaSeconds, const WorldWind& sceneWind);

    void BindMaterial(std::string materialKey, std::shared_ptr<Material> material);
    std::shared_ptr<Material> GetMaterial(std::string_view materialKey) const;

    void BindMaterialInstance(std::string materialInstanceKey, std::shared_ptr<MaterialInstance> materialInstance);
    void RemoveMaterialInstance(std::string_view materialInstanceKey);
    std::shared_ptr<MaterialInstance> GetMaterialInstance(std::string_view materialInstanceKey) const;

    void BindObjectResource(std::string objectName, std::shared_ptr<RendererObjectResourceEntry> objectResource);
    // 摘除并返回逐对象 GPU 资源；调用方按 GPU epoch 交给 ResourceRetireQueue，
    // 避免运行时 chunk 卸载后模型 UBO/descriptor 永久留在 World 包里。
    std::shared_ptr<RendererObjectResourceEntry> TakeObjectResource(
        std::string_view objectName);
    std::shared_ptr<RendererObjectResourceEntry> GetObjectResource(std::string_view objectName) const;

    void BindTexture(std::string textureKey, std::shared_ptr<Texture> texture);
    std::shared_ptr<Texture> GetTexture(std::string_view textureKey) const;

    // 只对 candidate package 写入；提交后随 package 一起发布。
    void BindTerrainStreaming(std::shared_ptr<TerrainStreamingState> streamingState);
    std::shared_ptr<TerrainStreamingState> GetTerrainStreaming() const;
    // 进程级 .tfx 几何导入缓存。候选包共享同一个实例：组编辑/World 重建都不
    // 重新解析几何；条目只读且不持有 GPU 资源。
    TressfxGeometryCache& GetTressfxGeometryCache() const;

private:
    friend class PreparedWorldTextureBindings;
    RendererResourceCache();
    RendererResourceCache(
        std::unordered_map<std::string, std::shared_ptr<Texture>>
            inheritedGlobalTextures,
        uint64_t ownerGeneration);
    WorldLocalResourcePackageHandle DetachWorldLocalResourcesLocked();
    void RetireWorldLocalResources(
        WorldLocalResourcePackageHandle retiredPackage);
    WorldLocalResourcePackage& GetMutableWorldLocalResources();

    mutable std::recursive_mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<Texture>> globalTextures;
    WorldLocalResourcePackageHandle worldLocalResources;
    std::shared_ptr<TressfxGeometryCache> tressfxGeometryCache;
    bool retireWorldLocalResourcesOnClear = true;
};

} // namespace VL
