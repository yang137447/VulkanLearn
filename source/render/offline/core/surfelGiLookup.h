#pragma once

#include "core/surfelGi.h"

#include <optional>

namespace VL::Offline
{

enum class SurfelGiVisibilityPayload { Exact, DepthMoments, DirectionalClearance };

struct SurfelGiLookup
{
    using Texel = std::array<float, 4>;
    static constexpr uint32_t Width = 256;
    static constexpr float Signature = 31418.0f;
    static constexpr float ZonedSignature = 31419.0f;
    static constexpr float RadiusCm = 38.0f;
    static constexpr std::size_t HeaderSize = 4;
    static constexpr std::size_t ZonedHeaderSize = 5;
    static constexpr uint32_t MaxBlocks = 4;
    static constexpr std::size_t SampleStride = 4;
    static constexpr std::size_t MaxOccluders = 96;
    static constexpr std::size_t DepthMomentTexels = SurfelGiDepthMoments::Side * SurfelGiDepthMoments::Side / 2;

    std::vector<Texel> texels;
};

struct SurfelGiZonePlanes
{
    double leftEndZCm = 0;
    double rightBeginZCm = 0;
    double upperBeginYCm = 0;
};

struct SurfelGiCellBlock
{
    std::array<std::size_t, 3> first{};
    std::array<std::size_t, 3> end{};
};

struct SurfelGiLookupGrid
{
    Vec3 origin;
    std::array<std::size_t, 3> dimensions{};
    std::size_t axis = 0;
    std::size_t split = 0;
    std::optional<std::array<std::size_t, 3>> zonePlanes;

    uint32_t BlockCount() const { return zonePlanes ? SurfelGiLookup::MaxBlocks : split ? 2 : 1; }
    SurfelGiCellBlock Block(uint32_t index) const;
    uint32_t BlockForCell(const std::array<std::size_t, 3>& cell) const;
    double BlockDistanceSquared(uint32_t index, Vec3 position) const;
    uint32_t FirstBlock(Vec3 cameraPosition) const;
};

SurfelGiLookupGrid SplitSurfelGiLookupGrid(const SurfelGiScene& scene,
                                           std::optional<SurfelGiZonePlanes> zones = {});
using SurfelGiReceiverCache = std::vector<std::optional<SurfelGiReceiverLighting>>;

std::vector<std::size_t> SelectSurfelGiReceivers(const SurfelGiScene& scene,
    const SurfelGiLookupGrid& grid, uint32_t block, bool coarse);
SurfelGiLookup PackSurfelGiLookupBlock(const SurfelGiScene& scene, const SurfelGiLookupGrid& grid,
                                      uint32_t block, SurfelGiBakeCancellation cancellation = {},
                                      SurfelGiVisibilityPayload payload = SurfelGiVisibilityPayload::Exact,
                                      bool preferClearance = false, bool coarse = false,
                                      const SurfelGiReceiverCache* receiverCache = nullptr,
                                      SurfelGiTransport transport = SurfelGiTransport::Exact);

SurfelGiLookup PackSurfelGiLookup(const SurfelGiCache& cache,
                                 SurfelGiBakeCancellation cancellation = {});

} // namespace VL::Offline
