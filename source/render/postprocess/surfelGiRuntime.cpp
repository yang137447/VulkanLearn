#include "render/postprocess/surfelGiRuntime.h"

#include "BaseStructs.h"
#include "core/surfelGiLookup.h"
#include "pipeline/computePipeline.h"
#include "pipeline/pipelineFactory.h"
#include "render/backend/gpuPassTimer.h"
#include "render/backend/rendererBackendVulkan.h"
#include "render/offline/offlineSceneAdapter.h"
#include "render/postprocess/surfelGiUploadProgress.h"
#include "render/resource/rendererResourceCache.h"
#include "renderGraph.h"
#include "texture.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

namespace VL
{

struct SurfelGiBakeRequest
{
    WorldSnapshot snapshot;
    std::shared_ptr<const OfflineWorldAssets> assets;
};

namespace
{
using Clock = std::chrono::steady_clock;
using Lookup = Offline::SurfelGiLookup;
using VisibilityPayload = Offline::SurfelGiVisibilityPayload;
constexpr std::array<const char*, Lookup::MaxBlocks> kBasisResources{
    "surfelGiBasis", "surfelGiBasisUpper", "surfelGiBasisThird", "surfelGiBasisFourth"};
constexpr uint32_t kRowBytes = Lookup::Width * sizeof(Lookup::Texel);
constexpr std::size_t kReceiversPerBatch = 16;
constexpr std::size_t kIncrementalBatch = 8;
constexpr std::size_t kIncrementalLimit = 128;
uint64_t IncrementalBatchKey(uint64_t revision, uint32_t batch)
{
    return (revision << 32) | batch;
}
constexpr std::size_t kFeedbackLimit = 32;
constexpr std::size_t kTileTargetLimit = 128;
constexpr uint64_t kFeedbackInterval = 8;
static_assert(kRowBytes == 4096 && SurfelGiUploadProgress::BytesPerFrame % kRowBytes == 0);

struct PriorityView
{
    Offline::Vec3 position;
    Offline::Vec3 lookAhead;
    Eigen::Matrix4f viewProjection = Eigen::Matrix4f::Zero();
};

enum class ProgressiveMode { Off, All, Visible };
enum class UploadScheduler { Ordered, Priority, Yield };

PriorityView MakePriorityView(const CameraSnapshot& camera)
{
    constexpr double lookAheadCm = 300.0;
    const Offline::Vec3 position{camera.position.x(), camera.position.y(), camera.position.z()};
    const Offline::Vec3 forward{camera.forward.x(), camera.forward.y(), camera.forward.z()};
    return {position, position + forward * lookAheadCm, camera.viewProjection};
}

double PriorityScore(const Offline::SurfelGiLookupGrid& grid, uint32_t block, const PriorityView& view)
{
    return grid.BlockDistanceSquared(block, view.position) +
        grid.BlockDistanceSquared(block, view.lookAhead);
}

uint32_t FocusedReceiverBlock(const Offline::SurfelGiLookupGrid& grid, const PriorityView& view)
{
    const auto& matrix = view.viewProjection;
    if (!matrix.allFinite() || matrix.row(3).head<3>().squaredNorm() == 0)
        return Lookup::MaxBlocks;

    const std::array<Eigen::RowVector4f, 6> planes{matrix.row(3) + matrix.row(0),
        matrix.row(3) - matrix.row(0), matrix.row(3) + matrix.row(1),
        matrix.row(3) - matrix.row(1), matrix.row(2), matrix.row(3) - matrix.row(2)};
    const Eigen::Vector3d origin{grid.origin.x, grid.origin.y, grid.origin.z};
    uint32_t best = Lookup::MaxBlocks;
    double bestScore = std::numeric_limits<double>::infinity();
    for (uint32_t block = 0; block < grid.BlockCount(); ++block)
    {
        const auto [first, end] = grid.Block(block);
        const Eigen::Vector3d low = origin + Lookup::RadiusCm *
            Eigen::Vector3d(first[0], first[1], first[2]);
        const Eigen::Vector3d high = origin + Lookup::RadiusCm *
            Eigen::Vector3d(end[0], end[1], end[2]);
        const auto outside = [&](const Eigen::RowVector4f& plane) {
            const Eigen::RowVector3d normal = plane.head<3>().cast<double>();
            const Eigen::Vector3d corner{normal.x() > 0 ? high.x() : low.x(),
                normal.y() > 0 ? high.y() : low.y(), normal.z() > 0 ? high.z() : low.z()};
            return normal.dot(corner) + plane.w() < -0.05 * normal.norm();
        };
        if (std::any_of(planes.begin(), planes.end(), outside))
            continue;
        const double score = PriorityScore(grid, block, view);
        if (score < bestScore)
        {
            best = block;
            bestScore = score;
        }
    }
    return best;
}

uint32_t BakeDelayMilliseconds(const char* name)
{
    if (const char* value = std::getenv(name))
    {
        char* end = nullptr;
        const auto parsed = std::strtoul(value, &end, 10);
        if (value[0] != '-' && end != value && *end == '\0')
            return static_cast<uint32_t>(std::min(parsed, 60000ul));
    }
    return 0;
}

VisibilityPayload ReadVisibilityPayload()
{
    if (const char* clearance = std::getenv("VULKANLEARN_SURFEL_TEST_CLEARANCE"))
        if (std::strcmp(clearance, "1") == 0)
            return VisibilityPayload::DirectionalClearance;
    if (const char* moments = std::getenv("VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS"))
        if (std::strcmp(moments, "1") == 0)
            return VisibilityPayload::DepthMoments;
    return VisibilityPayload::Exact;
}

const char* VisibilityPayloadFields(VisibilityPayload payload)
{
    if (payload == VisibilityPayload::DirectionalClearance)
        return " clearance=4";
    if (payload == VisibilityPayload::DepthMoments)
        return " depthMoments=4x4";
    return "";
}

std::optional<Offline::SurfelGiZonePlanes> ReadZonePlanes(const nlohmann::json& scene)
{
    if (!scene.contains("surfelGiZones"))
        return {};
    const auto& zones = scene.at("surfelGiZones");
    return Offline::SurfelGiZonePlanes{zones.at("leftEndZCm").get<double>(),
        zones.at("rightBeginZCm").get<double>(), zones.at("upperBeginYCm").get<double>()};
}

void Log(uint64_t world, uint64_t revision, const char* state, const std::string& detail = {}) noexcept
{
    try
    {
        std::ostringstream message;
        message << "[SurfelGi] world=" << world << " revision=" << revision << " state=" << state;
        if (!detail.empty())
            message << ' ' << detail;
        message << '\n';
        std::cout << message.str() << std::flush;
    }
    catch (...) {}
}

Offline::Vec3 ReadProxyVector(const nlohmann::json& value)
{
    if (!value.is_array() || value.size() != 3 ||
        !std::all_of(value.begin(), value.end(), [](const auto& component) { return component.is_number(); }))
        throw std::invalid_argument("Surfel GI proxy expects a numeric vec3");
    return {value[0].get<double>(), value[1].get<double>(), value[2].get<double>()};
}

Offline::SurfelGiScene PrepareProxy(const WorldSnapshot& snapshot, const nlohmann::json& proxy,
                                   Offline::SurfelGiBakeCancellation cancellation,
                                   const Offline::SurfelGiSettings& settings, bool ignoreEnvironment)
{
    if ((!ignoreEnvironment && snapshot.environment.type != EnvironmentType::None) || snapshot.lights.size() > 1 ||
        (!snapshot.lights.empty() && snapshot.lights.front().type != LightSnapshotType::Directional))
        throw std::invalid_argument("Surfel GI proxy accepts only no environment and at most one directional light");
    if (!proxy.is_array() || proxy.empty() || proxy.size() > 16)
        throw std::invalid_argument("Surfel GI proxy expects 1 to 16 geometry groups");
    using Role = Offline::SurfelGiRole;
    std::vector<Offline::Mesh> meshes(proxy.size());
    std::vector<Offline::MeshInstance> instances;
    std::vector<Role> roles;
    std::size_t triangleCount = 0;
    bool hasReceiver = false;
    for (const auto& group : proxy)
    {
        cancellation.Check();
        const auto name = group.at("role").get<std::string>();
        auto role = Role::Receiver;
        if (name == "occluder")
            role = Role::Occluder;
        else if (name == "source")
            role = Role::Source;
        else if (name == "reservedReceiver")
            role = Role::ReservedReceiver;
        else if (name != "receiver")
            throw std::invalid_argument("Unknown Surfel GI proxy role: " + name);
        hasReceiver |= role == Role::Receiver;
        const auto& triangles = group.at("triangles");
        if (!triangles.is_array() || triangles.empty() || triangles.size() > Lookup::MaxOccluders - triangleCount)
            throw std::length_error("Invalid Surfel GI proxy triangle count");
        triangleCount += triangles.size();
        auto& mesh = meshes[instances.size()];
        for (const auto& corners : triangles)
        {
            if (!corners.is_array() || corners.size() != 3)
                throw std::invalid_argument("Surfel GI proxy expects three triangle vertices");
            const std::array<Offline::Vec3, 3> vertices{
                ReadProxyVector(corners[0]), ReadProxyVector(corners[1]), ReadProxyVector(corners[2])};
            if (Offline::length(Offline::cross(vertices[1] - vertices[0], vertices[2] - vertices[0])) <= 1e-12)
                throw std::invalid_argument("Degenerate Surfel GI proxy triangle");
            mesh.triangles.push_back({vertices, {}});
        }
        auto& instance = instances.emplace_back();
        instance.mesh = &mesh;
        instance.model = Offline::SurfaceModel::Lambert;
        instance.baseColor = role == Role::Occluder ? Offline::Vec3{} : ReadProxyVector(group.at("reflectance"));
        roles.push_back(role);
    }
    if (!hasReceiver)
        throw std::invalid_argument("Surfel GI proxy needs a receiver group");
    Offline::Vec3 toLight;
    if (!snapshot.lights.empty())
    {
        const auto& direction = snapshot.lights.front().direction;
        toLight = {-direction.x(), -direction.y(), -direction.z()};
    }
    return Offline::PrepareSurfelGiScene(instances, toLight, settings, {}, cancellation, roles);
}

Offline::SurfelGiScene PrepareScene(const SurfelGiBakeRequest& request,
                                   Offline::SurfelGiBakeCancellation cancellation,
                                   const Offline::SurfelGiSettings& settings, bool automaticFeedback)
{
    const auto& sceneJson = request.assets->sceneJson;
    if (sceneJson.value("runtimeMode", std::string("authoring")) != "authoring" ||
        sceneJson.contains("projectile") || sceneJson.contains("spawnAssets"))
        throw std::runtime_error("Surfel GI probe does not accept gameplay or spawn recipes");
    for (const auto& object : sceneJson.at("objects"))
    {
        cancellation.Check();
        const auto type = object.at("type").get<std::string>();
        if (type == "blueprintInstance" && automaticFeedback && sceneJson.contains("surfelGiProxy") &&
            sceneJson.contains("surfelGiZones"))
            continue;
        if (type != "mesh" && type != "camera" && type != "directionalLight" && type != "environment")
            throw std::runtime_error("Surfel GI probe only accepts static meshes, a camera and an optional directional light");
    }
    if (sceneJson.contains("surfelGiProxy"))
        return PrepareProxy(request.snapshot, sceneJson.at("surfelGiProxy"), cancellation, settings,
            automaticFeedback && sceneJson.contains("surfelGiZones"));
    const auto input = BuildSurfelGiSceneInput(
        request.snapshot, *request.assets, cancellation.revision, cancellation.expected);
    if (input.IsFailure())
        throw std::runtime_error(FormatRuntimeError(input.Error()));
    const auto& scene = input.Value().geometry.scene;
    return Offline::PrepareSurfelGiScene(scene.instances,
        scene.directionalLight ? scene.toLight : Offline::Vec3{}, {},
        input.Value().emissiveRadianceByInstance, cancellation);
}

struct BakedResult
{
    Lookup basis;
    uint64_t worldGeneration = 0;
    uint64_t revision = 0;
    uint32_t block = 0;
    Clock::time_point started;
    bool coarse = false;
    std::optional<Offline::SurfelGiLookupGrid> uploadGrid;
    uint32_t incrementalBatch = 0;
};

struct UploadStaging
{
    explicit UploadStaging(RendererBackendVulkan& backend) : backend(backend) {}
    ~UploadStaging()
    {
        if (buffer.HasResources())
            backend.DestroyBufferSet(buffer);
    }

    RendererBackendVulkan& backend;
    Buffer buffer;
    uint64_t lastSubmittedEpoch = 0;
};

struct Upload
{
    BakedResult result;
    std::shared_ptr<Texture> texture;
    SurfelGiUploadProgress progress;
    Clock::time_point firstSliceAt{};
};

struct ReceiverFeedback
{
    uint64_t world = 0;
    uint64_t revision = 0;
    std::vector<std::pair<std::size_t, Offline::Vec3>> samples;
};

struct FeedbackReadback : UploadStaging
{
    using UploadStaging::UploadStaging;
    ReceiverFeedback probes;
    std::array<Eigen::Vector3f, kFeedbackLimit> ndc;
    Eigen::Matrix4f inverseViewProjection;
};

struct TileFeedbackReadback : UploadStaging
{
    using UploadStaging::UploadStaging;
    ~TileFeedbackReadback()
    {
        if (pool)
            backend.DestroyDescriptorPool(pool);
    }
    static constexpr std::size_t Slots = 512;
    static constexpr std::size_t HeaderBytes = 112;
    using Point = std::array<Lookup::Texel, 2>;
    static constexpr std::size_t Bytes = HeaderBytes + Slots * sizeof(Point);
    vk::DescriptorPool pool;
    vk::DescriptorSet set;
    std::shared_ptr<ComputePipeline> pipeline;
    std::array<std::shared_ptr<Texture>, Lookup::MaxBlocks> bases;
    ReceiverFeedback targets;
};

std::unique_ptr<Upload> AllocateUpload(RendererBackendVulkan& backend, BakedResult result)
{
    auto upload = std::make_unique<Upload>();
    upload->result = std::move(result);
    const auto texels = upload->result.basis.texels.size();
    if (texels == 0 || texels % Lookup::Width != 0)
        throw std::runtime_error("Invalid Surfel GI lookup extent");
    upload->progress.totalRows = static_cast<uint32_t>(texels / Lookup::Width);
    Texture::EmptyArrayDesc descriptor;
    descriptor.width = Lookup::Width;
    descriptor.height = upload->progress.totalRows;
    descriptor.format = vk::Format::eR32G32B32A32Sfloat;
    descriptor.filter = vk::Filter::eNearest;
    descriptor.wrapMode = vk::SamplerAddressMode::eClampToEdge;
    descriptor.debugName = "Surfel GI world basis";
    upload->texture = Texture::CreateUninitialized2D(backend, descriptor);
    return upload;
}
} // namespace

struct SurfelGiRuntime::Impl
{
    Impl() : worker([this] { Run(); }) {}

    ~Impl()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            revision.fetch_add(1, std::memory_order_relaxed);
        }
        cv.notify_one();
        worker.join();
    }

    void Run()
    {
        for (;;)
        {
            std::shared_ptr<const SurfelGiBakeRequest> request;
            uint64_t jobRevision = 0;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return stopping || pending; });
                if (stopping)
                    return;
                request.swap(pending);
                jobRevision = revision.load(std::memory_order_relaxed);
            }
            const auto world = request->snapshot.worldGeneration;
            try
            {
                const auto started = Clock::now();
                Log(world, jobRevision, "baking", "delayMs=" + std::to_string(delayMs));
                const Offline::SurfelGiBakeCancellation cancellation{&revision, jobRevision};
                Delay(delayMs, cancellation);
                const bool zonedProxy = request->assets->sceneJson.contains("surfelGiZones") &&
                    request->assets->sceneJson.contains("surfelGiProxy");
                Offline::SurfelGiSettings settings;
                if (edgeBounded && zonedProxy)
                    settings.maxReceiverEdgeCm = 1.5 * (Lookup::RadiusCm - 2.0);
                auto scene = PrepareScene(*request, cancellation, settings, useAutomaticFeedback);
                if (zonedProxy)
                {
                    const auto receivers = std::count_if(scene.Samples().begin(), scene.Samples().end(),
                        [](const auto& sample) { return sample.receivesLookup; });
                    Log(world, jobRevision, "sampling", "receiverEdgeCm=" + std::to_string(settings.maxReceiverEdgeCm) +
                        " receivers=" + std::to_string(receivers) + " total=" + std::to_string(scene.Samples().size()));
                }
                const auto grid = Offline::SplitSurfelGiLookupGrid(scene,
                    ReadZonePlanes(request->assets->sceneJson));
                const bool authoredHybrid =
                    request->assets->sceneJson.value("surfelGiVisibility", std::string("exact")) == "hybrid";
                const auto payload = authoredHybrid && visibilityPayload == VisibilityPayload::Exact ?
                    VisibilityPayload::DirectionalClearance : visibilityPayload;
                const bool preferClearance = authoredHybrid && payload == VisibilityPayload::DirectionalClearance;
                if (preferClearance)
                    Log(world, jobRevision, "visibility", "default=hybrid");
                const auto initialView = MakePriorityView(request->snapshot.camera);
                const auto reserved = std::count_if(scene.Samples().begin(), scene.Samples().end(),
                    [](const auto& sample) { return sample.reservedReceiver; });
                const bool automatic = useAutomaticFeedback && zonedProxy;
                const bool incremental = (automatic || reserved != 0) && grid.zonePlanes && progressive == ProgressiveMode::Off &&
                    uploadScheduler == UploadScheduler::Ordered && !secondBounce &&
                    transportDiagnostic == Offline::SurfelGiTransport::Exact;
                if (progressive != ProgressiveMode::Off && grid.zonePlanes)
                {
                    BakeProgressive(scene, grid, initialView, world, cancellation,
                        payload, preferClearance, started);
                    continue;
                }
                const bool prioritizeUpload = grid.zonePlanes && uploadScheduler != UploadScheduler::Ordered;
                if (prioritizeUpload)
                {
                    std::lock_guard lock(mutex);
                    cancellation.Check();
                    readyGrid = grid;
                }
                const auto initialCamera = initialView.position;
                const auto first = grid.FirstBlock(initialCamera);
                const auto transport = grid.zonePlanes && request->assets->sceneJson.contains("surfelGiProxy") ?
                    transportDiagnostic : Offline::SurfelGiTransport::Exact;
                if (transport != Offline::SurfelGiTransport::Exact)
                    Log(world, jobRevision, "diagnostic", transport == Offline::SurfelGiTransport::IgnoreLinkOcclusion ?
                        "transport=links" : "transport=sun");
                Offline::SurfelGiReceiverCache secondBounceCache;
                Offline::SurfelGiReceiverCache incrementalCache;
                if (incremental)
                    incrementalCache.resize(scene.Samples().size());
                if (secondBounce && transport == Offline::SurfelGiTransport::Exact &&
                    grid.zonePlanes && request->assets->sceneJson.contains("surfelGiProxy"))
                {
                    const auto lighting = scene.BakeWithSecondBounce(cancellation);
                    secondBounceCache.assign(lighting.begin(), lighting.end());
                    Log(world, jobRevision, "diagnostic", "bounces=2");
                }
                std::array<bool, Lookup::MaxBlocks> scheduled{};
                for (uint32_t order = 0; order < grid.BlockCount(); ++order)
                {
                    if (order != 0)
                        Delay(secondDelayMs, cancellation);
                    uint32_t block = first ^ order;
                    if (grid.zonePlanes)
                    {
                        const auto view = ReadPriorityView(world, initialView).position;
                        double distance = std::numeric_limits<double>::infinity();
                        for (uint32_t candidate = 0; candidate < grid.BlockCount(); ++candidate)
                            if (!scheduled[candidate] && grid.BlockDistanceSquared(candidate, view) < distance)
                            {
                                block = candidate;
                                distance = grid.BlockDistanceSquared(candidate, view);
                            }
                        Log(world, jobRevision, "scheduled", "block=" + std::to_string(block) +
                            " cameraY=" + std::to_string(view.y) + " cameraZ=" + std::to_string(view.z));
                    }
                    scheduled[block] = true;
                    try
                    {
                        if (incremental)
                            BakeUncachedRows(scene, grid, block, incrementalCache, cancellation);
                        const auto* rows = incremental ? &incrementalCache :
                            secondBounceCache.empty() ? nullptr : &secondBounceCache;
                        auto baked = Offline::PackSurfelGiLookupBlock(
                            scene, grid, block, cancellation, payload, preferClearance, false,
                            rows, transport);
                        const auto bytes = baked.texels.size() * sizeof(Lookup::Texel);
                        auto result = std::make_unique<BakedResult>(BakedResult{
                            std::move(baked), world, jobRevision, block, started});
                        if (prioritizeUpload && uploadScheduler == UploadScheduler::Yield)
                            result->uploadGrid = grid;
                        Log(world, jobRevision, "baked", "block=" + std::to_string(block) +
                            " bytes=" + std::to_string(bytes) + VisibilityPayloadFields(payload));
                        Queue(order, std::move(result), cancellation);
                    }
                    catch (const std::exception& error)
                    {
                        cancellation.Check();
                        Log(world, jobRevision, "unavailable",
                            "block=" + std::to_string(block) + " " + error.what());
                    }
                }
                if (incremental && automatic)
                    RunGenerated(scene, grid, initialView, world, cancellation, payload, preferClearance, incrementalCache);
                else if (incremental)
                    RunIncremental(scene, grid, initialView, world, cancellation, payload, preferClearance,
                        incrementalCache);
            }
            catch (const std::exception& error)
            {
                if (revision.load(std::memory_order_relaxed) == jobRevision)
                    Log(world, jobRevision, "unavailable", error.what());
                else
                    Log(world, jobRevision, "superseded");
            }
        }
    }

    static void BakeUncachedRows(const Offline::SurfelGiScene& scene, const Offline::SurfelGiLookupGrid& grid,
                                uint32_t block, Offline::SurfelGiReceiverCache& cache,
                                Offline::SurfelGiBakeCancellation cancellation)
    {
        for (const auto index : Offline::SelectSurfelGiReceivers(scene, grid, block, false))
            if (!cache[index])
                cache[index] = scene.BakeReceiver(index, cancellation);
    }

    void RunGenerated(Offline::SurfelGiScene& scene, const Offline::SurfelGiLookupGrid& grid,
                      const PriorityView& initialView, uint64_t world,
                      Offline::SurfelGiBakeCancellation cancellation, VisibilityPayload payload,
                      bool preferClearance, Offline::SurfelGiReceiverCache& cache)
    {
        using ReceiverCell = std::array<int, 3>;
        std::map<ReceiverCell, std::vector<std::size_t>> receivers;
        const auto cellFor = [&](Offline::Vec3 position) -> ReceiverCell {
            const auto relative = (position - grid.origin) / Lookup::RadiusCm;
            return {static_cast<int>(std::floor(relative.x)), static_cast<int>(std::floor(relative.y)),
                static_cast<int>(std::floor(relative.z))};
        };
        for (std::size_t index = 0; index < scene.Samples().size(); ++index)
            if (const auto& sample = scene.Samples()[index]; sample.receivesLookup)
                receivers[cellFor(sample.positionCm)].push_back(index);
        {
            std::lock_guard lock(mutex);
            cancellation.Check();
            feedbackTargets = {world, cancellation.expected, {}};
        }
        struct GeneratedSlot
        {
            std::size_t index;
            uint32_t block;
            Clock::time_point lastVisible;
        };
        std::vector<GeneratedSlot> live;
        std::vector<std::size_t> freeSlots;
        live.reserve(kIncrementalLimit);
        uint32_t batch = 0;
        for (;;)
        {
            Delay(24, cancellation);
            const auto view = ReadPriorityView(world, initialView);
            const auto now = Clock::now();
            if (!view.viewProjection.allFinite())
                continue;
            for (auto& slot : live)
            {
                const auto point = scene.Samples()[slot.index].positionCm;
                const Eigen::Vector4f clip = view.viewProjection * Eigen::Vector4f(point.x, point.y, point.z, 1.0f);
                if (clip.w() > 0 && clip.z() >= 0 && clip.z() <= clip.w() &&
                    std::abs(clip.x()) <= 1.2f * clip.w() && std::abs(clip.y()) <= 1.2f * clip.w())
                    slot.lastVisible = now;
            }
            if (batch && incrementalPublished.load(std::memory_order_acquire) !=
                IncrementalBatchKey(cancellation.expected, batch))
                continue;
            std::vector<TileFeedbackReadback::Point> candidates;
            {
                std::lock_guard lock(mutex);
                cancellation.Check();
                if (feedbackResult.world == world && feedbackResult.revision == cancellation.expected)
                    candidates.swap(feedbackResult.points);
            }
            const auto started = Clock::now();
            std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
                return left[1][3] > right[1][3];
            });
            uint32_t owner = grid.BlockCount();
            std::size_t count = 0;
            std::size_t evicted = 0;
            for (const auto& [point, axis] : candidates)
            {
                cancellation.Check();
                const Offline::Vec3 position{point[0], point[1], point[2]};
                const Offline::Vec3 normal{axis[0], axis[1], axis[2]};
                const double magnitude = Offline::length(normal);
                if (!std::isfinite(magnitude) || magnitude < 0.5)
                    continue;
                const auto unit = normal / magnitude;
                const auto relative = (position - grid.origin) / Lookup::RadiusCm;
                const std::array<double, 3> coordinates{relative.x, relative.y, relative.z};
                std::array<std::size_t, 3> cell{};
                bool inside = true;
                for (std::size_t dim = 0; dim < cell.size(); ++dim)
                    if (!(coordinates[dim] >= 0 && coordinates[dim] < grid.dimensions[dim]))
                        inside = false;
                    else
                        cell[dim] = static_cast<std::size_t>(coordinates[dim]);
                if (!inside)
                    continue;
                const auto block = grid.BlockForCell(cell);
                if (owner != grid.BlockCount() && owner != block)
                    continue;
                bool overlapsNeighbor = false;
                for (uint32_t other = 0; other < grid.BlockCount(); ++other)
                    if (other != block && grid.BlockDistanceSquared(other, position) <=
                        (Lookup::RadiusCm + 1e-6) * (Lookup::RadiusCm + 1e-6))
                        overlapsNeighbor = true;
                if (overlapsNeighbor)
                    continue;
                const auto receiverCell = cellFor(position);
                bool duplicate = false;
                for (int offsetX = -1; offsetX <= 1 && !duplicate; ++offsetX)
                    for (int offsetY = -1; offsetY <= 1 && !duplicate; ++offsetY)
                        for (int offsetZ = -1; offsetZ <= 1 && !duplicate; ++offsetZ)
                        {
                            const auto found = receivers.find({receiverCell[0] + offsetX,
                                receiverCell[1] + offsetY, receiverCell[2] + offsetZ});
                            if (found == receivers.end())
                                continue;
                            duplicate = std::any_of(found->second.begin(), found->second.end(), [&](auto index) {
                                const auto& existing = scene.Samples()[index];
                                const auto delta = position - existing.positionCm;
                                return Offline::dot(delta, delta) <= 25.0 * 25.0 &&
                                    Offline::dot(unit, existing.normal) >= 0.95 &&
                                    std::abs(Offline::dot(delta, unit)) <= 0.5 &&
                                    std::abs(Offline::dot(delta, existing.normal)) <= 0.5;
                            });
                        }
                if (duplicate)
                    continue;
                if (live.size() == kIncrementalLimit)
                {
                    if (disableRecycling)
                        break;
                    auto victim = live.end();
                    double farthest = 250.0 * 250.0;
                    for (auto entry = live.begin(); entry != live.end(); ++entry)
                    {
                        if (now - entry->lastVisible < std::chrono::seconds(1) ||
                            (owner != grid.BlockCount() && entry->block != block))
                            continue;
                        const auto delta = scene.Samples()[entry->index].positionCm - view.position;
                        const auto distance = Offline::dot(delta, delta);
                        if (distance > 250.0 * 250.0 && (victim == live.end() ||
                            (entry->block == block && victim->block != block) ||
                            ((entry->block == block) == (victim->block == block) && distance > farthest)))
                        {
                            victim = entry;
                            farthest = distance;
                        }
                    }
                    if (victim == live.end())
                        continue;
                    const auto oldIndex = victim->index;
                    const auto oldBlock = victim->block;
                    const auto previousCell = receivers.find(cellFor(scene.Samples()[oldIndex].positionCm));
                    auto& indices = previousCell->second;
                    indices.erase(std::remove(indices.begin(), indices.end(), oldIndex), indices.end());
                    if (indices.empty())
                        receivers.erase(previousCell);
                    scene.RetireGeneratedReceiver(oldIndex);
                    cache[oldIndex].reset();
                    freeSlots.push_back(oldIndex);
                    live.erase(victim);
                    ++evicted;
                    if (oldBlock != block)
                    {
                        owner = oldBlock;
                        break;
                    }
                }
                std::size_t newIndex = scene.Samples().size();
                if (!freeSlots.empty())
                {
                    newIndex = freeSlots.back();
                    if (!scene.ReuseGeneratedReceiver(newIndex, position, unit))
                        throw std::logic_error("Invalid Surfel GI receiver slot reuse");
                    freeSlots.pop_back();
                }
                else
                {
                    if (!scene.AppendGeneratedReceiver(position, unit))
                        continue;
                    cache.emplace_back();
                }
                receivers[receiverCell].push_back(newIndex);
                cache[newIndex] = scene.BakeReceiver(newIndex, cancellation);
                live.push_back({newIndex, block, now});
                owner = block;
                if (++count == kIncrementalBatch)
                    break;
            }
            if (count || evicted)
                QueueIncremental(scene, grid, owner, cache, world, cancellation, payload, preferClearance,
                    started, ++batch, count, live.size(), " source=generated evicted=" + std::to_string(evicted));
        }
    }

    void QueueIncremental(const Offline::SurfelGiScene& scene, const Offline::SurfelGiLookupGrid& grid,
                          uint32_t owner, const Offline::SurfelGiReceiverCache& cache, uint64_t world,
                          Offline::SurfelGiBakeCancellation cancellation, VisibilityPayload payload,
                          bool preferClearance, Clock::time_point started, uint32_t batch, std::size_t count,
                          std::size_t admitted, const std::string& source = {})
    {
        auto replacement = Offline::PackSurfelGiLookupBlock(scene, grid, owner, cancellation,
            payload, preferClearance, false, &cache);
        auto result = std::make_unique<BakedResult>(BakedResult{
            std::move(replacement), world, cancellation.expected, owner, started});
        result->incrementalBatch = batch;
        Log(world, cancellation.expected, "incremental-baked", "batch=" + std::to_string(batch) +
            " block=" + std::to_string(owner) + " inserted=" + std::to_string(count) +
            " resident=" + std::to_string(admitted) +
            " bytes=" + std::to_string(result->basis.texels.size() * sizeof(Lookup::Texel)) + source);
        Queue(ready.size() - 1, std::move(result), cancellation);
    }

    void RunIncremental(Offline::SurfelGiScene& scene, const Offline::SurfelGiLookupGrid& grid,
                        const PriorityView& initialView, uint64_t world, Offline::SurfelGiBakeCancellation cancellation,
                        VisibilityPayload payload, bool preferClearance, Offline::SurfelGiReceiverCache& cache)
    {
        std::vector<std::pair<std::size_t, uint32_t>> reserve;
        for (std::size_t index = 0; index < scene.Samples().size(); ++index)
        {
            const auto& sample = scene.Samples()[index];
            if (!sample.reservedReceiver)
                continue;
            uint32_t owner = grid.BlockCount();
            for (uint32_t block = 0; block < grid.BlockCount(); ++block)
                if (grid.BlockDistanceSquared(block, sample.positionCm) <=
                    (Lookup::RadiusCm + 1e-6) * (Lookup::RadiusCm + 1e-6))
                {
                    if (owner != grid.BlockCount())
                    {
                        owner = grid.BlockCount();
                        break;
                    }
                    owner = block;
                }
            if (owner != grid.BlockCount())
                reserve.emplace_back(index, owner);
        }
        std::size_t admitted = 0;
        uint32_t batch = 0;
        while (!reserve.empty() && admitted < kIncrementalLimit)
        {
            Delay(24, cancellation);
            if (batch != 0 && incrementalPublished.load(std::memory_order_acquire) !=
                IncrementalBatchKey(cancellation.expected, batch))
                continue;
            const auto view = ReadPriorityView(world, initialView);
            const auto started = Clock::now();
            uint32_t owner = grid.BlockCount();
            std::size_t count = 0;
            std::vector<std::size_t> confirmed;
            if (useFeedback)
            {
                std::lock_guard lock(mutex);
                cancellation.Check();
                if (feedbackResult.world == world && feedbackResult.revision == cancellation.expected)
                    confirmed.swap(feedbackResult.indices);
                feedbackTargets = {world, cancellation.expected, {}};
                for (const auto& [index, block] : reserve)
                {
                    const auto& sample = scene.Samples()[index];
                    const auto position = sample.positionCm;
                    const auto relative = position - view.position;
                    const Eigen::Vector4f clip = view.viewProjection *
                        Eigen::Vector4f(position.x, position.y, position.z, 1.0f);
                    if (!clip.allFinite() || clip.w() <= 0 || std::abs(clip.x()) > clip.w() ||
                        std::abs(clip.y()) > clip.w() || clip.z() < 0 || clip.z() > clip.w() ||
                        Offline::dot(relative, relative) > 300.0 * 300.0 || Offline::dot(sample.normal, relative) >= 0)
                        continue;
                    feedbackTargets.samples.emplace_back(index, position);
                    if (feedbackTargets.samples.size() == (useTileFeedback ? kTileTargetLimit : kFeedbackLimit))
                        break;
                }
                if (confirmed.empty())
                    continue;
            }
            for (auto candidate = reserve.begin(); candidate != reserve.end() && count < kIncrementalBatch &&
                 admitted < kIncrementalLimit;)
            {
                cancellation.Check();
                const auto [index, block] = *candidate;
                if (useFeedback && std::find(confirmed.begin(), confirmed.end(), index) == confirmed.end())
                {
                    ++candidate;
                    continue;
                }
                const auto& sample = scene.Samples()[index];
                const auto position = sample.positionCm;
                const auto relative = position - view.position;
                const Eigen::Vector4f clip = view.viewProjection *
                    Eigen::Vector4f(position.x, position.y, position.z, 1.0f);
                if ((owner != grid.BlockCount() && owner != block) || !clip.allFinite() || clip.w() <= 0 ||
                    std::abs(clip.x()) > clip.w() || std::abs(clip.y()) > clip.w() ||
                    clip.z() < 0 || clip.z() > clip.w() || Offline::dot(relative, relative) > 300.0 * 300.0 ||
                    Offline::dot(sample.normal, relative) >= 0.0)
                {
                    ++candidate;
                    continue;
                }
                const bool duplicate = std::any_of(scene.Samples().begin(), scene.Samples().end(),
                    [&](const auto& existing) {
                        const auto delta = position - existing.positionCm;
                        return existing.receivesLookup && Offline::dot(delta, delta) <= 100.0 &&
                            Offline::dot(sample.normal, existing.normal) >= 0.98 &&
                            std::abs(Offline::dot(delta, sample.normal)) <= 0.1 &&
                            std::abs(Offline::dot(delta, existing.normal)) <= 0.1;
                    });
                candidate = reserve.erase(candidate);
                if (duplicate || !scene.ActivateReservedReceiver(index))
                    continue;
                owner = block;
                ++count;
                ++admitted;
            }
            if (count == 0)
                continue;
            BakeUncachedRows(scene, grid, owner, cache, cancellation);
            QueueIncremental(scene, grid, owner, cache, world, cancellation, payload, preferClearance,
                started, ++batch, count, admitted);
        }
        std::lock_guard lock(mutex);
        if (feedbackTargets.revision == cancellation.expected)
            feedbackTargets = {};
    }

    void BakeProgressive(const Offline::SurfelGiScene& scene, const Offline::SurfelGiLookupGrid& grid,
                         PriorityView initialView, uint64_t world, Offline::SurfelGiBakeCancellation cancellation,
                         VisibilityPayload payload, bool preferClearance, Clock::time_point started)
    {
        struct Work
        {
            std::vector<std::size_t> receivers;
            std::size_t next = 0;
            bool done = false;
        };
        {
            std::lock_guard lock(mutex);
            cancellation.Check();
            readyGrid = grid;
        }
        Offline::SurfelGiReceiverCache receiverCache(scene.Samples().size());
        std::size_t queued = 0;
        std::array<std::array<Work, Lookup::MaxBlocks>, 2> work;
        for (const bool coarse : {false, true})
            for (uint32_t block = 0; block < grid.BlockCount(); ++block)
                work[coarse][block].receivers = Offline::SelectSurfelGiReceivers(scene, grid, block, coarse);

        const bool visibleOnly = progressive == ProgressiveMode::Visible;
        uint32_t previous = Lookup::MaxBlocks;
        bool previousCoarse = false;
        uint32_t fullRemaining = grid.BlockCount();
        uint32_t coarseRemaining = grid.BlockCount();
        while (fullRemaining != 0)
        {
            cancellation.Check();
            const auto view = ReadPriorityView(world, initialView);
            const uint32_t focus = visibleOnly ? FocusedReceiverBlock(grid, view) : Lookup::MaxBlocks;
            const bool coarse = visibleOnly ?
                focus < grid.BlockCount() && !work[true][focus].done && !work[false][focus].done :
                coarseRemaining != 0;
            uint32_t block = visibleOnly && focus < grid.BlockCount() && !work[coarse][focus].done ?
                focus : Lookup::MaxBlocks;
            if (block == Lookup::MaxBlocks)
            {
                double best = std::numeric_limits<double>::infinity();
                for (uint32_t candidate = 0; candidate < grid.BlockCount(); ++candidate)
                    if (!work[coarse][candidate].done)
                    {
                        const double score = PriorityScore(grid, candidate, view);
                        if (score < best)
                        {
                            block = candidate;
                            best = score;
                        }
                    }
            }
            const std::string quality = coarse ? "coarse" : "full";
            auto& selected = work[coarse].at(block);
            if (block != previous || coarse != previousCoarse)
            {
                Log(world, cancellation.expected, "batch",
                    "block=" + std::to_string(block) + " quality=" + quality +
                    " cursor=" + std::to_string(selected.next) +
                    " cameraY=" + std::to_string(view.position.y) +
                    (visibleOnly ? " focus=" + std::to_string(focus) : ""));
                previous = block;
                previousCoarse = coarse;
            }
            if (selected.next != selected.receivers.size())
            {
                const auto end = std::min(selected.next + kReceiversPerBatch, selected.receivers.size());
                for (; selected.next < end; ++selected.next)
                {
                    auto& entry = receiverCache[selected.receivers[selected.next]];
                    if (!entry)
                        entry = scene.BakeReceiver(selected.receivers[selected.next], cancellation);
                }
                if (selected.next != selected.receivers.size())
                    Delay(batchDelayMs, cancellation);
                continue;
            }
            try
            {
                auto basis = Offline::PackSurfelGiLookupBlock(scene, grid, block, cancellation,
                    payload, preferClearance, coarse, &receiverCache);
                const auto bytes = basis.texels.size() * sizeof(Lookup::Texel);
                Log(world, cancellation.expected, "baked",
                    "block=" + std::to_string(block) + " bytes=" + std::to_string(bytes) +
                    VisibilityPayloadFields(payload) + " quality=" + quality +
                    " receivers=" + std::to_string(selected.receivers.size()));
                Queue(queued++, std::make_unique<BakedResult>(BakedResult{
                    std::move(basis), world, cancellation.expected, block, started, coarse}), cancellation);
            }
            catch (const std::exception& error)
            {
                cancellation.Check();
                Log(world, cancellation.expected, "unavailable",
                    "block=" + std::to_string(block) + " quality=" + quality + " " + error.what());
            }
            selected.done = true;
            --(coarse ? coarseRemaining : fullRemaining);
        }
    }

    void Queue(std::size_t slot, std::unique_ptr<BakedResult> result,
               Offline::SurfelGiBakeCancellation cancellation)
    {
        std::lock_guard lock(mutex);
        cancellation.Check();
        ready.at(slot) = std::move(result);
        readyRevision.store(cancellation.expected, std::memory_order_release);
    }

    void Delay(uint32_t milliseconds, Offline::SurfelGiBakeCancellation cancellation)
    {
        if (milliseconds != 0)
        {
            std::unique_lock lock(mutex);
            cv.wait_for(lock, std::chrono::milliseconds(milliseconds), [&] {
                return revision.load(std::memory_order_relaxed) != cancellation.expected;
            });
        }
        cancellation.Check();
    }

    std::unique_ptr<BakedResult> TryTakeReady(uint64_t activeRevision, uint64_t worldGeneration,
                                             const CameraSnapshot& camera,
                                             std::optional<uint32_t> requiredBlock = {})
    {
        if (readyRevision.load(std::memory_order_acquire) != activeRevision || activeRevision == 0)
            return {};
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock.owns_lock())
            return {};
        const bool scorePriority = readyGrid && camera.position.allFinite() && camera.forward.allFinite();
        const auto view = scorePriority ? MakePriorityView(camera) : PriorityView{};
        const bool visibleOnly = readyGrid && progressive == ProgressiveMode::Visible;
        const bool prioritizeFocus = visibleOnly || (progressive == ProgressiveMode::Off &&
            uploadScheduler != UploadScheduler::Ordered);
        const uint32_t focus = prioritizeFocus && scorePriority ?
            FocusedReceiverBlock(*readyGrid, view) : Lookup::MaxBlocks;
        std::array<std::unique_ptr<BakedResult>, Lookup::MaxBlocks> discarded;
        auto selected = ready.end();
        int bestTier = -1;
        double best = std::numeric_limits<double>::infinity();
        for (auto candidate = ready.begin(); candidate != ready.end(); ++candidate)
        {
            auto& result = *candidate;
            if (!result || result->revision != activeRevision || result->worldGeneration != worldGeneration)
                continue;
            if (requiredBlock && result->block != *requiredBlock)
                continue;
            if (visibleOnly && result->coarse && result->block != focus)
            {
                discarded[result->block] = std::move(result);
                continue;
            }
            if (!scorePriority)
            {
                selected = candidate;
                if (!visibleOnly)
                    break;
                continue;
            }
            const double score = PriorityScore(*readyGrid, result->block, view);
            const int tier = result->coarse ? 2 : result->block == focus ? 1 : 0;
            if (tier > bestTier || (tier == bestTier && score < best))
            {
                selected = candidate;
                bestTier = tier;
                best = score;
            }
        }
        auto result = selected == ready.end() ? nullptr : std::move(*selected);
        if (std::none_of(ready.begin(), ready.end(), [](const auto& entry) { return bool(entry); }))
            readyRevision.store(0, std::memory_order_release);
        lock.unlock();
        for (const auto& skipped : discarded)
            if (skipped)
                Log(worldGeneration, activeRevision, "coarse-skipped", "block=" + std::to_string(skipped->block));
        return result;
    }

    void UpdatePriority(uint64_t world, const CameraSnapshot& camera)
    {
        if (!trackPriority.load(std::memory_order_relaxed) ||
            !camera.position.allFinite() || !camera.forward.allFinite())
            return;
        std::unique_lock lock(priorityMutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            priorityWorld = world;
            priorityView = MakePriorityView(camera);
        }
    }

    PriorityView ReadPriorityView(uint64_t world, PriorityView fallback)
    {
        std::lock_guard lock(priorityMutex);
        return priorityWorld == world ? priorityView : fallback;
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<const SurfelGiBakeRequest> pending;
    std::array<std::unique_ptr<BakedResult>, Lookup::MaxBlocks * 2> ready;
    std::optional<Offline::SurfelGiLookupGrid> readyGrid;
    std::atomic<bool> trackPriority{false};
    std::mutex priorityMutex;
    uint64_t priorityWorld = 0;
    PriorityView priorityView{};
    std::atomic<uint64_t> revision{0};
    std::atomic<uint64_t> readyRevision{0};
    std::atomic<uint64_t> incrementalPublished{0};
    const bool disableRecycling = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_TEST_NO_RECYCLING");
        return value && std::strcmp(value, "1") == 0;
    }();
    ReceiverFeedback feedbackTargets;
    struct
    {
        uint64_t world = 0;
        uint64_t revision = 0;
        std::vector<std::size_t> indices;
        std::vector<TileFeedbackReadback::Point> points;
    } feedbackResult;
    std::unique_ptr<FeedbackReadback> feedbackReadback;
    std::unique_ptr<TileFeedbackReadback> tileReadback;
    uint64_t feedbackFrame = 0;
    const bool useAutomaticFeedback = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK");
        return value && std::strcmp(value, "auto") == 0;
    }();
    const bool useTileFeedback = useAutomaticFeedback || [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK");
        return value && std::strcmp(value, "tiles") == 0;
    }();
    const bool useFeedback = useTileFeedback || [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_INCREMENTAL_FEEDBACK");
        return value && std::strcmp(value, "1") == 0;
    }();
    const uint32_t incrementalHoldMs = BakeDelayMilliseconds("VULKANLEARN_SURFEL_TEST_INCREMENTAL_HOLD_MS");
    bool stopping = false;
    const uint32_t delayMs = BakeDelayMilliseconds("VULKANLEARN_SURFEL_TEST_DELAY_MS");
    const uint32_t secondDelayMs = BakeDelayMilliseconds("VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS");
    const uint32_t batchDelayMs = BakeDelayMilliseconds("VULKANLEARN_SURFEL_TEST_BATCH_DELAY_MS");
    const VisibilityPayload visibilityPayload = ReadVisibilityPayload();
    const ProgressiveMode progressive = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_PROGRESSIVE");
        if (value && std::strcmp(value, "1") == 0)
            return ProgressiveMode::Visible;
        if (value && std::strcmp(value, "all") == 0)
            return ProgressiveMode::All;
        return ProgressiveMode::Off;
    }();
    const bool rawTiming = std::getenv("VL_GPU_TIMING_RAW") != nullptr;
    const bool edgeBounded = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_TEST_EDGE_BOUNDED");
        return value && std::strcmp(value, "1") == 0;
    }();
    const bool secondBounce = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_TEST_SECOND_BOUNCE");
        return value && std::strcmp(value, "1") == 0;
    }();
    const Offline::SurfelGiTransport transportDiagnostic = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_TEST_TRANSPORT");
        if (value && std::strcmp(value, "links") == 0)
            return Offline::SurfelGiTransport::IgnoreLinkOcclusion;
        if (value && std::strcmp(value, "sun") == 0)
            return Offline::SurfelGiTransport::IgnoreSunOcclusion;
        return Offline::SurfelGiTransport::Exact;
    }();
    const UploadScheduler uploadScheduler = [] {
        const char* value = std::getenv("VULKANLEARN_SURFEL_UPLOAD_SCHEDULER");
        if (value && std::strcmp(value, "yield") == 0)
            return UploadScheduler::Yield;
        if (value && std::strcmp(value, "priority") == 0)
            return UploadScheduler::Priority;
        return UploadScheduler::Ordered;
    }();
    std::unique_ptr<UploadStaging> staging;
    std::unique_ptr<Upload> upload;
    std::unique_ptr<Upload> pausedUpload;
    std::thread worker;
};

std::shared_ptr<const SurfelGiBakeRequest> PrepareSurfelGiRequest(
    WorldSnapshot&& snapshot, std::shared_ptr<const OfflineWorldAssets> assets)
{
    if (!assets || !assets->sceneJson.value("surfelGi", false))
        return {};
    return std::make_shared<const SurfelGiBakeRequest>(SurfelGiBakeRequest{
        std::move(snapshot), std::move(assets)});
}

SurfelGiRuntime::SurfelGiRuntime() : impl(std::make_unique<Impl>()) {}
SurfelGiRuntime::~SurfelGiRuntime() = default;

void SurfelGiRuntime::Activate(std::shared_ptr<const SurfelGiBakeRequest> request) noexcept
{
    decltype(impl->ready) discarded;
    {
        std::lock_guard lock(impl->mutex);
        impl->revision.fetch_add(1, std::memory_order_relaxed);
        impl->trackPriority.store(request && request->assets->sceneJson.contains("surfelGiZones"),
            std::memory_order_relaxed);
        impl->pending.swap(request);
        impl->ready.swap(discarded);
        impl->readyGrid.reset();
        impl->readyRevision.store(0, std::memory_order_release);
        impl->incrementalPublished.store(0, std::memory_order_relaxed);
        impl->feedbackTargets = {};
        impl->feedbackResult = {};
    }
    impl->cv.notify_one();
}

uint32_t SurfelGiRuntime::RecordFrame(vk::CommandBuffer command, RendererBackendVulkan& backend,
                                    RendererResourceCache& cache, GpuPassTimer& timer,
                                    uint64_t worldGeneration, uint64_t completedEpoch,
                                    const CameraSnapshot& camera)
{
    impl->UpdatePriority(worldGeneration, camera);
    const auto activeRevision = impl->revision.load(std::memory_order_relaxed);
    if (auto* slot = impl->tileReadback.get(); slot && slot->lastSubmittedEpoch != 0 &&
        completedEpoch >= slot->lastSubmittedEpoch)
    {
        std::unique_lock lock(impl->mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            if (slot->targets.world == worldGeneration && slot->targets.revision == activeRevision &&
                activeRevision == impl->revision.load(std::memory_order_relaxed))
            {
                const auto* mapped = static_cast<const unsigned char*>(slot->buffer.buffersMapped.front());
                std::array<TileFeedbackReadback::Point, TileFeedbackReadback::Slots> points;
                std::memcpy(points.data(), mapped + TileFeedbackReadback::HeaderBytes, sizeof(points));
                impl->feedbackResult = {worldGeneration, activeRevision, {}};
                for (const auto& [index, target] : slot->targets.samples)
                    if (std::any_of(points.begin(), points.end(), [&](const auto& point) {
                            const auto& position = point[0];
                            const auto delta = Offline::Vec3{position[0], position[1], position[2]} - target;
                            return position[3] == 1 && Offline::dot(delta, delta) <= 32.0 * 32.0;
                        }))
                        impl->feedbackResult.indices.push_back(index);
                const auto emitted = std::count_if(points.begin(), points.end(),
                    [](const auto& point) { return point[0][3] == 1; });
                if (impl->useAutomaticFeedback)
                    std::copy_if(points.begin(), points.end(), std::back_inserter(impl->feedbackResult.points),
                        [](const auto& point) { return point[0][3] == 1; });
                if (!impl->feedbackResult.indices.empty())
                    Log(worldGeneration, activeRevision, "incremental-feedback",
                        "confirmed=" + std::to_string(impl->feedbackResult.indices.size()) +
                        " epoch=" + std::to_string(slot->lastSubmittedEpoch) +
                        " source=tiles emitted=" + std::to_string(emitted));
            }
            slot->lastSubmittedEpoch = 0;
            slot->targets.samples.clear();
            slot->bases = {};
        }
    }
    if (auto* slot = impl->feedbackReadback.get(); slot && slot->lastSubmittedEpoch != 0 &&
        completedEpoch >= slot->lastSubmittedEpoch && !slot->probes.samples.empty())
    {
        std::unique_lock lock(impl->mutex, std::try_to_lock);
        if (lock.owns_lock())
        {
            if (slot->probes.world == worldGeneration && slot->probes.revision == activeRevision &&
                activeRevision == impl->revision.load(std::memory_order_relaxed))
            {
                const auto* depths = static_cast<const float*>(slot->buffer.buffersMapped.front());
                impl->feedbackResult = {worldGeneration, activeRevision, {}};
                for (std::size_t index = 0; index < slot->probes.samples.size(); ++index)
                {
                    if (!(depths[index] >= 0 && depths[index] < 1))
                        continue;
                    const auto& ndc = slot->ndc[index];
                    const Eigen::Vector4f world = slot->inverseViewProjection *
                        Eigen::Vector4f(ndc.x(), ndc.y(), depths[index], 1);
                    if (world.allFinite() && world.w() != 0 &&
                        (world.head<3>() / world.w() - Eigen::Vector3f(slot->probes.samples[index].second.x,
                            slot->probes.samples[index].second.y, slot->probes.samples[index].second.z)).squaredNorm() <= 36)
                        impl->feedbackResult.indices.push_back(slot->probes.samples[index].first);
                }
                if (!impl->feedbackResult.indices.empty())
                    Log(worldGeneration, activeRevision, "incremental-feedback",
                        "confirmed=" + std::to_string(impl->feedbackResult.indices.size()) +
                        " epoch=" + std::to_string(slot->lastSubmittedEpoch));
            }
            slot->probes.samples.clear();
        }
    }
    auto& staging = impl->staging;
    if (staging && completedEpoch < staging->lastSubmittedEpoch)
        return 0;
    auto& upload = impl->upload;
    auto& paused = impl->pausedUpload;
    const auto discardObsolete = [&](auto& job) {
        if (job && (job->result.revision != activeRevision || job->result.worldGeneration != worldGeneration))
        {
            Log(job->result.worldGeneration, job->result.revision, "superseded-upload",
                "block=" + std::to_string(job->result.block));
            job.reset();
        }
    };
    discardObsolete(upload);
    discardObsolete(paused);
    if (upload)
    {
        if (upload->progress.Ready(completedEpoch))
        {
            try
            {
                cache.BindWorldTexture(kBasisResources.at(upload->result.block),
                    upload->texture);
                if (upload->result.incrementalBatch)
                    impl->incrementalPublished.store(IncrementalBatchKey(upload->result.revision,
                        upload->result.incrementalBatch), std::memory_order_release);
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now() - upload->result.started).count();
                Log(worldGeneration, activeRevision, upload->result.incrementalBatch ? "incremental-published" : "published",
                    "block=" + std::to_string(upload->result.block) +
                    " completedEpoch=" + std::to_string(completedEpoch) +
                    " elapsedMs=" + std::to_string(elapsed) +
                    (upload->result.incrementalBatch ? " batch=" + std::to_string(upload->result.incrementalBatch) :
                        upload->result.coarse ? " quality=coarse" : " quality=full"));
            }
            catch (const std::exception& error)
            {
                Log(worldGeneration, activeRevision, "unavailable", error.what());
            }
            upload.reset();
        }
    }
    const auto takeUpload = [&](std::optional<uint32_t> target = {}) -> std::unique_ptr<Upload> {
        auto ready = impl->TryTakeReady(activeRevision, worldGeneration, camera, target);
        if (!ready)
            return {};
        try
        {
            if (!staging)
            {
                auto slot = std::make_unique<UploadStaging>(backend);
                backend.CreateBufferSet(slot->buffer, SurfelGiUploadProgress::BytesPerFrame,
                    vk::BufferUsageFlagBits::eTransferSrc,
                    vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
                    "Surfel GI upload staging");
                staging = std::move(slot);
            }
            return AllocateUpload(backend, std::move(*ready));
        }
        catch (const std::exception& error)
        {
            Log(worldGeneration, activeRevision, "unavailable", error.what());
            return {};
        }
    };
    const auto* current = upload ? upload.get() : paused.get();
    const uint32_t focus = current && current->result.uploadGrid &&
        camera.position.allFinite() && camera.forward.allFinite() ?
        FocusedReceiverBlock(*current->result.uploadGrid, MakePriorityView(camera)) : Lookup::MaxBlocks;
    if (upload && focus < Lookup::MaxBlocks && upload->result.block != focus)
    {
        const auto previousBlock = upload->result.block;
        const auto previousRows = upload->progress.submittedRows;
        if (paused && paused->result.block == focus)
            upload.swap(paused);
        else if (!paused)
        {
            if (auto focused = takeUpload(focus))
            {
                paused = std::move(upload);
                upload = std::move(focused);
            }
        }
        if (upload->result.block != previousBlock)
            Log(worldGeneration, activeRevision, "upload-yield", "block=" + std::to_string(previousBlock) +
                " to=" + std::to_string(focus) + " savedRows=" + std::to_string(previousRows));
    }
    if (!upload)
    {
        if (paused && focus < Lookup::MaxBlocks && paused->result.block != focus)
            upload = takeUpload(focus);
        if (!upload)
            upload = paused ? std::move(paused) : takeUpload();
        if (!upload)
        {
            staging.reset();
            return 0;
        }
    }

    if (upload->result.incrementalBatch && upload->progress.submittedRows != 0 && impl->incrementalHoldMs &&
        Clock::now() - upload->firstSliceAt < std::chrono::milliseconds(impl->incrementalHoldMs))
        return 0;
    const uint32_t rows = upload->progress.NextRows(completedEpoch, kRowBytes);
    if (rows == 0)
        return 0;
    const uint32_t firstRow = upload->progress.submittedRows;
    const uint32_t endRow = firstRow + rows;
    std::memcpy(staging->buffer.buffersMapped.front(),
        upload->result.basis.texels.data() + static_cast<std::size_t>(firstRow) * Lookup::Width,
        rows * kRowBytes);
    const auto image = upload->texture->getImage();
    const auto format = upload->texture->GetFormat();
    const bool timed = timer.BeginPass(command, "surfelGiUpload");
    if (firstRow == 0)
        backend.RecordTransitionImageLayout(command, image, 1, format, vk::ImageLayout::eUndefined,
            vk::ImageLayout::eTransferDstOptimal);

    vk::BufferImageCopy region{};
    region.imageSubresource = vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1);
    region.imageOffset = vk::Offset3D(0, static_cast<int32_t>(firstRow), 0);
    region.imageExtent = vk::Extent3D(Lookup::Width, rows, 1);
    command.copyBufferToImage(staging->buffer.buffers.front(), image, vk::ImageLayout::eTransferDstOptimal, region);

    if (endRow == upload->progress.totalRows)
        backend.RecordTransitionImageLayout(command, image, 1, format, vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal);
    timer.EndPass(command, timed);
    return rows;
}

void SurfelGiRuntime::ConfirmUpload(uint32_t rows, uint64_t submittedEpoch) noexcept
{
    if (rows == 0 || !impl->upload)
        return;
    auto& upload = *impl->upload;
    impl->staging->lastSubmittedEpoch = submittedEpoch;
    const auto firstRow = upload.progress.submittedRows;
    upload.progress.Confirm(rows, submittedEpoch);
    if (firstRow == 0)
        upload.firstSliceAt = Clock::now();
    if (impl->progressive == ProgressiveMode::Off && !impl->rawTiming &&
        impl->uploadScheduler == UploadScheduler::Ordered && impl->delayMs == 0 && impl->secondDelayMs == 0 &&
        impl->visibilityPayload == VisibilityPayload::Exact)
        return;
    try
    {
        Log(upload.result.worldGeneration, upload.result.revision, "upload",
            "block=" + std::to_string(upload.result.block) +
            " bytes=" + std::to_string(rows * kRowBytes) + " epoch=" + std::to_string(submittedEpoch) +
            (upload.result.coarse ? " quality=coarse" : " quality=full") +
            " firstRow=" + std::to_string(firstRow));
    }
    catch (...) {}
}

bool SurfelGiRuntime::RecordReceiverFeedback(vk::CommandBuffer command, RendererBackendVulkan& backend,
    const RenderResource& depth, uint64_t worldGeneration, const CameraSnapshot& camera)
{
    if (!impl->useFeedback || impl->useTileFeedback ||
        depth.format != vk::Format::eD32Sfloat || depth.width == 0 || depth.height == 0)
        return false;
    const auto frame = ++impl->feedbackFrame;
    if (frame % kFeedbackInterval != 0)
        return false;
    auto& slot = impl->feedbackReadback;
    if (slot && slot->lastSubmittedEpoch != 0 && !slot->probes.samples.empty())
        return false;

    ReceiverFeedback targets;
    {
        std::unique_lock lock(impl->mutex, std::try_to_lock);
        if (!lock.owns_lock() || impl->feedbackTargets.world != worldGeneration ||
            impl->feedbackTargets.samples.empty())
            return false;
        targets = impl->feedbackTargets;
    }
    if (!slot)
    {
        auto buffer = std::make_unique<FeedbackReadback>(backend);
        backend.CreateBufferSet(buffer->buffer, kFeedbackLimit * sizeof(float),
            vk::BufferUsageFlagBits::eTransferDst,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
            "Surfel GI receiver feedback");
        slot = std::move(buffer);
    }

    slot->lastSubmittedEpoch = 0;
    slot->probes = {targets.world, targets.revision, {}};
    slot->inverseViewProjection = camera.viewProjection.inverse();
    if (!slot->inverseViewProjection.allFinite())
        return false;
    std::array<vk::BufferImageCopy, kFeedbackLimit> regions{};
    for (const auto& [index, point] : targets.samples)
    {
        const Eigen::Vector4f clip = camera.viewProjection * Eigen::Vector4f(point.x, point.y, point.z, 1);
        if (!clip.allFinite() || clip.w() <= 0 || std::abs(clip.x()) >= clip.w() ||
            std::abs(clip.y()) >= clip.w() || clip.z() < 0 || clip.z() > clip.w())
            continue;
        const auto column = static_cast<int>((clip.x() / clip.w() + 1.0f) * 0.5f * depth.width);
        const auto row = static_cast<int>((clip.y() / clip.w() + 1.0f) * 0.5f * depth.height);
        if (column < 0 || row < 0 || column >= static_cast<int>(depth.width) || row >= static_cast<int>(depth.height))
            continue;
        const auto offset = slot->probes.samples.size();
        slot->probes.samples.emplace_back(index, point);
        slot->ndc[offset] = {2.0f * (column + 0.5f) / depth.width - 1.0f,
            2.0f * (row + 0.5f) / depth.height - 1.0f, 0};
        regions[offset].setBufferOffset(offset * sizeof(float))
            .setImageSubresource({vk::ImageAspectFlagBits::eDepth, 0, 0, 1})
            .setImageOffset({column, row, 0}).setImageExtent({1, 1, 1});
    }
    const auto count = static_cast<uint32_t>(slot->probes.samples.size());
    if (count == 0)
        return false;
    const auto buffer = slot->buffer.buffers.front();
    const auto imageRange = vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1);
    const auto readLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal;
    const auto copyLayout = vk::ImageLayout::eTransferSrcOptimal;
    const vk::ImageMemoryBarrier toCopy(vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        vk::AccessFlagBits::eTransferRead, readLayout, copyLayout,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, depth.image, imageRange);
    command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
        {}, {}, {}, toCopy);
    command.copyImageToBuffer(depth.image, copyLayout, buffer, count, regions.data());
    const vk::ImageMemoryBarrier toRead(vk::AccessFlagBits::eTransferRead, vk::AccessFlagBits::eShaderRead,
        copyLayout, readLayout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, depth.image, imageRange);
    const vk::BufferMemoryBarrier toHost(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eHostRead,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0, count * sizeof(float));
    command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eHost, {}, {}, toHost, toRead);
    return true;
}

void SurfelGiRuntime::ConfirmReceiverFeedback(uint64_t submittedEpoch) noexcept
{
    if (impl->useTileFeedback)
        impl->tileReadback->lastSubmittedEpoch = submittedEpoch;
    else
        impl->feedbackReadback->lastSubmittedEpoch = submittedEpoch;
}

bool SurfelGiRuntime::UsesTileFeedback() const noexcept
{
    return impl->useTileFeedback;
}

bool SurfelGiRuntime::RecordTileFeedback(vk::CommandBuffer command, RendererBackendVulkan& backend,
    PipelineFactory& factory, const RenderResource& depth, const RenderResource& material,
    const RenderResource& normal, const RenderResource& velocity,
    uint64_t worldGeneration, const CameraSnapshot& camera)
{
    if (!UsesTileFeedback() || depth.format != vk::Format::eD32Sfloat ||
        depth.width != material.width || depth.height != material.height ||
        depth.width != normal.width || depth.height != normal.height ||
        depth.width != velocity.width || depth.height != velocity.height || !depth.width || !depth.height ||
        ++impl->feedbackFrame % kFeedbackInterval != 0)
        return false;
    auto& slot = impl->tileReadback;
    if (slot && slot->lastSubmittedEpoch != 0)
        return false;
    ReceiverFeedback targets;
    {
        std::unique_lock lock(impl->mutex, std::try_to_lock);
        if (!lock.owns_lock() || impl->feedbackTargets.world != worldGeneration ||
            (!impl->useAutomaticFeedback && impl->feedbackTargets.samples.empty()))
            return false;
        targets = impl->feedbackTargets;
    }
    auto& cache = RendererResourceCache::GetInstance();
    std::array<std::shared_ptr<Texture>, Lookup::MaxBlocks> bases;
    for (std::size_t index = 0; index < bases.size(); ++index)
        if (!(bases[index] = cache.GetWorldTexture(kBasisResources[index])))
            return false;

    const Eigen::Matrix4f inverse = camera.viewProjection.inverse();
    if (!inverse.allFinite())
        return false;
    const Eigen::Vector2i tileExtent((depth.width + 15) / 16, (depth.height + 15) / 16);
    Eigen::Vector2i low = tileExtent;
    Eigen::Vector2i high = Eigen::Vector2i::Constant(-1);
    for (const auto& target : targets.samples)
    {
        const auto point = target.second;
        const Eigen::Vector4f clip = camera.viewProjection * Eigen::Vector4f(point.x, point.y, point.z, 1);
        if (!clip.allFinite() || clip.w() <= 0 || std::abs(clip.x()) >= clip.w() || std::abs(clip.y()) >= clip.w())
            continue;
        const Eigen::Vector2i tile(static_cast<int>((clip.x() / clip.w() + 1) * 0.5f * depth.width) / 16,
            static_cast<int>((clip.y() / clip.w() + 1) * 0.5f * depth.height) / 16);
        low = low.cwiseMin(tile);
        high = high.cwiseMax(tile);
    }
    if (impl->useAutomaticFeedback)
    {
        low.setZero();
        high = tileExtent - Eigen::Vector2i::Ones();
    }
    else if ((high.array() < low.array()).any())
        return false;

    if (!slot)
    {
        auto created = std::make_unique<TileFeedbackReadback>(backend);
        created->pipeline = factory.CreateComputePipelineCandidate("pass/surfelTileFeedback");
        backend.CreateBufferSet(created->buffer, TileFeedbackReadback::Bytes, vk::BufferUsageFlagBits::eStorageBuffer,
            vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
            "Surfel GI tile feedback");
        const std::array sizes{vk::DescriptorPoolSize(vk::DescriptorType::eCombinedImageSampler, 8),
            vk::DescriptorPoolSize(vk::DescriptorType::eStorageBuffer, 1)};
        vk::DescriptorPoolCreateInfo poolInfo;
        poolInfo.setMaxSets(1).setPoolSizes(sizes);
        created->pool = backend.CreateDescriptorPool(poolInfo, "Surfel GI tile feedback");
        vk::DescriptorSetAllocateInfo allocate;
        const auto layout = created->pipeline->GetDescriptorSetLayouts().at(0);
        allocate.setDescriptorPool(created->pool).setSetLayouts(layout);
        std::vector<vk::DescriptorSet> sets(1);
        backend.AllocateDescriptorSets(allocate, sets);
        created->set = sets.front();
        slot = std::move(created);
    }

    low = (low.array() - 1).max(0);
    high = (high.array() + 1).min(tileExtent.array() - 1);
    const std::array<int32_t, 4> rect{low.x(), low.y(), high.x() - low.x() + 1, high.y() - low.y() + 1};
    auto* mapped = static_cast<unsigned char*>(slot->buffer.buffersMapped.front());
    std::memcpy(mapped, inverse.data(), 16 * sizeof(float));
    std::memcpy(mapped + 16 * sizeof(float), rect.data(), sizeof(rect));
    const std::array<int32_t, 4> sampling{impl->useAutomaticFeedback ?
        static_cast<int32_t>((impl->feedbackFrame / kFeedbackInterval) % 16) : -1, 0, 0, 0};
    std::memcpy(mapped + 16 * sizeof(float) + sizeof(rect), sampling.data(), sizeof(sampling));
    const std::array<float, 4> cameraPosition{camera.position.x(), camera.position.y(), camera.position.z(), 0.0f};
    std::memcpy(mapped + 16 * sizeof(float) + sizeof(rect) + sizeof(sampling),
        cameraPosition.data(), sizeof(cameraPosition));
    slot->targets = std::move(targets);
    slot->bases = std::move(bases);
    std::array<vk::DescriptorImageInfo, 6> images{
        vk::DescriptorImageInfo(depth.sampler, depth.GetShaderDescriptorView(), vk::ImageLayout::eDepthStencilReadOnlyOptimal),
        vk::DescriptorImageInfo(material.sampler, material.GetShaderDescriptorView(), vk::ImageLayout::eShaderReadOnlyOptimal)};
    for (std::size_t index = 0; index < slot->bases.size(); ++index)
        images[index + 2] = {slot->bases[index]->getSampler(), slot->bases[index]->getImageView(),
            vk::ImageLayout::eShaderReadOnlyOptimal};
    std::vector<vk::WriteDescriptorSet> writes;
    writes.reserve(9);
    for (uint32_t index = 0; index < images.size(); ++index)
        writes.emplace_back(slot->set, index, 0, 1, vk::DescriptorType::eCombinedImageSampler, &images[index]);
    const vk::DescriptorBufferInfo buffer(slot->buffer.buffers.front(), 0, TileFeedbackReadback::Bytes);
    writes.emplace_back(slot->set, 6, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &buffer);
    const vk::DescriptorImageInfo normalImage(normal.sampler, normal.GetShaderDescriptorView(),
        vk::ImageLayout::eShaderReadOnlyOptimal);
    writes.emplace_back(slot->set, 7, 0, 1, vk::DescriptorType::eCombinedImageSampler, &normalImage);
    const vk::DescriptorImageInfo velocityImage(velocity.sampler, velocity.GetShaderDescriptorView(),
        vk::ImageLayout::eShaderReadOnlyOptimal);
    writes.emplace_back(slot->set, 8, 0, 1, vk::DescriptorType::eCombinedImageSampler, &velocityImage);
    backend.UpdateDescriptorSets(writes);

    const vk::MemoryBarrier toCompute(vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostWrite,
        vk::AccessFlagBits::eShaderRead);
    command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost,
        vk::PipelineStageFlagBits::eComputeShader, {}, toCompute, {}, {});
    slot->pipeline->Bind(command);
    command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, slot->pipeline->GetPipelineLayout(),
        0, slot->set, {});
    slot->pipeline->Dispatch(command, 4, 2, 1);
    const vk::BufferMemoryBarrier toHost(vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eHostRead,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer.buffer, 0, buffer.range);
    command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eHost,
        {}, {}, toHost, {});
    return true;
}

} // namespace VL
