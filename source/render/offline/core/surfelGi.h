#pragma once

#include "core/renderer.h"

#include <map>

namespace VL::Offline
{

struct SurfelGiBakeCancellation
{
    const std::atomic<uint64_t>* revision = nullptr;
    uint64_t expected = 0;

    void Check() const;
};

struct SurfelGiSettings
{
    double spacingCm = 25.0;
    double transferRadiusCm = 400.0;
    std::size_t maxSurfels = 4096;
    std::size_t maxNeighbors = 96;
    double maxReceiverEdgeCm = 0.0;
};

enum class SurfelGiRole { Receiver, Source, Occluder, ReservedReceiver };
enum class SurfelGiTransport { Exact, IgnoreLinkOcclusion, IgnoreSunOcclusion };

struct SurfelGiSample
{
    Vec3 positionCm;
    Vec3 normal;
    Vec3 reflectance;
    double areaCm2 = 0.0;
    double visibleLightCosine = 0.0;
    std::size_t instanceIndex = 0;
    Vec3 emissiveRadiance;
    bool receivesLookup = true;
    bool reservedReceiver = false;
    bool generatedReceiver = false;
};

struct SurfelGiLink
{
    std::size_t emitter = 0;
    double weight = 0.0;
};

struct SurfelGiLighting
{
    std::vector<Vec3> directRadiance;
    std::vector<Vec3> indirectIrradiance;
    std::vector<Vec3> emissiveIrradiance;
};

struct SurfelGiReceiverLighting
{
    Vec3 directionalBasis;
    Vec3 emissiveIrradiance;
};

struct SurfelGiDepthMoments
{
    static constexpr std::size_t Side = 4;
    std::array<std::array<float, 2>, Side * Side> bins{};
};

class SurfelGiScene
{
public:
    const std::vector<SurfelGiSample>& Samples() const { return samples; }
    const std::vector<Triangle>& Occluders() const { return geometry.triangles; }
    Vec3 DirectionToLight() const { return directionToLight; }
    bool ActivateReservedReceiver(std::size_t index);
    bool AppendGeneratedReceiver(Vec3 position, Vec3 normal);
    bool RetireGeneratedReceiver(std::size_t index);
    bool ReuseGeneratedReceiver(std::size_t index, Vec3 position, Vec3 normal);
    SurfelGiReceiverLighting BakeReceiver(std::size_t index,
                                          SurfelGiBakeCancellation cancellation,
                                          SurfelGiTransport transport = SurfelGiTransport::Exact) const;
    std::vector<SurfelGiReceiverLighting> BakeWithSecondBounce(
        SurfelGiBakeCancellation cancellation = {}) const;
    SurfelGiDepthMoments BakeReceiverDepth(std::size_t index, double extentCm,
                                          SurfelGiBakeCancellation cancellation) const;

private:
    friend SurfelGiScene PrepareSurfelGiScene(const std::vector<MeshInstance>&, Vec3,
                                              const SurfelGiSettings&, const std::vector<Vec3>&,
                                              SurfelGiBakeCancellation,
                                              const std::vector<SurfelGiRole>&);
    friend class SurfelGiCache;
    void AppendReceiverLinks(std::size_t index, std::vector<SurfelGiLink>& links,
                             std::vector<SurfelGiLink>& scratch,
                             SurfelGiBakeCancellation cancellation,
                             bool ignoreOcclusion = false) const;

    SurfelGiSettings settings;
    Vec3 directionToLight;
    Mesh geometry;
    std::vector<SurfelGiSample> samples;
    std::map<std::array<double, 3>, std::vector<std::size_t>> cells;
};

SurfelGiScene PrepareSurfelGiScene(const std::vector<MeshInstance>& instances, Vec3 toLight,
                                   const SurfelGiSettings& settings = {},
                                   const std::vector<Vec3>& emissiveRadianceByInstance = {},
                                   SurfelGiBakeCancellation cancellation = {},
                                   const std::vector<SurfelGiRole>& roles = {});

class SurfelGiCache
{
public:
    const std::vector<SurfelGiSample>& Samples() const { return samples; }
    const std::vector<Triangle>& Occluders() const { return occluders; }
    const std::vector<SurfelGiLink>& Links() const { return links; }
    const std::vector<std::size_t>& RowOffsets() const { return rowOffsets; }
    Vec3 DirectionToLight() const { return directionToLight; }
    SurfelGiLighting Relight(Vec3 directionalIrradiance) const;

private:
    friend SurfelGiCache BakeSurfelGi(const std::vector<MeshInstance>&, Vec3,
                                     const SurfelGiSettings&, const std::vector<Vec3>&,
                                     SurfelGiBakeCancellation);
    explicit SurfelGiCache(SurfelGiScene scene, SurfelGiBakeCancellation cancellation);

    Vec3 directionToLight;
    std::vector<SurfelGiSample> samples;
    std::vector<Triangle> occluders;
    std::vector<SurfelGiLink> links;
    std::vector<std::size_t> rowOffsets{0};
};

SurfelGiCache BakeSurfelGi(const std::vector<MeshInstance>& instances, Vec3 toLight,
                          const SurfelGiSettings& settings = {},
                          const std::vector<Vec3>& emissiveRadianceByInstance = {},
                          SurfelGiBakeCancellation cancellation = {});

} // namespace VL::Offline
