#pragma once

#include <cstdint>

namespace indexed {

// The Automatic Reindex setting (Settings::ReindexIntervalHours): 0 means
// "Manual only", otherwise a full rebuild is due once the index is that many
// hours old. Used at startup (load the saved index or rescan) and, while the
// app keeps running, by the GUI's and the helper's periodic checks
// (docs/adr/0015).

// Age in seconds past which a saved index counts as stale. "Manual only"
// never goes stale.
uint64_t StaleThresholdSeconds(int reindexIntervalHours);

// True when an index of `indexAgeSeconds` is due for its automatic rebuild.
bool IsReindexDue(uint64_t indexAgeSeconds, int reindexIntervalHours);

}  // namespace indexed
