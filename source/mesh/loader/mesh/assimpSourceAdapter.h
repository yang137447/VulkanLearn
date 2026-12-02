#pragma once

#include <string>
#include <assimp/matrix4x4.h>
#include "../../meshAssetTypes.h"

struct aiMesh;
struct aiNode;
struct aiScene;

// Adapter boundary for reading ordinary mesh source files through Assimp.
// It translates Assimp scene data into importer-owned ModelResource sections and does not expose
// Assimp types to RendererMeshLoader, MeshAssetValidator, or rendering code.
class AssimpSourceAdapter
{
public:
    void ValidateSource(const std::string& sourcePath, const std::string& modelDataPath) const;
    ModelResource ReadSource(
        const std::string& sourcePath,
        const std::string& modelDataPath,
        const MeshImportOptions& importOptions) const;

private:
    void ProcessNode(
        aiNode* node,
        const aiScene* scene,
        const MeshImportOptions& importOptions,
        const aiMatrix4x4& parentTransform,
        ModelResource& outModelResource) const;
    MeshSection ProcessMesh(
        aiMesh* mesh,
        const aiScene* scene,
        const aiMatrix4x4& transform,
        bool applyTransform) const;
};
