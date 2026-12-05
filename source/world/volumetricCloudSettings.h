#pragma once

#include <cmath>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace VL
{
struct VolumetricCloudSettings
{
    float baseKm = 1.8f;
    float thicknessKm = 1.2f;
    float coverage = 0.0f;
    float extinctionPerKm = 3.0f;
    bool groundShadows = false;
};

inline VolumetricCloudSettings ReadVolumetricCloudSettings(const nlohmann::json& atmosphere)
{
    if (!atmosphere.contains("clouds"))
        return {};
    const auto& clouds = atmosphere.at("clouds");
    if (!clouds.is_object())
        throw std::invalid_argument("atmosphere.clouds must be an object");
    if (clouds.contains("groundShadows") && !clouds.at("groundShadows").is_boolean())
        throw std::invalid_argument("atmosphere.clouds.groundShadows must be boolean");
    const auto number = [&](const char* key, float fallback, float minimum, float maximum)
    {
        if (!clouds.contains(key))
            return fallback;
        const auto& node = clouds.at(key);
        const float value = node.is_number() ? node.get<float>() : -1.0f;
        if (!std::isfinite(value) || value < minimum || value > maximum)
            throw std::invalid_argument(std::string("Invalid atmosphere.clouds.") + key);
        return value;
    };
    return {number("baseKm", 1.8f, 0.1f, 12.0f), number("thicknessKm", 1.2f, 0.1f, 6.0f),
        number("coverage", 0.0f, 0.0f, 1.0f), number("extinctionPerKm", 3.0f, 0.0f, 16.0f),
        clouds.value("groundShadows", false)};
}
}
