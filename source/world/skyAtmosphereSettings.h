#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>
#include <Eigen/Core>
#include <nlohmann/json.hpp>
#include "world/volumetricCloudSettings.h"

namespace VL
{
struct CelestialSite
{
    int year;
    int month;
    int day;
    double latitude;
    double longitude;
};

struct CelestialState
{
    float sunElevation;
    float sunAzimuth;
    float sunRadius;
    Eigen::Vector3f moonDirection;
    float moonRadius;
    Eigen::Vector3f moonToSun;
    float moonLux;
    float illuminatedFraction;
    Eigen::Matrix3f equatorialToWorld;
};

CelestialState ResolveCelestialState(const CelestialSite& site, double hours, int dayOffset);

struct SkyAtmosphereSettings
{
    float elevation;
    float azimuth;
    bool multiScattering;
    bool lighting;
    bool aerialPerspective;
    std::optional<double> timeOfDayHours;
    double latitudeRadians = 0.0;
    std::optional<CelestialSite> celestialSite;
    bool nightSky = true;
    VolumetricCloudSettings clouds;
};

inline void ResolveSkyAtmosphereSolarTime(SkyAtmosphereSettings& settings, double hours, double latitude)
{
    const double hourAngle = (hours - 12.0) * 0.2617993877991494;
    const double meridian = std::cos(hourAngle);
    const double east = -std::sin(hourAngle);
    const double north = -std::sin(latitude) * meridian;
    settings.elevation = static_cast<float>(std::atan2(std::cos(latitude) * meridian, std::hypot(east, north)));
    settings.azimuth = static_cast<float>(std::atan2(east, north));
}

inline float SkyAtmosphereAltitudeKm(float worldHeightCm)
{
    return std::clamp(worldHeightCm * 1.0e-5f, 0.0f, 100.0f);
}

inline SkyAtmosphereSettings ReadSkyAtmosphereSettings(const nlohmann::json& environment)
{
    const auto settings = environment.value("atmosphere", nlohmann::json::object());
    if (!settings.is_object())
        throw std::invalid_argument("atmosphere must be an object");
    for (const char* name : {"multiScattering", "lighting", "aerialPerspective", "nightSky"})
        if (settings.contains(name) && !settings.at(name).is_boolean())
            throw std::invalid_argument(std::string("atmosphere.") + name + " must be boolean");
    const auto angle = [&](const char* name, float fallback, float maximum)
    {
        if (!settings.contains(name))
            return fallback;
        const auto& value = settings.at(name);
        if (!value.is_number() || !std::isfinite(value.get<float>()) ||
            std::abs(value.get<float>()) > maximum)
            throw std::invalid_argument(std::string("Invalid atmosphere angle: ") + name);
        return value.get<float>();
    };
    constexpr float radiansPerDegree = 0.017453292519943295f;
    SkyAtmosphereSettings result{0.0f, 0.0f, settings.value("multiScattering", false),
        settings.value("lighting", false), settings.value("aerialPerspective", false)};
    result.nightSky = settings.value("nightSky", true);
    result.clouds = ReadVolumetricCloudSettings(settings);
    if (!settings.contains("timeOfDayHours"))
    {
        if (settings.contains("latitudeDegrees") || settings.contains("longitudeDegrees") || settings.contains("utcDate"))
            throw std::invalid_argument("atmosphere location and date require timeOfDayHours");
        result.elevation = angle("sunElevationDegrees", 45.0f, 90.0f) * radiansPerDegree;
        result.azimuth = angle("sunAzimuthDegrees", 0.0f, 180.0f) * radiansPerDegree;
        return result;
    }
    if (settings.contains("sunElevationDegrees") || settings.contains("sunAzimuthDegrees"))
        throw std::invalid_argument("atmosphere.timeOfDayHours cannot be mixed with explicit sun angles");
    const auto& time = settings.at("timeOfDayHours");
    const double hours = time.is_number() ? time.get<double>() : -1.0;
    if (!std::isfinite(hours) || hours < 0.0 || hours >= 24.0)
        throw std::invalid_argument("atmosphere.timeOfDayHours must be in [0, 24)");

    result.timeOfDayHours = hours;
    const double latitude = angle("latitudeDegrees", 35.0f, 90.0f);
    result.latitudeRadians = latitude * 0.017453292519943295;
    if (settings.contains("utcDate"))
    {
        const auto& value = settings.at("utcDate");
        if (!value.is_string() || !settings.contains("longitudeDegrees"))
            throw std::invalid_argument("atmosphere.utcDate requires YYYY-MM-DD and longitudeDegrees");
        const auto date = value.get<std::string>();
        if (date.size() != 10 || date[4] != '-' || date[7] != '-' ||
            date.substr(0, 4).find_first_not_of("0123456789") != std::string::npos ||
            date.substr(5, 2).find_first_not_of("0123456789") != std::string::npos ||
            date.substr(8, 2).find_first_not_of("0123456789") != std::string::npos)
            throw std::invalid_argument("atmosphere.utcDate requires YYYY-MM-DD");
        const int year = std::stoi(date.substr(0, 4));
        const int month = std::stoi(date.substr(5, 2));
        const int day = std::stoi(date.substr(8, 2));
        constexpr int monthDays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
        if (year < 1900 || year > 2100 || month < 1 || month > 12 ||
            day < 1 || day > monthDays[month - 1] + (leap && month == 2 ? 1 : 0))
            throw std::invalid_argument("atmosphere.utcDate must be a valid date in 1900–2100");
        result.celestialSite = CelestialSite{year, month, day, latitude, angle("longitudeDegrees", 0, 180)};
        return result;
    }
    if (settings.contains("longitudeDegrees"))
        throw std::invalid_argument("atmosphere.longitudeDegrees requires utcDate");
    ResolveSkyAtmosphereSolarTime(result, hours, result.latitudeRadians);
    return result;
}

inline Eigen::Vector3f SkyAtmosphereSunDirection(const SkyAtmosphereSettings& settings)
{
    const float horizontal = std::cos(settings.elevation);
    return {horizontal * std::sin(settings.azimuth), std::sin(settings.elevation),
        horizontal * std::cos(settings.azimuth)};
}

inline Eigen::Vector3f SkyAtmosphereGroundTransmittance(float sunUp)
{
    if (sunUp < 0.0f)
        return Eigen::Vector3f::Zero();
    constexpr double groundKm = 6360.0;
    constexpr double topKm = 6460.0;
    constexpr double topDelta = (topKm - groundKm) * (topKm + groundKm);
    const double projection = groundKm * sunUp;
    const double step = topDelta / (std::sqrt(projection * projection + topDelta) + projection) / 512.0;
    double rayleigh = 0.0;
    double mie = 0.0;
    for (int sample = 0; sample < 512; ++sample)
    {
        const double distance = (sample + 0.5) * step;
        const double delta = distance * (distance + 2.0 * projection);
        const double altitude = delta / (std::sqrt(groundKm * groundKm + delta) + groundKm);
        rayleigh += std::exp(-altitude / 8.0);
        mie += std::exp(-altitude / 1.2);
    }
    return (-step * (Eigen::Array3d(0.005802, 0.013558, 0.033100) * rayleigh + 0.004440 * mie))
        .exp().cast<float>().matrix();
}
}
