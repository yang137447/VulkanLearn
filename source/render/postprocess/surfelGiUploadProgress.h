#pragma once

#include <algorithm>
#include <cstdint>

namespace VL
{

struct SurfelGiUploadProgress
{
    static constexpr uint32_t BytesPerFrame = 64u * 1024u;
    uint32_t totalRows = 0;
    uint32_t submittedRows = 0;
    uint64_t lastSubmittedEpoch = 0;

    bool IsIdle(uint64_t completedEpoch) const
    {
        return completedEpoch >= lastSubmittedEpoch;
    }

    uint32_t NextRows(uint64_t completedEpoch, uint32_t rowBytes) const
    {
        if (!IsIdle(completedEpoch) || rowBytes == 0)
            return 0;
        return std::min(totalRows - submittedRows, BytesPerFrame / rowBytes);
    }

    void Confirm(uint32_t rows, uint64_t submittedEpoch)
    {
        submittedRows += rows;
        lastSubmittedEpoch = submittedEpoch;
    }

    bool Ready(uint64_t completedEpoch) const
    {
        return totalRows != 0 && totalRows == submittedRows && IsIdle(completedEpoch);
    }
};

} // namespace VL
