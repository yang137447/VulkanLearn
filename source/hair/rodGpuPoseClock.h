#pragma once

#include <algorithm>

namespace VL::Hair
{
struct RodGpuPoseClock
{
    double receivedSeconds = 0.0;
    double dispatchedSeconds = 0.0;
    double droppedSeconds = 0.0;

    double PoseSeconds() const
    {
        return dispatchedSeconds + droppedSeconds;
    }

    double DebtSeconds() const
    {
        return receivedSeconds - PoseSeconds();
    }

    double Receive(double delta, double maxDebt)
    {
        receivedSeconds += delta;
        const double dropped = std::max(0.0, DebtSeconds() - maxDebt);
        droppedSeconds += dropped;
        return dropped;
    }
};
}
