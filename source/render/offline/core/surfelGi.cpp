#include "core/surfelGi.h"

#include <numeric>
#include <stdexcept>

namespace VL::Offline
{
namespace
{

constexpr double kRayOffsetCm = 0.01;
using Cell = std::array<double, 3>;

bool IsFinite(Vec3 value)
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool IsNonnegative(Vec3 value)
{
    return IsFinite(value) && value.x >= 0.0 && value.y >= 0.0 && value.z >= 0.0;
}

Vec3 WorldPoint(const MeshInstance& instance, Vec3 point)
{
    const auto& basis = instance.localToWorld;
    return instance.translation + basis[0] * point.x + basis[1] * point.y + basis[2] * point.z;
}

Vec3 WorldNormal(const MeshInstance& instance, Vec3 normal)
{
    const auto& inverse = instance.worldToLocal;
    return {dot(inverse[0], normal), dot(inverse[1], normal), dot(inverse[2], normal)};
}

Cell GetCell(Vec3 position, double cellSize)
{
    return {std::floor(position.x / cellSize), std::floor(position.y / cellSize),
            std::floor(position.z / cellSize)};
}

double TraceDistance(const Mesh& geometry, Vec3 origin, Vec3 direction, double distance)
{
    Hit hit;
    hit.distance = distance;
    if (!geometry.nodes.empty())
        intersectBvh(geometry, 0, {origin, direction}, 0.0, hit);
    return hit.distance;
}

bool IsOccluded(const Mesh& geometry, Vec3 origin, Vec3 direction, double distance)
{
    return TraceDistance(geometry, origin, direction, distance) < distance;
}

bool IsVisible(const Mesh& geometry, const SurfelGiSample& receiver, const SurfelGiSample& emitter)
{
    const Vec3 origin = receiver.positionCm + receiver.normal * kRayOffsetCm;
    const Vec3 target = emitter.positionCm + emitter.normal * kRayOffsetCm;
    const Vec3 delta = target - origin;
    const double distance = length(delta);
    return distance > kEpsilon && !IsOccluded(geometry, origin, delta / distance, distance);
}

void AppendSamples(std::vector<SurfelGiSample>& samples, const Triangle& triangle,
                   Vec3 normal, double area, Vec3 reflectance, std::size_t instanceIndex,
                   Vec3 emissiveRadiance, bool receivesLookup, const SurfelGiSettings& settings,
                   SurfelGiBakeCancellation cancellation)
{
    const Vec3 edgeFirst = triangle.vertices[1] - triangle.vertices[0];
    const Vec3 edgeSecond = triangle.vertices[2] - triangle.vertices[0];
    const double divisionCount = std::max(1.0, std::ceil(
        std::sqrt(area) / settings.spacingCm));
    const auto remaining = settings.maxSurfels - samples.size();
    if (divisionCount > std::sqrt(static_cast<double>(remaining)))
        throw std::length_error("Surfel GI sample budget exceeded");
    const auto divisions = static_cast<std::size_t>(divisionCount);
    if (divisions > remaining / divisions)
        throw std::length_error("Surfel GI sample budget exceeded");
    const double sampleArea = area / static_cast<double>(divisions * divisions);
    const double maxEdge = receivesLookup ? settings.maxReceiverEdgeCm : 0.0;
    const bool refine = maxEdge > 0.0 &&
        std::max({length(edgeFirst), length(edgeSecond), length(edgeSecond - edgeFirst)}) / divisionCount > maxEdge;
    const auto point = [&](double first, double second) {
        return triangle.vertices[0] + (edgeFirst * first + edgeSecond * second) / divisionCount;
    };
    const auto append = [&](double first, double second) {
        samples.push_back({point(first, second), normal, reflectance, sampleArea, 0.0, instanceIndex,
                           emissiveRadiance, receivesLookup});
    };
    const auto appendBounded = [&](auto&& self, const std::array<Vec3, 3>& corners,
                                   double patchArea, uint32_t depth) -> void {
        cancellation.Check();
        if (samples.size() >= settings.maxSurfels || depth == 128)
            throw std::length_error("Surfel GI edge refinement exceeds the probe budget");
        const std::array<double, 3> lengths{length(corners[1] - corners[0]),
            length(corners[2] - corners[1]), length(corners[0] - corners[2])};
        const auto longest = std::max_element(lengths.begin(), lengths.end());
        if (*longest <= maxEdge)
        {
            const Vec3 center = corners[0] + ((corners[1] - corners[0]) + (corners[2] - corners[0])) / 3.0;
            samples.push_back({center, normal, reflectance, patchArea, 0.0, instanceIndex,
                               emissiveRadiance, receivesLookup});
            return;
        }
        const auto start = static_cast<std::size_t>(longest - lengths.begin());
        const auto end = (start + 1) % corners.size();
        const auto other = (start + 2) % corners.size();
        const auto midpoint = corners[start] + (corners[end] - corners[start]) * 0.5;
        self(self, {corners[start], midpoint, corners[other]}, patchArea * 0.5, depth + 1);
        self(self, {midpoint, corners[end], corners[other]}, patchArea * 0.5, depth + 1);
    };
    for (std::size_t row = 0; row < divisions; ++row)
        for (std::size_t column = 0; column < divisions - row; ++column)
        {
            const double first = static_cast<double>(row);
            const double second = static_cast<double>(column);
            const bool inverted = column + 1 < divisions - row;
            if (!refine)
            {
                append(first + 1.0 / 3.0, second + 1.0 / 3.0);
                if (inverted)
                    append(first + 2.0 / 3.0, second + 2.0 / 3.0);
                continue;
            }
            const auto alongFirst = point(first + 1.0, second);
            const auto alongSecond = point(first, second + 1.0);
            appendBounded(appendBounded, {point(first, second), alongFirst, alongSecond}, sampleArea, 0);
            if (inverted)
                appendBounded(appendBounded, {point(first + 1.0, second + 1.0), alongSecond, alongFirst},
                    sampleArea, 0);
        }
}

Mesh CollectGeometry(const std::vector<MeshInstance>& instances,
                     const std::vector<Vec3>& emissiveRadiance,
                     const std::vector<SurfelGiRole>& roles,
                     std::vector<SurfelGiSample>& samples, const SurfelGiSettings& settings,
                     SurfelGiBakeCancellation cancellation)
{
    Mesh geometry;
    for (std::size_t index = 0; index < instances.size(); ++index)
    {
        const auto& instance = instances[index];
        const auto role = roles.empty() ? SurfelGiRole::Receiver : roles[index];
        const auto reflectance = instance.baseColor;
        const Vec3 emission = emissiveRadiance.empty() ? Vec3{} : emissiveRadiance[index];
        if (!IsNonnegative(emission))
            throw std::invalid_argument("Surfel GI emissive radiance must be finite and nonnegative");
        if (!instance.mesh || instance.model != SurfaceModel::Lambert || instance.baseColorMap ||
            !IsNonnegative(reflectance) || std::max({reflectance.x, reflectance.y, reflectance.z}) > 1.0)
            throw std::invalid_argument("Surfel GI requires untextured Lambert geometry");
        const auto& basis = instance.localToWorld;
        const double determinant = dot(basis[0], cross(basis[1], basis[2]));
        if (!std::isfinite(determinant) || determinant == 0.0)
            throw std::invalid_argument("Surfel GI requires invertible transforms");
        for (const Triangle& source : instance.mesh->triangles)
        {
            cancellation.Check();
            Triangle triangle{};
            std::transform(source.vertices.begin(), source.vertices.end(), triangle.vertices.begin(),
                [&](Vec3 point) { return WorldPoint(instance, point); });
            if (!std::all_of(triangle.vertices.begin(), triangle.vertices.end(), IsFinite))
                throw std::invalid_argument("Surfel GI requires finite positions");
            const Vec3 crossProduct = cross(triangle.vertices[1] - triangle.vertices[0],
                                            triangle.vertices[2] - triangle.vertices[0]);
            const double twiceArea = length(crossProduct);
            if (!std::isfinite(twiceArea))
                throw std::invalid_argument("Surfel GI requires finite triangle area");
            if (twiceArea <= 1e-12)
                continue;
            Vec3 normal = crossProduct / twiceArea * (determinant < 0.0 ? -1.0 : 1.0);
            const Vec3 authoredNormal = WorldNormal(
                instance, source.normals[0] + source.normals[1] + source.normals[2]);
            if (dot(normal, authoredNormal) < 0.0)
                normal = -normal;
            triangle.normals.fill(normal);
            if (role != SurfelGiRole::Occluder)
            {
                const auto first = samples.size();
                AppendSamples(samples, triangle, normal, twiceArea * 0.5, reflectance, index,
                              emission, role == SurfelGiRole::Receiver, settings, cancellation);
                if (role == SurfelGiRole::ReservedReceiver)
                    for (auto sampleIndex = first; sampleIndex < samples.size(); ++sampleIndex)
                        samples[sampleIndex].reservedReceiver = true;
            }
            geometry.triangles.push_back(triangle);
        }
    }
    if (!geometry.triangles.empty())
    {
        geometry.order.resize(geometry.triangles.size());
        std::iota(geometry.order.begin(), geometry.order.end(), std::size_t{0});
        buildBvh(geometry, 0, geometry.triangles.size(), cancellation.revision, cancellation.expected);
    }
    return geometry;
}

double LinkWeight(const SurfelGiSample& receiver, const SurfelGiSample& emitter,
                  double radius)
{
    const Vec3 delta = emitter.positionCm - receiver.positionCm;
    const double distance = length(delta);
    if (distance <= 2.0 * kRayOffsetCm || distance > radius)
        return 0.0;
    const Vec3 direction = delta / distance;
    const double receiverCosine = std::max(0.0, dot(receiver.normal, direction));
    const double emitterCosine = std::max(0.0, dot(emitter.normal, -direction));
    return receiverCosine * emitterCosine * (emitter.areaCm2 /
        (distance * distance + emitter.areaCm2 / kPi));
}

} // namespace

void SurfelGiBakeCancellation::Check() const
{
    if (revision && revision->load(std::memory_order_relaxed) != expected)
        throw std::runtime_error("Surfel GI bake superseded");
}

SurfelGiScene PrepareSurfelGiScene(const std::vector<MeshInstance>& instances, Vec3 toLight,
                                   const SurfelGiSettings& settings,
                                   const std::vector<Vec3>& emissiveRadianceByInstance,
                                   SurfelGiBakeCancellation cancellation,
                                   const std::vector<SurfelGiRole>& roles)
{
    cancellation.Check();
    const double lightLength = length(toLight);
    if (!std::isfinite(lightLength) ||
        !std::isfinite(settings.spacingCm) || settings.spacingCm <= 0.0 ||
        !std::isfinite(settings.maxReceiverEdgeCm) || settings.maxReceiverEdgeCm < 0.0 ||
        !std::isfinite(settings.transferRadiusCm) ||
        settings.transferRadiusCm <= 2.0 * kRayOffsetCm ||
        settings.maxSurfels == 0 || settings.maxNeighbors == 0 ||
        (!emissiveRadianceByInstance.empty() && emissiveRadianceByInstance.size() != instances.size()) ||
        (!roles.empty() && roles.size() != instances.size()))
        throw std::invalid_argument("Invalid Surfel GI bake settings or directional light");
    toLight = lightLength > 0.0 ? toLight / lightLength : Vec3{};

    SurfelGiScene scene;
    scene.settings = settings;
    scene.directionToLight = toLight;
    scene.geometry = CollectGeometry(instances, emissiveRadianceByInstance, roles, scene.samples,
                                     settings, cancellation);
    for (std::size_t index = 0; index < scene.samples.size(); ++index)
    {
        cancellation.Check();
        auto& sample = scene.samples[index];
        const double cosine = dot(sample.normal, toLight);
        if (cosine > 0.0 && !IsOccluded(scene.geometry, sample.positionCm + sample.normal * kRayOffsetCm,
                                       toLight, std::numeric_limits<double>::infinity()))
            sample.visibleLightCosine = cosine;
        scene.cells[GetCell(sample.positionCm, settings.transferRadiusCm)].push_back(index);
    }
    return scene;
}

void SurfelGiScene::AppendReceiverLinks(std::size_t index, std::vector<SurfelGiLink>& links,
                                        std::vector<SurfelGiLink>& candidates,
                                        SurfelGiBakeCancellation cancellation, bool ignoreOcclusion) const
{
    cancellation.Check();
    const auto& receiver = samples.at(index);
    const double radius = settings.transferRadiusCm;
    candidates.clear();
    const Cell center = GetCell(receiver.positionCm, radius);
    for (int offsetX : {-1, 0, 1})
        for (int offsetY : {-1, 0, 1})
            for (int offsetZ : {-1, 0, 1})
            {
                const auto cell = cells.find({center[0] + offsetX, center[1] + offsetY,
                                              center[2] + offsetZ});
                if (cell == cells.end())
                    continue;
                for (const auto emitter : cell->second)
                {
                    const double weight = LinkWeight(receiver, samples[emitter], radius);
                    if (weight > 0.0)
                        candidates.push_back({emitter, weight});
                }
            }
    std::sort(candidates.begin(), candidates.end(), [](const auto& first, const auto& second) {
        return first.weight != second.weight ? first.weight > second.weight :
                                               first.emitter < second.emitter;
    });
    const auto rowStart = links.size();
    double weightSum = 0.0;
    for (const auto link : candidates)
    {
        cancellation.Check();
        if (links.size() - rowStart == settings.maxNeighbors)
            break;
        if (ignoreOcclusion || IsVisible(geometry, receiver, samples[link.emitter]))
        {
            links.push_back(link);
            weightSum += link.weight;
        }
    }
    if (weightSum > kPi)
        for (std::size_t index = rowStart; index < links.size(); ++index)
            links[index].weight *= kPi / weightSum;
}

SurfelGiReceiverLighting SurfelGiScene::BakeReceiver(
    std::size_t index, SurfelGiBakeCancellation cancellation, SurfelGiTransport transport) const
{
    std::vector<SurfelGiLink> links;
    std::vector<SurfelGiLink> candidates;
    AppendReceiverLinks(index, links, candidates, cancellation, transport == SurfelGiTransport::IgnoreLinkOcclusion);
    SurfelGiReceiverLighting lighting;
    for (const auto& link : links)
    {
        const auto& source = samples[link.emitter];
        const double cosine = transport == SurfelGiTransport::IgnoreSunOcclusion ?
            std::max(0.0, dot(source.normal, directionToLight)) : source.visibleLightCosine;
        lighting.directionalBasis += (source.reflectance * (cosine / kPi)) * link.weight;
        lighting.emissiveIrradiance += source.emissiveRadiance * link.weight;
    }
    return lighting;
}

bool SurfelGiScene::AppendGeneratedReceiver(Vec3 position, Vec3 normal)
{
    const double magnitude = length(normal);
    if (samples.size() >= settings.maxSurfels || !IsFinite(position) ||
        !std::isfinite(magnitude) || magnitude < 0.5)
        return false;
    samples.push_back({position, normal / magnitude, {}, settings.spacingCm * settings.spacingCm,
        0.0, 0, {}, true, false, true});
    return true;
}

bool SurfelGiScene::RetireGeneratedReceiver(std::size_t index)
{
    auto& sample = samples.at(index);
    if (!sample.generatedReceiver || !sample.receivesLookup)
        return false;
    sample.receivesLookup = false;
    return true;
}

bool SurfelGiScene::ReuseGeneratedReceiver(std::size_t index, Vec3 position, Vec3 normal)
{
    auto& sample = samples.at(index);
    const double magnitude = length(normal);
    if (!sample.generatedReceiver || sample.receivesLookup || !IsFinite(position) ||
        !std::isfinite(magnitude) || magnitude < 0.5)
        return false;
    sample.positionCm = position;
    sample.normal = normal / magnitude;
    sample.receivesLookup = true;
    return true;
}

bool SurfelGiScene::ActivateReservedReceiver(std::size_t index)
{
    auto& sample = samples.at(index);
    if (!sample.reservedReceiver || sample.receivesLookup)
        return false;
    sample.receivesLookup = true;
    return true;
}

std::vector<SurfelGiReceiverLighting> SurfelGiScene::BakeWithSecondBounce(
    SurfelGiBakeCancellation cancellation) const
{
    std::vector<SurfelGiReceiverLighting> first;
    first.reserve(samples.size());
    for (std::size_t index = 0; index < samples.size(); ++index)
        first.push_back(BakeReceiver(index, cancellation));

    auto combined = first;
    std::vector<SurfelGiLink> links;
    std::vector<SurfelGiLink> candidates;
    for (std::size_t index = 0; index < samples.size(); ++index)
    {
        if (!samples[index].receivesLookup)
            continue;
        links.clear();
        AppendReceiverLinks(index, links, candidates, cancellation);
        for (const auto& link : links)
        {
            const auto diffuse = samples[link.emitter].reflectance * (link.weight / kPi);
            combined[index].directionalBasis += diffuse * first[link.emitter].directionalBasis;
            combined[index].emissiveIrradiance += diffuse * first[link.emitter].emissiveIrradiance;
        }
    }
    return combined;
}

SurfelGiDepthMoments SurfelGiScene::BakeReceiverDepth(
    std::size_t index, double extentCm, SurfelGiBakeCancellation cancellation) const
{
    if (!std::isfinite(extentCm) || extentCm <= 0)
        throw std::invalid_argument("Invalid Surfel GI depth extent");
    const auto& sample = samples.at(index);
    const Vec3 normal = sample.normal;
    const Vec3 reference = std::abs(normal.y) < 0.99 ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
    const Vec3 tangent = normalize(cross(reference, normal));
    const Vec3 bitangent = cross(normal, tangent);
    const Vec3 origin = sample.positionCm + normal * 0.15;
    constexpr auto side = SurfelGiDepthMoments::Side;
    SurfelGiDepthMoments result;
    for (std::size_t elevation = 0; elevation < side; ++elevation)
        for (std::size_t azimuth = 0; azimuth < side; ++azimuth)
        {
            cancellation.Check();
            double mean = 0;
            double meanSquare = 0;
            for (double heightSample : {0.25, 0.75})
                for (double angleSample : {0.25, 0.75})
                {
                    const double height = (elevation + heightSample) / side;
                    const double angle = (azimuth + angleSample) * (2 * kPi / side);
                    const double planar = std::sqrt(1 - height * height);
                    const Vec3 direction = normal * height +
                        (tangent * std::cos(angle) + bitangent * std::sin(angle)) * planar;
                    const double distance = TraceDistance(geometry, origin, direction, extentCm) / extentCm;
                    mean += distance;
                    meanSquare += distance * distance;
                }
            result.bins[elevation * side + azimuth] = {
                static_cast<float>(mean * 0.25), static_cast<float>(meanSquare * 0.25)};
        }
    return result;
}

SurfelGiCache::SurfelGiCache(SurfelGiScene scene, SurfelGiBakeCancellation cancellation)
    : directionToLight(scene.directionToLight)
{
    std::vector<SurfelGiLink> candidates;
    for (std::size_t receiver = 0; receiver < scene.samples.size(); ++receiver)
    {
        scene.AppendReceiverLinks(receiver, links, candidates, cancellation);
        rowOffsets.push_back(links.size());
    }
    samples = std::move(scene.samples);
    occluders = std::move(scene.geometry.triangles);
}

SurfelGiCache BakeSurfelGi(const std::vector<MeshInstance>& instances, Vec3 toLight,
                          const SurfelGiSettings& settings,
                          const std::vector<Vec3>& emissiveRadianceByInstance,
                          SurfelGiBakeCancellation cancellation)
{
    return SurfelGiCache(PrepareSurfelGiScene(instances, toLight, settings,
                                            emissiveRadianceByInstance, cancellation), cancellation);
}

SurfelGiLighting SurfelGiCache::Relight(Vec3 directionalIrradiance) const
{
    if (!IsNonnegative(directionalIrradiance))
        throw std::invalid_argument("Surfel GI requires finite, nonnegative RGB irradiance");
    SurfelGiLighting lighting;
    lighting.directRadiance.reserve(samples.size());
    lighting.indirectIrradiance.resize(samples.size());
    lighting.emissiveIrradiance.resize(samples.size());
    for (const auto& sample : samples)
        lighting.directRadiance.push_back(directionalIrradiance *
            (sample.reflectance * (sample.visibleLightCosine / kPi)));
    for (std::size_t sample = 0; sample < samples.size(); ++sample)
        for (std::size_t link = rowOffsets[sample]; link < rowOffsets[sample + 1]; ++link)
        {
            const auto& connection = links[link];
            lighting.indirectIrradiance[sample] +=
                lighting.directRadiance[connection.emitter] * connection.weight;
            lighting.emissiveIrradiance[sample] +=
                samples[connection.emitter].emissiveRadiance * connection.weight;
        }
    return lighting;
}

} // namespace VL::Offline
