#include "indexer/ReindexSchedule.h"

#include <limits>

namespace indexed {

uint64_t StaleThresholdSeconds(int reindexIntervalHours) {
    if (reindexIntervalHours <= 0) {
        return std::numeric_limits<uint64_t>::max();
    }
    constexpr uint64_t kSecondsPerHour = 3600;
    return static_cast<uint64_t>(reindexIntervalHours) * kSecondsPerHour;
}

bool IsReindexDue(uint64_t indexAgeSeconds, int reindexIntervalHours) {
    if (reindexIntervalHours <= 0) {
        return false;
    }
    return indexAgeSeconds >= StaleThresholdSeconds(reindexIntervalHours);
}

}  // namespace indexed
