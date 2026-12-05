#include "world/skyAtmosphereSettings.h"

#include <array>
#include <iostream>

int main()
{
    constexpr double degrees = 57.29577951308232;
    struct Case
    {
        int day;
        double hour;
        std::array<double, 5> reference;
    };
    const Case cases[] = {
        {14, 14, {24.62734, 211.71060, 31.78496, 142.67759, 0.25298}},
        {23, 19, {-25.15826, 258.03642, 29.59497, 75.94011, 0.99824}},
        {29, 22, {-60.96070, 285.72620, -16.77256, 80.86790, 0.58601}}
    };
    for (const auto& entry : cases)
    {
        const VL::CelestialSite site{2026, 12, entry.day, 35.0, 0.0};
        const auto state = VL::ResolveCelestialState(site, entry.hour, 0);
        const auto wrapped = VL::ResolveCelestialState({2026, 12, entry.day - 1, 35.0, 0.0}, entry.hour, 1);
        const std::array<double, 5> actual{state.sunElevation * degrees, state.sunAzimuth * degrees,
            std::asin(state.moonDirection.y()) * degrees,
            std::atan2(state.moonDirection.x(), state.moonDirection.z()) * degrees, state.illuminatedFraction};
        for (size_t channel = 0; channel < actual.size(); ++channel)
        {
            const double delta = actual[channel] - entry.reference[channel];
            const double error = channel == 1 || channel == 3 ? std::abs(std::remainder(delta, 360.0)) : std::abs(delta);
            std::cout << error << (channel + 1 == actual.size() ? '\n' : ' ');
            if (!(error <= (channel == 4 ? 0.002 : 0.03)))
                return 1;
        }
        if (!state.moonDirection.isApprox(wrapped.moonDirection) || state.sunElevation != wrapped.sunElevation)
            return 2;
    }
    return 0;
}
