#include "materialInstanceValidator.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <filesystem>
#include <cmath>
#include "commonFunction.h"
#include "material/materialAssetUtils.h"
#include "material/validation/materialAssetValidator.h"

namespace
{
    void ValidateTerrainMigrationFields(
        const nlohmann::json& materialInstanceJson,
        std::string_view materialInstancePath)
    {
        if (materialInstanceJson.value("shaderName", std::string()) != "terrain")
            return;
        const auto reject = [&](const std::string& field)
        {
            throw std::runtime_error(
                "Retired terrain material field '" + field +
                "': migrate to composited VT with resident tiling height, remove the retired override and recook the terrain scene: " +
                std::string(materialInstancePath));
        };
        if (materialInstanceJson.contains("parameters"))
            for (const char* field : {
                "u_terrainLayerMode", "u_layerForceMip", "u_layerPageResolution",
                "u_layerAtlasResolution", "u_layerPagesPerAtlasSlice",
                "u_layerTilesPerAtlasSide", "u_layerMaxMip", "u_heightBlendDistanceFade"})
                if (materialInstanceJson.at("parameters").contains(field))
                    reject(field);
        if (materialInstanceJson.contains("textures"))
            for (const auto& entry : materialInstanceJson.at("textures").items())
                if (entry.key().rfind("layerPageTable", 0) == 0 ||
                    entry.key() == "layerAlbedoAtlas" ||
                    entry.key() == "layerNormalAtlas" ||
                    entry.key() == "layerPbrAtlas")
                    reject(entry.key());
    }

    vk::CullModeFlags ParseCullMode(const nlohmann::json& materialInstanceJson)
    {
        if (!materialInstanceJson.contains("renderStates"))
        {
            return vk::CullModeFlagBits::eBack;
        }
        const auto& renderStatesJson = materialInstanceJson["renderStates"];
        const std::string cullMode = renderStatesJson.value("cullMode", std::string("Back"));
        if (cullMode == "Back")
        {
            return vk::CullModeFlagBits::eBack;
        }
        if (cullMode == "Front")
        {
            return vk::CullModeFlagBits::eFront;
        }
        if (cullMode == "None")
        {
            return vk::CullModeFlagBits::eNone;
        }
        throw std::runtime_error("Unsupported cullMode: " + cullMode);
    }

    std::string CullModeToString(vk::CullModeFlags cullMode)
    {
        if (cullMode == vk::CullModeFlagBits::eNone)
        {
            return "None";
        }
        if (cullMode == vk::CullModeFlagBits::eFront)
        {
            return "Front";
        }
        if (cullMode == vk::CullModeFlagBits::eBack)
        {
            return "Back";
        }
        return "Unsupported";
    }

    bool IsNumericMacroValue(const nlohmann::json& value)
    {
        return value.is_number_integer() || value.is_number_unsigned() || value.is_number_float();
    }

    std::string MacroValueToString(const nlohmann::json& value)
    {
        if (!IsNumericMacroValue(value))
        {
            throw std::runtime_error("Material macro values must be numeric");
        }
        if (value.is_number_float())
        {
            std::ostringstream stream;
            stream << value.get<double>();
            return stream.str();
        }
        return std::to_string(value.get<int64_t>());
    }

    // 统一整理材质宏，保证 variant key 稳定可缓存。
    std::vector<std::string> ParseMaterialMacros(const nlohmann::json& materialInstanceJson)
    {
        if (!materialInstanceJson.contains("macros"))
        {
            return {};
        }

        std::vector<std::string> macros;
        for (const auto& [name, value] : materialInstanceJson["macros"].items())
        {
            macros.push_back(name + "=" + MacroValueToString(value));
        }
        return NormalizeMaterialMacros(std::move(macros));
    }

    GraphicsPipelineBlendMode ResolveRenderModeBlendMode(
        RenderMode renderMode,
        bool supportsDualSourceBlend)
    {
        switch (renderMode)
        {
        case RenderMode::Opaque:
        case RenderMode::OpaqueClip:
        case RenderMode::ForwardOpaque:
            return GraphicsPipelineBlendMode::Opaque;
        case RenderMode::TransparentAlphaBlend:
        case RenderMode::TransparentAlphaBlendWriteDepth:
            return GraphicsPipelineBlendMode::AlphaBlend;
        case RenderMode::TransparentAdditive:
            return GraphicsPipelineBlendMode::Additive;
        case RenderMode::ThinTranslucent:
            // 原生路径用第二颜色源提供逐通道目标乘数；不支持时退化为
            // premultiplied alpha，并由 shader 把彩色乘数压缩成单一透明度。
            return supportsDualSourceBlend
                ? GraphicsPipelineBlendMode::ThinTranslucentDualSource
                : GraphicsPipelineBlendMode::PremultipliedAlpha;
        default:
            throw std::runtime_error("Unsupported renderMode when resolving blend mode");
        }
    }

    std::string BuildMaterialCacheKey(
        const ShaderVariantKey& shaderVariantKey,
        const VL::MaterialFeatureKey& materialFeatureKey,
        const PassPipelineContractKey& passPipelineContractKey,
        vk::CullModeFlags cullMode,
        GraphicsPipelineBlendMode blendMode)
    {
        return shaderVariantKey.GetNormalizedKey() + "|" +
            "features=" + materialFeatureKey.GetNormalizedKey() + "|" +
            "pass=" + passPipelineContractKey.GetNormalizedKey() + "|" +
            "cullMode=" + std::to_string(static_cast<uint32_t>(cullMode)) + "|" +
            "blendMode=" + std::to_string(static_cast<uint32_t>(blendMode));
    }

    std::string BuildMaterialInstanceCacheKey(std::string_view materialInstancePath)
    {
        return MaterialAssetUtils::NormalizeAssetPath(materialInstancePath);
    }

    std::string BuildParameterIncludePath(
        std::string_view materialPath,
        const nlohmann::json& materialJson)
    {
        const std::filesystem::path normalizedPath =
            std::filesystem::path(materialPath).lexically_normal();
        std::filesystem::path relativeToGlsl;
        bool foundGlsl = false;
        for (const std::filesystem::path& part : normalizedPath)
        {
            if (foundGlsl)
            {
                relativeToGlsl /= part;
            }
            else if (part == "glsl")
            {
                foundGlsl = true;
            }
        }
        if (!foundGlsl)
        {
            throw std::runtime_error(
                "Material definition must be under shader/glsl: " + std::string(materialPath));
        }

        return (relativeToGlsl.parent_path() / "generate" /
            (materialJson.at("name").get<std::string>() + "Paramter.glsl")).generic_string();
    }

    VL::MaterialFeatureKey BuildMaterialFeatureKey(
        RenderMode renderMode,
        vk::CullModeFlags cullMode,
        const nlohmann::json& materialJson)
    {
        VL::MaterialFeatureKey features;
        features.writesEveryPixel = renderMode == RenderMode::Opaque;
        features.usesOpacityMask = renderMode == RenderMode::OpaqueClip;
        features.twoSided = cullMode == vk::CullModeFlagBits::eNone;
        features.modifiesMeshPosition = materialJson.value(
            "features",
            nlohmann::json::object()).value("modifiesMeshPosition", false);
        return features;
    }
}

namespace
{
    bool IsFiniteClothValue(const nlohmann::json& value)
    {
        return value.is_number() && std::isfinite(value.get<double>());
    }

    void ValidateClothEffectiveParameters(
        const nlohmann::json& effectiveMaterialInstanceJson,
        std::string_view materialInstancePath)
    {
        if (effectiveMaterialInstanceJson.at("shadingModel").get<std::string>() !=
            "Cloth")
        {
            return;
        }

        const auto& parameters = effectiveMaterialInstanceJson.at("parameters");
        const auto& macros = effectiveMaterialInstanceJson.at("macros");
        if (macros.contains("VL_CLOTH_UE4"))
        {
            const auto isUnitValue = [](const nlohmann::json& value)
            {
                return IsFiniteClothValue(value) &&
                    value.get<double>() >= 0.0 && value.get<double>() <= 1.0;
            };
            const auto fuzz = parameters.find("u_fuzzColor");
            const auto cloth = parameters.find("u_cloth");
            const auto specular = parameters.find("u_specular");
            if (fuzz == parameters.end() || !fuzz->is_array() ||
                fuzz->size() != 4 || !std::all_of(fuzz->begin(), fuzz->end(), isUnitValue) ||
                (*fuzz)[3] != 1 || cloth == parameters.end() || !isUnitValue(*cloth) ||
                specular == parameters.end() || !isUnitValue(*specular))
            {
                throw std::runtime_error(
                    "UE4 Cloth requires Fuzz Color RGB, Cloth and Specular within [0, 1], "
                    "with Fuzz Color alpha fixed to 1: " + std::string(materialInstancePath));
            }
            return;
        }
        if (!parameters.contains("u_clothSheenColor") ||
            !parameters.contains("u_clothSheenRoughness") ||
            !parameters.contains("u_clothAnisotropy") ||
            !parameters.contains("u_clothAnisotropyCross") ||
            !parameters.contains("u_pbrFactors"))
        {
            throw std::runtime_error(
                "Cloth effective parameters are incomplete: " +
                std::string(materialInstancePath));
        }
        if (macros.contains("USE_PBR_MAP") &&
            macros.at("USE_PBR_MAP").get<double>() != 0.0)
        {
            throw std::runtime_error(
                "Cloth does not support metallic/roughness values from USE_PBR_MAP: " +
                std::string(materialInstancePath));
        }

        const auto& sheenColor = parameters.at("u_clothSheenColor");
        if (!sheenColor.is_array() || sheenColor.size() != 4)
        {
            throw std::runtime_error(
                "Cloth sheen color must be a four-component linear RGBA value: " +
                std::string(materialInstancePath));
        }
        for (const auto& component : sheenColor)
        {
            if (!IsFiniteClothValue(component) || component.get<double>() < 0.0 ||
                component.get<double>() > 1.0)
            {
                throw std::runtime_error(
                    "Cloth sheen color must be finite and within [0, 1]: " +
                    std::string(materialInstancePath));
            }
        }
        if (sheenColor[3].get<double>() != 1.0)
        {
            throw std::runtime_error(
                "Cloth sheen color alpha is reserved and must remain 1: " +
                std::string(materialInstancePath));
        }

        const auto& sheenRoughness = parameters.at("u_clothSheenRoughness");
        if (!IsFiniteClothValue(sheenRoughness) ||
            sheenRoughness.get<double>() < 0.02 ||
            sheenRoughness.get<double>() > 1.0)
        {
            throw std::runtime_error(
                "Cloth sheen roughness must be within [0.02, 1]: " +
                std::string(materialInstancePath));
        }

        const auto& anisotropy = parameters.at("u_clothAnisotropy");
        if (!IsFiniteClothValue(anisotropy) ||
            anisotropy.get<double>() < -1.0 ||
            anisotropy.get<double>() > 1.0)
        {
            throw std::runtime_error(
                "Cloth anisotropy must be within [-1, 1]: " +
                std::string(materialInstancePath));
        }

        const auto& anisotropyCross =
            parameters.at("u_clothAnisotropyCross");
        if (!IsFiniteClothValue(anisotropyCross) ||
            anisotropyCross.get<double>() < 0.0 ||
            anisotropyCross.get<double>() > 1.0)
        {
            throw std::runtime_error(
                "Cloth anisotropy cross must be within [0, 1]: " +
                std::string(materialInstancePath));
        }

        const auto& pbrFactors = parameters.at("u_pbrFactors");
        if (!pbrFactors.is_array() || pbrFactors.size() != 4)
        {
            throw std::runtime_error(
                "Cloth u_pbrFactors must be a four-component value: " +
                std::string(materialInstancePath));
        }
        for (const auto& component : pbrFactors)
        {
            if (!IsFiniteClothValue(component))
            {
                throw std::runtime_error(
                    "Cloth u_pbrFactors must be finite: " +
                    std::string(materialInstancePath));
            }
        }
        if (pbrFactors[0].get<double>() < 0.02 ||
            pbrFactors[0].get<double>() > 1.0 ||
            pbrFactors[1].get<double>() != 0.0 ||
            pbrFactors[2].get<double>() < 0.0 ||
            pbrFactors[2].get<double>() > 1.0)
        {
            throw std::runtime_error(
                "Cloth base PBR values require roughness [0.02, 1], metallic 0 and AO [0, 1]: " +
                std::string(materialInstancePath));
        }
    }

    void ValidateSubsurfaceEffectiveParameters(
        const nlohmann::json& effectiveMaterialInstanceJson,
        std::string_view materialInstancePath)
    {
        if (effectiveMaterialInstanceJson.at("shadingModel").get<std::string>() !=
            "Subsurface")
        {
            return;
        }

        const auto& parameters = effectiveMaterialInstanceJson.at("parameters");
        if (!parameters.contains("u_subsurfaceColor") ||
            !parameters.contains("u_opacity") ||
            !parameters.contains("u_specular") ||
            !parameters.contains("u_pbrFactors"))
        {
            throw std::runtime_error(
                "Subsurface effective parameters are incomplete: " +
                std::string(materialInstancePath));
        }

        const auto& subsurfaceColor = parameters.at("u_subsurfaceColor");
        if (!subsurfaceColor.is_array() || subsurfaceColor.size() != 4)
        {
            throw std::runtime_error(
                "Subsurface color must be a four-component linear RGBA value: " +
                std::string(materialInstancePath));
        }
        for (const auto& component : subsurfaceColor)
        {
            if (!IsFiniteClothValue(component) ||
                component.get<double>() < 0.0 ||
                component.get<double>() > 1.0)
            {
                throw std::runtime_error(
                    "Subsurface color must be finite and within [0, 1]: " +
                    std::string(materialInstancePath));
            }
        }
        if (subsurfaceColor[3].get<double>() != 1.0)
        {
            throw std::runtime_error(
                "Subsurface color alpha is reserved and must remain 1: " +
                std::string(materialInstancePath));
        }

        const auto isUnitValue = [](const nlohmann::json& value)
        {
            return IsFiniteClothValue(value) &&
                value.get<double>() >= 0.0 && value.get<double>() <= 1.0;
        };
        if (!isUnitValue(parameters.at("u_opacity")) ||
            !isUnitValue(parameters.at("u_specular")))
        {
            throw std::runtime_error(
                "Subsurface Opacity and Specular must be within [0, 1]: " +
                std::string(materialInstancePath));
        }

        const auto& pbrFactors = parameters.at("u_pbrFactors");
        if (!pbrFactors.is_array() || pbrFactors.size() != 4)
        {
            throw std::runtime_error(
                "Subsurface u_pbrFactors must be a four-component value: " +
                std::string(materialInstancePath));
        }
        for (const auto& component : pbrFactors)
        {
            if (!IsFiniteClothValue(component))
            {
                throw std::runtime_error(
                    "Subsurface u_pbrFactors must be finite: " +
                    std::string(materialInstancePath));
            }
        }
        if (!isUnitValue(pbrFactors[0]) || !isUnitValue(pbrFactors[1]) ||
            !isUnitValue(pbrFactors[2]))
        {
            throw std::runtime_error(
                "Subsurface u_pbrFactors requires roughness, metallic and AO within [0, 1]: " +
                std::string(materialInstancePath));
        }
    }
}
RenderMode MaterialInstanceValidator::ResolveRenderMode(
    const nlohmann::json& effectiveMaterialInstanceJson)
{
    if (!effectiveMaterialInstanceJson.contains("renderStates"))
    {
        return RenderMode::Opaque;
    }
    const auto& renderStatesJson =
        effectiveMaterialInstanceJson["renderStates"];
    const std::string renderMode =
        renderStatesJson.value("renderMode", std::string("Opaque"));
    if (renderMode == "Opaque")
    {
        return RenderMode::Opaque;
    }
    if (renderMode == "OpaqueClip")
    {
        return RenderMode::OpaqueClip;
    }
    if (renderMode == "ForwardOpaque")
    {
        return RenderMode::ForwardOpaque;
    }
    if (renderMode == "TransparentAlphaBlend")
    {
        return RenderMode::TransparentAlphaBlend;
    }
    if (renderMode == "TransparentAlphaBlendWriteDepth")
    {
        return RenderMode::TransparentAlphaBlendWriteDepth;
    }
    if (renderMode == "TransparentAdditive")
    {
        return RenderMode::TransparentAdditive;
    }
    if (renderMode == "ThinTranslucent")
    {
        return RenderMode::ThinTranslucent;
    }
    throw std::runtime_error("Unsupported renderMode: " + renderMode);
}

PassPipelineContractKey MaterialInstanceValidator::ResolveSurfacePipelineContractKey(
    const PassPipelineContractKey& passPipelineContractKey,
    RenderMode renderMode)
{
    PassPipelineContractKey resolvedContract = passPipelineContractKey;
    if (!RequiresTransparentDepthWrite(renderMode))
    {
        return resolvedContract;
    }

    if (!resolvedContract.depthTestEnable)
    {
        throw std::runtime_error(
            "TransparentAlphaBlendWriteDepth requires a depth-tested surface pass");
    }

    // 深度附件和 load/store 仍由 forwardTransparent pass 持有；这里只覆盖材质管线的
    // DepthWrite 固定状态，因此无需复制 RenderGraph pass 或修改环境配置。
    resolvedContract.depthWriteEnable = true;
    return resolvedContract;
}

MaterialInstanceBuildPlan MaterialInstanceValidator::BuildLoadPlan(
    std::string_view materialInstancePath,
    const PassPipelineContractKey& passPipelineContractKey,
    const nlohmann::json& materialInstanceJson,
    std::string_view materialPath,
    const nlohmann::json& materialJson,
    bool supportsDualSourceBlend,
    bool prerenderSkin,
    bool supportsTessellation)
{
    ValidateTerrainMigrationFields(materialInstanceJson, materialInstancePath);
    MaterialInstanceBuildPlan loadPlan;
    loadPlan.shaderVariantKey.shaderName =
        materialInstanceJson.at("shaderName").get<std::string>();
    loadPlan.shaderVariantKey.renderMode = ResolveRenderMode(materialInstanceJson);
    loadPlan.cullMode = ParseCullMode(materialInstanceJson);
    loadPlan.surfacePassPipelineContractKey = ResolveSurfacePipelineContractKey(
        passPipelineContractKey,
        loadPlan.shaderVariantKey.renderMode);
    const std::string shadingModel =
        materialInstanceJson.at("shadingModel").get<std::string>();
    ValidateClothEffectiveParameters(materialInstanceJson, materialInstancePath);
    ValidateSubsurfaceEffectiveParameters(materialInstanceJson, materialInstancePath);

    // RenderMode 决定 pass、混合和排序，ShadingModel 决定闭包数学；编辑器与
    // runtime 共用这组 renderer-independent 配对规则，pass 合同仍在下方单独校验。
    MaterialAssetValidator::ValidateRenderStateCombination(
        shadingModel,
        RenderModeToString(loadPlan.shaderVariantKey.renderMode),
        CullModeToString(loadPlan.cullMode),
        materialInstancePath);

    loadPlan.shaderVariantKey.shadingModelMacro =
        MaterialAssetUtils::ShadingModelToShaderDefine(shadingModel);
    loadPlan.shaderVariantKey.macros = ParseMaterialMacros(materialInstanceJson);
    // 地形细分是设备能力宏：材质只声明意图，最终值由引擎按设备能力写死，
    // 避免资产伪造能力导致 PATCH_LIST pipeline 与 shader 阶段不一致。
    if (HasMaterialMacroName(
            loadPlan.shaderVariantKey.macros,
            "VL_TERRAIN_TESSELLATION"))
    {
        const bool wantsTessellation = HasMaterialMacroValue(
            loadPlan.shaderVariantKey.macros,
            "VL_TERRAIN_TESSELLATION",
            "1");
        std::vector<std::string>& macros = loadPlan.shaderVariantKey.macros;
        macros.erase(
            std::remove_if(
                macros.begin(),
                macros.end(),
                [](const std::string& macro)
                {
                    const std::string_view view = macro;
                    const size_t separator = view.find('=');
                    const std::string_view name = TrimMaterialMacroToken(
                        separator == std::string_view::npos
                            ? view
                            : view.substr(0, separator));
                    return name == "VL_TERRAIN_TESSELLATION";
                }),
            macros.end());
        macros.push_back(
            wantsTessellation && supportsTessellation
                ? "VL_TERRAIN_TESSELLATION=1"
                : "VL_TERRAIN_TESSELLATION=0");
        macros = NormalizeMaterialMacros(std::move(macros));
    }
    // 预蒙皮是引擎拥有的变体维度：材质不能自行声明，离线/编辑器预览路径
    // 也走同一个 BuildLoadPlan，因此 flag 必须显式传入而不是读全局。
    if (HasMaterialMacroName(loadPlan.shaderVariantKey.macros, "VL_SKINNED_PRERENDERED"))
    {
        throw std::runtime_error(
            "VL_SKINNED_PRERENDERED is engine-owned and cannot be authored by a material: " +
            std::string(materialInstancePath));
    }
    if (prerenderSkin && HasMaterialMacroValue(
            loadPlan.shaderVariantKey.macros, "VL_SKINNED_MESH", "1"))
    {
        loadPlan.shaderVariantKey.macros.push_back("VL_SKINNED_PRERENDERED=1");
        loadPlan.shaderVariantKey.macros = NormalizeMaterialMacros(
            std::move(loadPlan.shaderVariantKey.macros));
    }
    const bool strandFactory = HasMaterialMacroValue(
        loadPlan.shaderVariantKey.macros, "VL_TRESSFX_STRANDS", "1");
    if (strandFactory)
    {
        // 探针与简单 PBR 共用发丝工厂；保留的 Hair ID 没有求值器，不能静默回退。
        if ((shadingModel != "Unlit" && shadingModel != "DefaultLit") ||
              loadPlan.shaderVariantKey.renderMode != RenderMode::TransparentAlphaBlendWriteDepth ||
            loadPlan.cullMode != vk::CullModeFlagBits::eNone ||
            !materialJson.contains("shaderEvaluation") ||
            HasMaterialMacroValue(loadPlan.shaderVariantKey.macros, "VL_SKINNED_MESH", "1") ||
            materialJson.value("features", nlohmann::json::object()).value("modifiesMeshPosition", false))
            throw std::runtime_error(
                "TressFXStrands requires composed Unlit or DefaultLit AlphaBlendWriteDepth two-sided material without skinning or WPO");
    }

    if (loadPlan.shaderVariantKey.renderMode == RenderMode::ThinTranslucent)
    {
        // 平台能力是运行时事实，由引擎独占该宏。禁止资产写入可避免内容数据伪造
        // 设备能力，也保证 shader variant 与最终 pipeline blend state 始终一致。
        if (HasMaterialMacroName(
                loadPlan.shaderVariantKey.macros,
                kThinTranslucentDualSourceMacro))
        {
            throw std::runtime_error(
                std::string(kThinTranslucentDualSourceMacro) + " is engine-owned and cannot be authored by a material: " +
                std::string(materialInstancePath));
        }
        loadPlan.shaderVariantKey.macros.push_back(
            supportsDualSourceBlend
                ? std::string(kThinTranslucentDualSourceMacro) + "=1"
                : std::string(kThinTranslucentDualSourceMacro) + "=0");
        loadPlan.shaderVariantKey.macros = NormalizeMaterialMacros(
            std::move(loadPlan.shaderVariantKey.macros));
    }

    loadPlan.blendMode = ResolveRenderModeBlendMode(
        loadPlan.shaderVariantKey.renderMode,
        supportsDualSourceBlend);
    loadPlan.materialFeatureKey = BuildMaterialFeatureKey(
        loadPlan.shaderVariantKey.renderMode,
        loadPlan.cullMode,
        materialJson);
    loadPlan.materialDescriptorSchema =
        VL::MaterialDescriptorSchema::Build(materialJson, materialPath);

    if (materialJson.contains("shaderEvaluation"))
    {
        VL::MaterialShaderCompileRequest request;
        request.shaderVariantKey = loadPlan.shaderVariantKey;
        request.pass = VL::MaterialPass::Base;
        request.features = loadPlan.materialFeatureKey;
        if (strandFactory)
            request.vertexFactoryKey = "TressFXStrands";
        if (HasMaterialMacroValue(loadPlan.shaderVariantKey.macros, "VL_SKINNED_MESH", "1"))
        {
            if (loadPlan.materialFeatureKey.modifiesMeshPosition)
                throw std::runtime_error("SkinnedMesh does not yet support material vertex displacement history");
            request.vertexFactoryKey = "SkinnedMesh";
            // 蒙皮需要独立 ShadowDepth，不能路由到只读静态 position 的公共阴影管线。
            loadPlan.materialFeatureKey.modifiesMeshPosition = true;
            request.features = loadPlan.materialFeatureKey;
        }
        request.source.materialSourcePath =
            MaterialAssetUtils::NormalizeShaderGlslRelativePath(
                materialPath);
        request.source.vertexEvaluationPath =
            materialJson.at("shaderEvaluation").at("vertex").get<std::string>();
        request.source.surfaceEvaluationPath =
            materialJson.at("shaderEvaluation").at("surface").get<std::string>();
        request.source.parameterIncludePath =
            BuildParameterIncludePath(materialPath, materialJson);
        loadPlan.baseShaderCompileRequest = std::move(request);
    }
    else if (HasMaterialMacroValue(loadPlan.shaderVariantKey.macros, "VL_SKINNED_MESH", "1"))
        throw std::runtime_error("SkinnedMesh requires composed shaderEvaluation");

    loadPlan.materialKey = BuildMaterialCacheKey(
        loadPlan.shaderVariantKey,
        loadPlan.materialFeatureKey,
        loadPlan.surfacePassPipelineContractKey,
        loadPlan.cullMode,
        loadPlan.blendMode);
    loadPlan.materialInstanceKey = BuildMaterialInstanceCacheKey(materialInstancePath);
    return loadPlan;
}

void MaterialInstanceValidator::Validate(
    std::string_view materialInstancePath,
    const nlohmann::json& materialInstanceJson,
    const VL::MaterialDescriptorSchema& descriptorSchema,
    const std::vector<ShaderBinding>& activeShaderBindings)
{
    const auto& shaderTextures = materialInstanceJson.contains("textures")
        ? materialInstanceJson["textures"]
        : nlohmann::json::object();
    descriptorSchema.ValidateInstanceValues(
        materialInstanceJson.at("parameters"),
        shaderTextures,
        activeShaderBindings,
        materialInstancePath);
}
