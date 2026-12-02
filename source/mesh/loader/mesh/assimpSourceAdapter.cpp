#include "assimpSourceAdapter.h"

#include <algorithm>
#include <assimp/Importer.hpp>
#include <assimp/matrix3x3.h>
#include <assimp/matrix4x4.h>
#include <assimp/mesh.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>

#include "../common/mikkTSpaceMeshGenerator.h"

namespace
{
    float ComputeBitangentSign(
        const Eigen::Vector3f& normal,
        const Eigen::Vector3f& tangent,
        const Eigen::Vector3f& bitangent)
    {
        return normal.cross(tangent).dot(bitangent) < 0.0f ? -1.0f : 1.0f;
    }

    std::string ReadMaterialSlotName(aiMesh* mesh, const aiScene* scene)
    {
        std::string materialSlotName = "Default";
        if (scene != nullptr && mesh->mMaterialIndex < scene->mNumMaterials)
        {
            aiString materialName;
            if (scene->mMaterials[mesh->mMaterialIndex]->Get(AI_MATKEY_NAME, materialName) == AI_SUCCESS &&
                materialName.length > 0)
            {
                materialSlotName = materialName.C_Str();
            }
        }

        if (materialSlotName.empty() || materialSlotName == "DefaultMaterial")
        {
            return "Default";
        }
        return materialSlotName;
    }

    std::string ReadSectionName(aiMesh* mesh, const std::string& materialSlotName)
    {
        if (mesh->mName.length > 0)
        {
            return mesh->mName.C_Str();
        }
        return materialSlotName;
    }
}

void AssimpSourceAdapter::ValidateSource(const std::string& sourcePath, const std::string& modelDataPath) const
{
    if (!std::filesystem::exists(sourcePath))
    {
        throw std::runtime_error("Assimp source file not found: " + modelDataPath);
    }
}

ModelResource AssimpSourceAdapter::ReadSource(
    const std::string& sourcePath,
    const std::string& modelDataPath,
    const MeshImportOptions& importOptions) const
{
    ValidateSource(sourcePath, modelDataPath);

    Assimp::Importer importer;
    // Assimp 的 FBX fileScale 负责把厘米等源单位转换到米；显式启用 GlobalScale，避免厘米资产原样进入世界空间。
    // 源模型经常按三角形角点导出顶点（3d66 的服装就是这样：本仓库实测
    // SM_cloth_001 的 45.6 万个三角形带 100.9 万个顶点，焊接后只剩 23.3 万）。
    // 不焊接时索引几乎无法复用，顶点着色器按 3 次/三角形执行，阴影和主几何
    // pass 的顶点开销会被放大到 4 倍以上。JoinIdenticalVertices 只在位置、
    // 法线、切线、UV 全部相同时合并，不改变可见结果。
    unsigned int postProcessFlags =
        aiProcess_Triangulate | aiProcess_GlobalScale |
        aiProcess_JoinIdenticalVertices;
    if (importOptions.generateSmoothNormals)
    {
        postProcessFlags |= aiProcess_GenSmoothNormals;
    }
    const aiScene* scene = importer.ReadFile(sourcePath, postProcessFlags);
    if (!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode)
    {
        throw std::runtime_error(
            "Assimp import failed: " + modelDataPath + " error=" + importer.GetErrorString());
    }

    ModelResource modelResource;
    ProcessNode(
        scene->mRootNode,
        scene,
        importOptions,
        aiMatrix4x4(),
        modelResource);

    // 材质槽必须和实际导入的 section 保持一致；否则被 includedSectionNames
    // 排除的 UCX 碰撞代理仍会参与槽位校验，并可能被错误绑定为可见几何。
    std::vector<std::string> sourceSlots;
    for (const MeshSection& section : modelResource.sections)
    {
        const auto it = std::find(
            sourceSlots.begin(),
            sourceSlots.end(),
            section.materialSlotName);
        if (it == sourceSlots.end())
        {
            sourceSlots.push_back(section.materialSlotName);
        }
    }
    modelResource.sourceMaterialSlotNames = std::move(sourceSlots);
    return modelResource;
}

void AssimpSourceAdapter::ProcessNode(
    aiNode* node,
    const aiScene* scene,
    const MeshImportOptions& importOptions,
    const aiMatrix4x4& parentTransform,
    ModelResource& outModelResource) const
{
    const aiMatrix4x4 nodeTransform =
        importOptions.applyNodeTransforms
            ? parentTransform * node->mTransformation
            : aiMatrix4x4();
    // process all the node's meshes (if any)
    for (unsigned int i = 0; i < node->mNumMeshes; i++)
    {
        aiMesh* mesh = scene->mMeshes[node->mMeshes[i]];
        if (importOptions.includedSectionNames.empty() ||
            std::find(
                importOptions.includedSectionNames.begin(),
                importOptions.includedSectionNames.end(),
                ReadSectionName(mesh, ReadMaterialSlotName(mesh, scene))) !=
                importOptions.includedSectionNames.end())
        {
            outModelResource.sections.push_back(
                ProcessMesh(
                    mesh,
                    scene,
                    nodeTransform,
                    importOptions.applyNodeTransforms));
        }
    }
    // then do the same for each of its children
    for (unsigned int i = 0; i < node->mNumChildren; i++)
    {
        ProcessNode(
            node->mChildren[i],
            scene,
            importOptions,
            nodeTransform,
            outModelResource);
    }
}

MeshSection AssimpSourceAdapter::ProcessMesh(
    aiMesh* mesh,
    const aiScene* scene,
    const aiMatrix4x4& transform,
    bool applyTransform) const
{
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    const std::string materialSlotName = ReadMaterialSlotName(mesh, scene);
    const std::string sectionName = ReadSectionName(mesh, materialSlotName);

    aiMatrix3x3 normalMatrix;
    if (applyTransform)
    {
        normalMatrix = aiMatrix3x3(transform);
        normalMatrix.Inverse();
        normalMatrix.Transpose();
    }

    // 处理顶点位置、顶点法线、颜色、纹理坐标
    for(uint32_t i = 0; i < mesh->mNumVertices; i++)
    {
        Vertex vertex;
        aiVector3D position = mesh->mVertices[i];
        if (applyTransform)
        {
            position = transform * position;
        }
        vertex.position = Eigen::Vector3f(
            position.x, position.y, position.z);
        if(mesh->mNormals)
        {
            aiVector3D normal = mesh->mNormals[i];
            if (applyTransform)
            {
                normal = normalMatrix * normal;
                normal.Normalize();
            }
            vertex.normal = Eigen::Vector3f(
                normal.x, normal.y, normal.z);
        }
        else
        {
            vertex.normal = Eigen::Vector3f::Zero();
        }
        if(mesh->mColors[0])
        {
            vertex.color = Eigen::Vector4f(
                mesh->mColors[0][i].r,
                mesh->mColors[0][i].g,
                mesh->mColors[0][i].b,
                mesh->mColors[0][i].a);
        }
        else
        {
            vertex.color = Eigen::Vector4f::Ones();
        }
        if(mesh->mTextureCoords[0])
        {
            vertex.texCoord = Eigen::Vector2f(mesh->mTextureCoords[0][i].x, mesh->mTextureCoords[0][i].y);
        }
        else
        {
            vertex.texCoord = Eigen::Vector2f(0.0f, 0.0f);
        }
        // 第二套 UV 只接受源模型真实提供的数据；缺失时保留 Vertex 的零值，禁止复制 UV0 伪造 2U。
        if(mesh->mTextureCoords[1])
        {
            vertex.texCoord1 = Eigen::Vector2f(mesh->mTextureCoords[1][i].x, mesh->mTextureCoords[1][i].y);
        }
        if(mesh->HasTangentsAndBitangents())
        {
            aiVector3D tangentSource = mesh->mTangents[i];
            aiVector3D bitangentSource = mesh->mBitangents[i];
            if (applyTransform)
            {
                tangentSource = transform * tangentSource;
                bitangentSource = transform * bitangentSource;
                tangentSource.Normalize();
                bitangentSource.Normalize();
            }
            const Eigen::Vector3f tangent(
                tangentSource.x,
                tangentSource.y,
                tangentSource.z);
            const Eigen::Vector3f bitangent(
                bitangentSource.x,
                bitangentSource.y,
                bitangentSource.z);
            const float sign = mesh->mNormals ? ComputeBitangentSign(vertex.normal, tangent, bitangent) : 1.0f;
            vertex.tangent = Eigen::Vector4f(tangent.x(), tangent.y(), tangent.z(), sign);
        }
        else
        {
            vertex.tangent = Eigen::Vector4f::Zero();
        }
        vertices.push_back(vertex);
    }
    // 处理索引：先用源模型原始绕序收集索引，保证 MikkTSpace 的 handedness（tangent.w）
    // 与烘焙端（Blender/glTF 等）一致；切线生成后再统一反转绕序，满足 Vulkan CW front-face
    // 裁剪。绕序反转只作用于索引层，不能提前到 MikkTSpace 之前，否则 tangent.w 翻号，
    // 法线贴图 G 通道（副切线方向）会整体反号。
    for(uint32_t i = 0; i < mesh->mNumFaces; i++)
    {
        aiFace face = mesh->mFaces[i];
        for(uint32_t j = 0; j < face.mNumIndices; j++)
        {
            indices.push_back(face.mIndices[j]);
        }
    }

    if (mesh->HasNormals() && mesh->mTextureCoords[0])
    {
        MikkTSpaceMeshGenerator::Generate(vertices, indices);
    }

    // 反转三角形绕序（CCW→CW）：Vulkan 使用 CW front face，配合投影 Y 翻转。
    // 只交换索引，不修改 tangent/normal 数据。
    for (size_t i = 0; i + 2 < indices.size(); i += 3)
    {
        std::swap(indices[i], indices[i + 2]);
    }

    MeshSection section;
    section.vertices = std::move(vertices);
    section.indices = std::move(indices);
    section.sectionName = sectionName;
    section.materialSlotName = materialSlotName;
    return section;
}
