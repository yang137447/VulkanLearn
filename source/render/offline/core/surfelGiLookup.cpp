#include "core/surfelGiLookup.h"

#include <stdexcept>

namespace VL::Offline
{
namespace
{
constexpr std::size_t kMaxCells = 8192;
constexpr std::size_t kMaxCandidates = 128;
constexpr std::size_t kMaxOccluders = SurfelGiLookup::MaxOccluders;
constexpr std::size_t kMaxTexels = 256 * 2048;
constexpr double kRadius = SurfelGiLookup::RadiusCm;

SurfelGiLookup::Texel Pack(Vec3 vector, float scalar = 0)
{
    return {static_cast<float>(vector.x), static_cast<float>(vector.y),
            static_cast<float>(vector.z), scalar};
}

bool BoxOverlaps(const Bounds& bounds, Vec3 low, Vec3 high)
{
    return bounds.low.x <= high.x && bounds.high.x >= low.x &&
           bounds.low.y <= high.y && bounds.high.y >= low.y &&
           bounds.low.z <= high.z && bounds.high.z >= low.z;
}

double DistanceSquared(Vec3 point, Vec3 minimum, Vec3 maximum)
{
    const Vec3 clamped{std::clamp(point.x, minimum.x, maximum.x),
                       std::clamp(point.y, minimum.y, maximum.y),
                       std::clamp(point.z, minimum.z, maximum.z)};
    return dot(point - clamped, point - clamped);
}

std::size_t AxisCellCount(double low, double high)
{
    const double count = std::floor((high - low) / kRadius) + 1.0;
    if (!std::isfinite(count) || count < 1 || count > kMaxCells)
        throw std::length_error("Surfel GI lookup extent exceeds the probe budget");
    return static_cast<std::size_t>(count);
}
SurfelGiLookupGrid MakeGrid(const std::vector<Triangle>& occluders, bool split)
{
    if (occluders.empty() || occluders.size() > kMaxOccluders)
        throw std::length_error("Surfel GI requires a nonempty probe with at most 96 triangles");

    Bounds surfaceBounds;
    for (const auto& triangle : occluders)
        expand(surfaceBounds, triangleBounds(triangle));
    const Vec3 margin{0.5, 0.5, 0.5};
    const Vec3 origin = surfaceBounds.low - margin;
    const Vec3 end = surfaceBounds.high + margin;
    SurfelGiLookupGrid grid;
    grid.origin = origin;
    grid.dimensions = {AxisCellCount(origin.x, end.x), AxisCellCount(origin.y, end.y),
                       AxisCellCount(origin.z, end.z)};
    if (grid.dimensions[0] * grid.dimensions[1] > kMaxCells / grid.dimensions[2])
        throw std::length_error("Surfel GI lookup cell budget exceeded");
    grid.axis = static_cast<std::size_t>(std::max_element(grid.dimensions.begin(),
        grid.dimensions.end()) - grid.dimensions.begin());
    grid.split = split ? grid.dimensions[grid.axis] / 2 : 0;
    return grid;
}

Vec3 CellPosition(const SurfelGiLookupGrid& grid, const std::array<std::size_t, 3>& indices)
{
    return grid.origin + Vec3{indices[0] * kRadius, indices[1] * kRadius, indices[2] * kRadius};
}

bool IsBlockReceiver(const SurfelGiSample& sample, std::size_t index, Vec3 low, Vec3 high, bool coarse)
{
    constexpr double halo = kRadius + 1e-6;
    return sample.receivesLookup && (!coarse || index % 2 == 0) &&
        DistanceSquared(sample.positionCm, low, high) <= halo * halo;
}

std::size_t SnapZonePlane(double position, double origin, std::size_t cells)
{
    const double boundary = std::round((position - origin) / kRadius);
    if (!std::isfinite(boundary) || boundary < 1 || boundary >= cells)
        throw std::invalid_argument("Surfel GI zone plane must leave cells on both sides");
    return static_cast<std::size_t>(boundary);
}

bool SupportsDirectionalClearance(const std::vector<Triangle>& triangles)
{
    return std::all_of(triangles.begin(), triangles.end(), [](const Triangle& triangle) {
        return std::all_of(triangle.vertices.begin(), triangle.vertices.end(), [](Vec3 vertex) {
            return std::max({std::abs(vertex.x), std::abs(vertex.y), std::abs(vertex.z)}) <= 10000.0;
        });
    });
}

SurfelGiLookup::Texel PackDirectionalClearance(const SurfelGiSample& sample,
                                               const std::vector<Triangle>& triangles)
{
    constexpr double sampleOffset = 0.15;
    constexpr double planeTolerance = 0.10;
    constexpr double floatPadding = 0.02;
    constexpr double intersectionPadding = 4e-5;
    constexpr float radiusSquared = SurfelGiLookup::RadiusCm * SurfelGiLookup::RadiusCm;
    SurfelGiLookup::Texel clearance{radiusSquared, radiusSquared, radiusSquared, radiusSquared};
    const Vec3 normal{static_cast<float>(sample.normal.x), static_cast<float>(sample.normal.y),
                      static_cast<float>(sample.normal.z)};
    const Vec3 reference = std::abs(normal.y) < 0.99f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    const Vec3 tangent = normalize(cross(reference, normal));
    const Vec3 bitangent = normalize(cross(normal, tangent));
    const std::array<Vec3, 3> axes{tangent, bitangent, normal};
    const std::array<bool, 4> positiveTangent{true, false, false, true};
    const std::array<bool, 4> positiveBitangent{true, true, false, false};
    for (const auto& triangle : triangles)
    {
        std::array<double, 3> low;
        std::array<double, 3> high;
        for (std::size_t axis = 0; axis < axes.size(); ++axis)
        {
            const double first = dot(triangle.vertices[0] - sample.positionCm, axes[axis]);
            const double second = dot(triangle.vertices[1] - sample.positionCm, axes[axis]);
            const double third = dot(triangle.vertices[2] - sample.positionCm, axes[axis]);
            const double minimum = std::min({first, second, third});
            const double maximum = std::max({first, second, third});
            const double padding = floatPadding + intersectionPadding * (maximum - minimum);
            low[axis] = minimum - padding;
            high[axis] = maximum + padding;
        }
        if (high[2] < sampleOffset - planeTolerance || low[2] > sampleOffset + planeTolerance)
            continue;
        const double nearestTangent = std::clamp(0.0, low[0], high[0]);
        const double nearestBitangent = std::clamp(0.0, low[1], high[1]);
        const auto bound = std::nextafter(static_cast<float>(
            nearestTangent * nearestTangent + nearestBitangent * nearestBitangent), 0.0f);
        for (std::size_t quadrant = 0; quadrant < clearance.size(); ++quadrant)
            if ((positiveTangent[quadrant] ? high[0] >= 0 : low[0] <= 0) &&
                (positiveBitangent[quadrant] ? high[1] >= 0 : low[1] <= 0))
                clearance[quadrant] = std::min(clearance[quadrant], bound);
    }
    return clearance;
}

template<typename BakeReceiver>
SurfelGiLookup PackBlock(Vec3 toLight, const std::vector<SurfelGiSample>& samples,
                         const std::vector<Triangle>& occluders, const SurfelGiLookupGrid& grid,
                         uint32_t block, BakeReceiver bakeReceiver, SurfelGiBakeCancellation cancellation,
                         const SurfelGiScene* visibilityScene = nullptr,
                         SurfelGiVisibilityPayload payload = SurfelGiVisibilityPayload::Exact,
                         bool preferClearance = false, bool coarse = false)
{
    const auto [first, end] = grid.Block(block);
    const Vec3 blockLow = CellPosition(grid, first);
    const Vec3 blockHigh = CellPosition(grid, end);
    const std::size_t cellCount = (end[0] - first[0]) * (end[1] - first[1]) * (end[2] - first[2]);
    std::vector<Bounds> triangleBoundsList;
    for (const auto& triangle : occluders)
        triangleBoundsList.push_back(triangleBounds(triangle));
    SurfelGiLookup result;
    auto& texels = result.texels;
    const std::size_t headerSize = grid.zonePlanes ? SurfelGiLookup::ZonedHeaderSize : SurfelGiLookup::HeaderSize;
    texels.resize(headerSize + cellCount);
    texels[0] = Pack(toLight, grid.zonePlanes ? SurfelGiLookup::ZonedSignature : SurfelGiLookup::Signature);
    texels[1] = Pack(grid.origin, SurfelGiLookup::RadiusCm);
    texels[2] = {static_cast<float>(grid.dimensions[0]), static_cast<float>(grid.dimensions[1]),
                 static_cast<float>(grid.dimensions[2]), 0.0f};
    texels[3] = {static_cast<float>(grid.axis), static_cast<float>(grid.split),
                 preferClearance && payload == SurfelGiVisibilityPayload::DirectionalClearance ? 1.0f : 0.0f, 0};
    if (grid.zonePlanes)
    {
        const auto& [leftEnd, rightBegin, upperBegin] = *grid.zonePlanes;
        texels[4] = {static_cast<float>(leftEnd), static_cast<float>(rightBegin),
                     static_cast<float>(upperBegin), 0};
    }
    std::vector<std::pair<std::size_t, std::size_t>> receivers;
    for (std::size_t index = 0; index < samples.size(); ++index)
    {
        cancellation.Check();
        const auto& sample = samples[index];
        if (!IsBlockReceiver(sample, index, blockLow, blockHigh, coarse))
            continue;
        receivers.emplace_back(index, texels.size());
        const auto lighting = bakeReceiver(index);
        texels.push_back(Pack(sample.positionCm, static_cast<float>(sample.areaCm2)));
        texels.push_back(Pack(sample.normal));
        texels.push_back(Pack(lighting.directionalBasis,
            sample.generatedReceiver ? 2.0f : sample.reservedReceiver ? 1.0f : 0.0f));
        const auto emission = lighting.emissiveIrradiance;
        texels.push_back(Pack(emission));
        if (emission.x > 0.0 || emission.y > 0.0 || emission.z > 0.0)
            texels[2][3] = 1.0f;
    }

    if (visibilityScene && payload == SurfelGiVisibilityPayload::DepthMoments)
    {
        for (const auto& [index, offset] : receivers)
        {
            const auto depths = visibilityScene->BakeReceiverDepth(index, 2 * kRadius, cancellation);
            texels[offset + 1][3] = static_cast<float>(texels.size());
            for (std::size_t bin = 0; bin < depths.bins.size(); bin += 2)
                texels.push_back({depths.bins[bin][0], depths.bins[bin][1],
                                  depths.bins[bin + 1][0], depths.bins[bin + 1][1]});
        }
    }
    else if (payload == SurfelGiVisibilityPayload::DirectionalClearance)
    {
        const bool clearanceSupported = SupportsDirectionalClearance(occluders);
        for (const auto& [index, offset] : receivers)
        {
            cancellation.Check();
            texels[offset + 1][3] = -static_cast<float>(texels.size());
            texels.push_back(clearanceSupported ? PackDirectionalClearance(samples[index], occluders) :
                                                  SurfelGiLookup::Texel{});
        }
    }

    const std::size_t triangleBase = texels.size();
    for (const auto& triangle : occluders)
        for (const Vec3 vertex : triangle.vertices)
            texels.push_back(Pack(vertex));

    const Vec3 radius{kRadius, kRadius, kRadius};
    const Vec3 occluderPadding = radius + Vec3{0.25, 0.25, 0.25};
    std::size_t cell = headerSize;
    for (std::size_t zIndex = first[2]; zIndex < end[2]; ++zIndex)
        for (std::size_t yIndex = first[1]; yIndex < end[1]; ++yIndex)
            for (std::size_t xIndex = first[0]; xIndex < end[0]; ++xIndex)
            {
                cancellation.Check();
                const Vec3 low = CellPosition(grid, {xIndex, yIndex, zIndex});
                const Vec3 high = low + radius;
                const std::size_t begin = texels.size();
                for (const auto& [index, offset] : receivers)
                    if (DistanceSquared(samples[index].positionCm, low, high) <= kRadius * kRadius)
                        texels.push_back({static_cast<float>(offset), 0, 0, 0});
                const std::size_t occluderBegin = texels.size();
                if (occluderBegin - begin > kMaxCandidates)
                    throw std::length_error("Surfel GI lookup candidate budget exceeded");
                if (occluderBegin != begin)
                    for (std::size_t index = 0; index < triangleBoundsList.size(); ++index)
                        if (BoxOverlaps(triangleBoundsList[index], low - occluderPadding,
                                        high + occluderPadding))
                            texels.push_back({static_cast<float>(triangleBase + index * 3), 0, 0, 0});
                if (texels.size() > kMaxTexels)
                    throw std::length_error("Surfel GI texture budget exceeded");
                texels[cell++] = {static_cast<float>(begin), static_cast<float>(occluderBegin - begin),
                                 static_cast<float>(occluderBegin),
                                 static_cast<float>(texels.size() - occluderBegin)};
            }
    texels.resize(((texels.size() + SurfelGiLookup::Width - 1) / SurfelGiLookup::Width) *
                  SurfelGiLookup::Width);
    return result;
}
} // namespace

SurfelGiCellBlock SurfelGiLookupGrid::Block(uint32_t index) const
{
    if (index >= BlockCount())
        throw std::out_of_range("Invalid Surfel GI receiver block");
    SurfelGiCellBlock block{{}, dimensions};
    if (zonePlanes)
    {
        const auto& [leftEnd, rightBegin, upperBegin] = *zonePlanes;
        if (index == 3)
            block.first[1] = upperBegin;
        else
        {
            block.end[1] = upperBegin;
            if (index > 0)
                block.first[2] = index == 1 ? leftEnd : rightBegin;
            if (index < 2)
                block.end[2] = index == 0 ? leftEnd : rightBegin;
        }
    }
    else if (index == 1)
        block.first[axis] = split;
    else if (split != 0)
        block.end[axis] = split;
    return block;
}

uint32_t SurfelGiLookupGrid::BlockForCell(const std::array<std::size_t, 3>& cell) const
{
    if (zonePlanes)
    {
        const auto& [leftEnd, rightBegin, upperBegin] = *zonePlanes;
        return cell[1] >= upperBegin ? 3 : cell[2] < leftEnd ? 0 : cell[2] < rightBegin ? 1 : 2;
    }
    return split != 0 && cell[axis] >= split ? 1 : 0;
}

double SurfelGiLookupGrid::BlockDistanceSquared(uint32_t index, Vec3 position) const
{
    const auto [first, end] = Block(index);
    return DistanceSquared(position, CellPosition(*this, first), CellPosition(*this, end));
}

uint32_t SurfelGiLookupGrid::FirstBlock(Vec3 cameraPosition) const
{
    if (zonePlanes)
    {
        uint32_t best = 0;
        for (uint32_t block = 1; block < BlockCount(); ++block)
            if (BlockDistanceSquared(block, cameraPosition) < BlockDistanceSquared(best, cameraPosition))
                best = block;
        return best;
    }
    const Vec3 relative = cameraPosition - origin;
    const std::array<double, 3> position{relative.x, relative.y, relative.z};
    return split != 0 && position[axis] >= split * kRadius ? 1 : 0;
}

SurfelGiLookupGrid SplitSurfelGiLookupGrid(const SurfelGiScene& scene,
                                           std::optional<SurfelGiZonePlanes> zones)
{
    auto grid = MakeGrid(scene.Occluders(), !zones);
    if (zones)
    {
        const auto leftEnd = SnapZonePlane(zones->leftEndZCm, grid.origin.z, grid.dimensions[2]);
        const auto rightBegin = SnapZonePlane(zones->rightBeginZCm, grid.origin.z, grid.dimensions[2]);
        const auto upperBegin = SnapZonePlane(zones->upperBeginYCm, grid.origin.y, grid.dimensions[1]);
        if (leftEnd >= rightBegin)
            throw std::invalid_argument("Surfel GI zone planes must leave a nonempty center");
        grid.zonePlanes = std::array<std::size_t, 3>{leftEnd, rightBegin, upperBegin};
    }
    return grid;
}

std::vector<std::size_t> SelectSurfelGiReceivers(const SurfelGiScene& scene,
    const SurfelGiLookupGrid& grid, uint32_t block, bool coarse)
{
    const auto [first, end] = grid.Block(block);
    const auto low = CellPosition(grid, first);
    const auto high = CellPosition(grid, end);
    std::vector<std::size_t> receivers;
    for (std::size_t index = 0; index < scene.Samples().size(); ++index)
        if (IsBlockReceiver(scene.Samples()[index], index, low, high, coarse))
            receivers.push_back(index);
    return receivers;
}

SurfelGiLookup PackSurfelGiLookupBlock(const SurfelGiScene& scene, const SurfelGiLookupGrid& grid,
                                      uint32_t block, SurfelGiBakeCancellation cancellation,
                                      SurfelGiVisibilityPayload payload, bool preferClearance,
                                      bool coarse, const SurfelGiReceiverCache* receiverCache,
                                      SurfelGiTransport transport)
{
    return PackBlock(scene.DirectionToLight(), scene.Samples(), scene.Occluders(), grid, block,
        [&](std::size_t index) {
            return receiverCache ? receiverCache->at(index).value() : scene.BakeReceiver(index, cancellation, transport);
        }, cancellation, &scene, payload, preferClearance, coarse);
}

SurfelGiLookup PackSurfelGiLookup(const SurfelGiCache& cache, SurfelGiBakeCancellation cancellation)
{
    cancellation.Check();
    const auto grid = MakeGrid(cache.Occluders(), false);
    const auto lighting = cache.Relight({1, 1, 1});
    return PackBlock(cache.DirectionToLight(), cache.Samples(), cache.Occluders(), grid, 0,
        [&](std::size_t index) {
            return SurfelGiReceiverLighting{lighting.indirectIrradiance[index],
                                            lighting.emissiveIrradiance[index]};
        }, cancellation);
}

} // namespace VL::Offline
