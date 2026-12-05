#include "world/skyAtmosphereSettings.h"

#include <astronomy.h>

namespace VL
{
CelestialState ResolveCelestialState(const CelestialSite& site, double hours, int dayOffset)
{
    constexpr double radians = 0.017453292519943295;
    auto time = Astronomy_AddDays(Astronomy_MakeTime(site.year, site.month, site.day, 0, 0, 0.0),
        dayOffset + hours / 24.0);
    const auto observer = Astronomy_MakeObserver(site.latitude, site.longitude, 0.0);
    const auto sun = Astronomy_Equator(BODY_SUN, &time, observer, EQUATOR_OF_DATE, ABERRATION);
    const auto moon = Astronomy_Equator(BODY_MOON, &time, observer, EQUATOR_OF_DATE, ABERRATION);
    const auto illumination = Astronomy_Illumination(BODY_MOON, time);
    if (sun.status != ASTRO_SUCCESS || moon.status != ASTRO_SUCCESS || illumination.status != ASTRO_SUCCESS)
        throw std::runtime_error("Could not resolve atmosphere celestial ephemeris");

    const auto horizontal = [&](const astro_equatorial_t& equatorial)
    {
        return Astronomy_Horizon(&time, observer, equatorial.ra, equatorial.dec, REFRACTION_NONE);
    };
    const auto direction = [](const astro_horizon_t& horizon)
    {
        const double elevation = horizon.altitude * radians;
        const double azimuth = horizon.azimuth * radians;
        return Eigen::Vector3f(static_cast<float>(std::cos(elevation) * std::sin(azimuth)),
            static_cast<float>(std::sin(elevation)), static_cast<float>(std::cos(elevation) * std::cos(azimuth)));
    };
    const auto sunHorizon = horizontal(sun);
    const auto moonDirection = direction(horizontal(moon));
    auto relative = sun.vec;
    relative.x -= moon.vec.x;
    relative.y -= moon.vec.y;
    relative.z -= moon.vec.z;
    const auto moonToSunEquatorial = Astronomy_EquatorFromVector(relative);
    const auto moonToSun = direction(horizontal(moonToSunEquatorial));
    const float phase = 0.5f * (1.0f - std::clamp(moonDirection.dot(moonToSun), -1.0f, 1.0f));
    const double moonLux = 0.26 * std::pow(10.0, -0.4 * (illumination.mag + 12.73));
    const auto rotation = Astronomy_Rotation_EQJ_HOR(&time, observer);
    if (rotation.status != ASTRO_SUCCESS)
        throw std::runtime_error("Could not resolve local orientation for the star catalog");
    Eigen::Matrix3f equatorialToWorld;
    for (int axis = 0; axis < 3; ++axis)
    {
        const auto horizontal = Astronomy_RotateVector(rotation,
            {ASTRO_SUCCESS, double(axis == 0), double(axis == 1), double(axis == 2), time});
        equatorialToWorld.col(axis) = Eigen::Vector3f(
            static_cast<float>(-horizontal.y), static_cast<float>(horizontal.z), static_cast<float>(horizontal.x));
    }
    return {static_cast<float>(sunHorizon.altitude * radians),
        static_cast<float>(sunHorizon.azimuth * radians),
        static_cast<float>(std::asin(695700.0 / (sun.dist * KM_PER_AU))), moonDirection,
        static_cast<float>(std::asin(1737.4 / (moon.dist * KM_PER_AU))), moonToSun,
        static_cast<float>(moonLux), phase, equatorialToWorld};
}
}
