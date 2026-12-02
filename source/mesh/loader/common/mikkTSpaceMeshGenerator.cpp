#include "mikkTSpaceMeshGenerator.h"

#include "mikktspace.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace
{
    struct MikkUserData
    {
        const std::vector<Vertex>* sourceVertices = nullptr;
        const std::vector<uint32_t>* sourceIndices = nullptr;
        std::vector<Vertex>* outputVertices = nullptr;
        std::vector<uint32_t>* outputIndices = nullptr;
        std::vector<uint32_t>* outputSourceVertexIndices = nullptr;
    };

    uint32_t GetSourceVertexIndex(const MikkUserData& userData, int faceIndex, int vertexIndex)
    {
        return (*userData.sourceIndices)[faceIndex * 3 + vertexIndex];
    }

    const Vertex& GetFaceVertex(const MikkUserData& userData, int faceIndex, int vertexIndex)
    {
        return (*userData.sourceVertices)[GetSourceVertexIndex(userData, faceIndex, vertexIndex)];
    }

    int MikkGetNumFaces(const SMikkTSpaceContext* context)
    {
        const auto* userData = static_cast<const MikkUserData*>(context->m_pUserData);
        return static_cast<int>(userData->sourceIndices->size() / 3);
    }

    int MikkGetNumVerticesOfFace(const SMikkTSpaceContext*, const int)
    {
        return 3;
    }

    void MikkGetPosition(const SMikkTSpaceContext* context, float positionOut[], const int faceIndex, const int vertexIndex)
    {
        const auto* userData = static_cast<const MikkUserData*>(context->m_pUserData);
        const Vertex& vertex = GetFaceVertex(*userData, faceIndex, vertexIndex);
        positionOut[0] = vertex.position.x();
        positionOut[1] = vertex.position.y();
        positionOut[2] = vertex.position.z();
    }

    void MikkGetNormal(const SMikkTSpaceContext* context, float normalOut[], const int faceIndex, const int vertexIndex)
    {
        const auto* userData = static_cast<const MikkUserData*>(context->m_pUserData);
        const Vertex& vertex = GetFaceVertex(*userData, faceIndex, vertexIndex);
        normalOut[0] = vertex.normal.x();
        normalOut[1] = vertex.normal.y();
        normalOut[2] = vertex.normal.z();
    }

    void MikkGetTexCoord(const SMikkTSpaceContext* context, float texCoordOut[], const int faceIndex, const int vertexIndex)
    {
        const auto* userData = static_cast<const MikkUserData*>(context->m_pUserData);
        const Vertex& vertex = GetFaceVertex(*userData, faceIndex, vertexIndex);
        texCoordOut[0] = vertex.texCoord.x();
        texCoordOut[1] = vertex.texCoord.y();
    }

    void MikkSetTSpaceBasic(
        const SMikkTSpaceContext* context,
        const float tangent[],
        const float sign,
        const int faceIndex,
        const int vertexIndex)
    {
        auto* userData = static_cast<MikkUserData*>(context->m_pUserData);
        const uint32_t sourceVertexIndex = GetSourceVertexIndex(*userData, faceIndex, vertexIndex);
        const Vertex& sourceVertex = (*userData->sourceVertices)[sourceVertexIndex];

        Vertex vertex = sourceVertex;
        vertex.tangent = Eigen::Vector4f(tangent[0], tangent[1], tangent[2], sign);

        const int outputIndex = faceIndex * 3 + vertexIndex;
        (*userData->outputVertices)[outputIndex] = vertex;
        (*userData->outputIndices)[outputIndex] = static_cast<uint32_t>(outputIndex);
        if (userData->outputSourceVertexIndices != nullptr)
        {
            (*userData->outputSourceVertexIndices)[outputIndex] = sourceVertexIndex;
        }
    }

    // MikkTSpace 按三角形角点写切线，生成的数组天然是 3 顶点/三角形。直接把它
    // 当成网格使用会让索引退化成恒等序列：顶点缓冲膨胀到 3×，且顶点着色器
    // 无法复用任何相邻三角形共享的顶点。这里按“源顶点 + 全部属性位”做精确
    // 合并（属性来自同一份源数据，逐位相等即可），重建共享索引。
    uint64_t HashVertexBytes(const Vertex& vertex)
    {
        uint64_t hash = 1469598103934665603ull;
        auto mix = [&hash](const void* data, size_t size)
        {
            const auto* bytes = static_cast<const unsigned char*>(data);
            for (size_t i = 0; i < size; ++i)
            {
                hash ^= bytes[i];
                hash *= 1099511628211ull;
            }
        };
        mix(vertex.position.data(), sizeof(float) * 3);
        mix(vertex.normal.data(), sizeof(float) * 3);
        mix(vertex.color.data(), sizeof(float) * 4);
        mix(vertex.texCoord.data(), sizeof(float) * 2);
        mix(vertex.texCoord1.data(), sizeof(float) * 2);
        mix(vertex.tangent.data(), sizeof(float) * 4);
        mix(vertex.speedTreeWindBranch1.data(), sizeof(float) * 4);
        mix(vertex.speedTreeWindBranch2.data(), sizeof(float) * 4);
        return hash;
    }

    bool SameVertex(const Vertex& left, const Vertex& right)
    {
        auto same = [](const void* leftData, const void* rightData, size_t size)
        {
            return std::memcmp(leftData, rightData, size) == 0;
        };
        return same(left.position.data(), right.position.data(),
                    sizeof(float) * 3) &&
            same(left.normal.data(), right.normal.data(),
                 sizeof(float) * 3) &&
            same(left.color.data(), right.color.data(),
                 sizeof(float) * 4) &&
            same(left.texCoord.data(), right.texCoord.data(),
                 sizeof(float) * 2) &&
            same(left.texCoord1.data(), right.texCoord1.data(),
                 sizeof(float) * 2) &&
            same(left.tangent.data(), right.tangent.data(),
                 sizeof(float) * 4) &&
            same(left.speedTreeWindBranch1.data(),
                 right.speedTreeWindBranch1.data(), sizeof(float) * 4) &&
            same(left.speedTreeWindBranch2.data(),
                 right.speedTreeWindBranch2.data(), sizeof(float) * 4);
    }

    struct CornerRef
    {
        uint64_t hash = 0;
        uint32_t sourceVertexIndex = 0;
        uint32_t corner = 0;
    };

    void CompactGeneratedVertices(
        const std::vector<Vertex>& generatedVertices,
        const std::vector<uint32_t>& generatedSourceVertexIndices,
        std::vector<Vertex>& vertices,
        std::vector<uint32_t>& indices,
        std::vector<uint32_t>* outputSourceVertexIndices)
    {
        const bool hasSourceIndices = !generatedSourceVertexIndices.empty();
        std::vector<CornerRef> refs(generatedVertices.size());
        for (size_t corner = 0; corner < generatedVertices.size(); ++corner)
        {
            refs[corner].hash = HashVertexBytes(generatedVertices[corner]);
            refs[corner].sourceVertexIndex =
                hasSourceIndices ? generatedSourceVertexIndices[corner] : 0u;
            refs[corner].corner = static_cast<uint32_t>(corner);
        }
        // 排序把相同 (hash, source vertex) 的角点聚在一起；随后逐字节比较，
        // 只有属性完全相同的角点才共享一个输出顶点。排序而不是哈希表，
        // 避免在百万级角点上产生百万个容器节点。
        std::sort(
            refs.begin(),
            refs.end(),
            [](const CornerRef& left, const CornerRef& right)
            {
                if (left.hash != right.hash)
                {
                    return left.hash < right.hash;
                }
                if (left.sourceVertexIndex != right.sourceVertexIndex)
                {
                    return left.sourceVertexIndex < right.sourceVertexIndex;
                }
                return left.corner < right.corner;
            });

        std::vector<Vertex> compactVertices;
        std::vector<uint32_t> compactSourceVertexIndices;
        std::vector<uint32_t> compactIndices(generatedVertices.size());
        compactVertices.reserve(generatedVertices.size() / 2 + 1);

        size_t clusterBegin = 0;
        while (clusterBegin < refs.size())
        {
            size_t clusterEnd = clusterBegin + 1;
            while (clusterEnd < refs.size() &&
                   refs[clusterEnd].hash == refs[clusterBegin].hash &&
                   refs[clusterEnd].sourceVertexIndex ==
                       refs[clusterBegin].sourceVertexIndex)
            {
                ++clusterEnd;
            }

            std::vector<uint32_t> representatives;
            for (size_t refIndex = clusterBegin;
                 refIndex < clusterEnd;
                 ++refIndex)
            {
                const Vertex& vertex =
                    generatedVertices[refs[refIndex].corner];
                uint32_t index = UINT32_MAX;
                for (uint32_t candidate : representatives)
                {
                    if (SameVertex(
                            compactVertices[candidate],
                            vertex))
                    {
                        index = candidate;
                        break;
                    }
                }
                if (index == UINT32_MAX)
                {
                    index = static_cast<uint32_t>(compactVertices.size());
                    compactVertices.push_back(vertex);
                    if (hasSourceIndices)
                    {
                        compactSourceVertexIndices.push_back(
                            generatedSourceVertexIndices[
                                refs[refIndex].corner]);
                    }
                    representatives.push_back(index);
                }
                compactIndices[refs[refIndex].corner] = index;
            }
            clusterBegin = clusterEnd;
        }

        vertices = std::move(compactVertices);
        indices = std::move(compactIndices);
        if (outputSourceVertexIndices != nullptr)
        {
            *outputSourceVertexIndices = std::move(compactSourceVertexIndices);
        }
    }
}

bool MikkTSpaceMeshGenerator::Generate(
    std::vector<Vertex>& vertices,
    std::vector<uint32_t>& indices,
    std::vector<uint32_t>* outputSourceVertexIndices)
{
    if (vertices.empty() || indices.empty())
    {
        return false;
    }

    MikkUserData userData;
    userData.sourceVertices = &vertices;
    userData.sourceIndices = &indices;

    std::vector<Vertex> generatedVertices(indices.size());
    std::vector<uint32_t> generatedIndices(indices.size());
    std::vector<uint32_t> generatedSourceVertexIndices;
    if (outputSourceVertexIndices != nullptr)
    {
        generatedSourceVertexIndices.resize(indices.size());
        userData.outputSourceVertexIndices = &generatedSourceVertexIndices;
    }
    userData.outputVertices = &generatedVertices;
    userData.outputIndices = &generatedIndices;

    SMikkTSpaceInterface interface{};
    interface.m_getNumFaces = MikkGetNumFaces;
    interface.m_getNumVerticesOfFace = MikkGetNumVerticesOfFace;
    interface.m_getPosition = MikkGetPosition;
    interface.m_getNormal = MikkGetNormal;
    interface.m_getTexCoord = MikkGetTexCoord;
    interface.m_setTSpaceBasic = MikkSetTSpaceBasic;

    SMikkTSpaceContext context{};
    context.m_pInterface = &interface;
    context.m_pUserData = &userData;

    if (!genTangSpaceDefault(&context))
    {
        return false;
    }

    CompactGeneratedVertices(
        generatedVertices,
        generatedSourceVertexIndices,
        vertices,
        indices,
        outputSourceVertexIndices);
    return true;
}
