#include "storage/IndexStore.h"

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>

namespace indexed {

namespace {

// True when `path` is pathPrefix itself or a true descendant of it
// (pathPrefix + "/" + anything). A bare prefix match ("/home/user2..."
// against "/home/user") must NOT count -- that's a sibling directory, not a
// descendant.
bool IsUnderPath(std::string_view path, std::string_view pathPrefix) {
    if (path == pathPrefix) {
        return true;
    }
    return path.size() > pathPrefix.size() && path.substr(0, pathPrefix.size()) == pathPrefix &&
           path[pathPrefix.size()] == '/';
}

}  // namespace

void IndexStore::BeginWrite() {
    size_t expectedEntries = 0;
    {
        std::shared_lock lock(mutex_);
        expectedEntries = pool_.Count();
    }
    std::lock_guard<std::mutex> lock(stagingMutex_);
    stagingPool_ = IndexPool();
    // Sized like the pool it will replace, so the staging pool's path index
    // isn't rehashed over and over at millions of entries.
    stagingPool_.Reserve(expectedEntries);
}

void IndexStore::AddEntry(const FileEntry& entry) {
    // WalkScanner fans the initial scan out across hardware_concurrency()
    // worker threads that each invoke this via the onEntry callback
    // concurrently, so stagingPool_ needs a lock. Searches never read the
    // staging pool, so it is its own lock, not the search mutex: a rebuild
    // doesn't stall searches.
    std::lock_guard<std::mutex> lock(stagingMutex_);
    stagingPool_.AddEntry(entry);
}

void IndexStore::EndWrite() {
    IndexPool previous;
    {
        std::lock_guard<std::mutex> stagingLock(stagingMutex_);
        std::unique_lock lock(mutex_);
        previous = std::move(pool_);
        pool_ = std::move(stagingPool_);
        stagingPool_ = IndexPool();
    }
    // `previous` is freed here, after the swap, not under the search lock.
}

void IndexStore::AbortWrite() {
    std::lock_guard<std::mutex> lock(stagingMutex_);
    stagingPool_ = IndexPool();
}

void IndexStore::ApplyAdd(const FileEntry& entry) {
    std::unique_lock lock(mutex_);
    pool_.AddEntry(entry);
}

void IndexStore::ApplyRemove(std::string_view path) {
    std::unique_lock lock(mutex_);
    auto found = pool_.FindByPath(path);
    if (found.has_value()) {
        pool_.MarkDeleted(*found);
    }
}

bool IndexStore::ApplyRename(std::string_view oldPath, std::string_view newPath) {
    std::unique_lock lock(mutex_);
    const std::optional<size_t> found = pool_.FindByPath(oldPath);
    if (!found.has_value()) {
        return false;
    }
    const IndexPool::EntryView old = pool_.GetEntry(*found);
    FileEntry entry;
    entry.path = std::string(newPath);
    const size_t slash = entry.path.find_last_of('/');
    entry.name = slash == std::string::npos ? entry.path : entry.path.substr(slash + 1);
    entry.size = old.size;
    entry.lastModified = old.lastModified;
    entry.attributes = old.attributes;
    pool_.MarkDeleted(*found);
    pool_.AddEntry(entry);
    return true;
}

void IndexStore::RemoveEntriesUnderPath(std::string_view pathPrefix) {
    std::unique_lock lock(mutex_);
    for (size_t i = 0; i < pool_.Count(); ++i) {
        if (pool_.IsDeleted(i)) {
            continue;
        }
        if (IsUnderPath(pool_.GetEntry(i).path, pathPrefix)) {
            pool_.MarkDeleted(i);
        }
    }
}

void IndexStore::LoadPool(IndexPool pool, uint64_t buildTimestampNs, uint64_t lastMonitorStopNs) {
    std::unique_lock lock(mutex_);
    pool_ = std::move(pool);
    buildTimestampNs_ = buildTimestampNs;
    lastMonitorStopNs_ = lastMonitorStopNs;
}

const IndexPool& IndexStore::GetPool() const {
    return pool_;
}

std::shared_mutex& IndexStore::GetSearchMutex() {
    return mutex_;
}

void IndexStore::SetBuildTimestamp(uint64_t nsSinceEpoch) {
    std::unique_lock lock(mutex_);
    buildTimestampNs_ = nsSinceEpoch;
}

uint64_t IndexStore::GetIndexAgeSeconds(uint64_t nowNs) const {
    if (nowNs <= buildTimestampNs_) {
        return 0;
    }
    return (nowNs - buildTimestampNs_) / 1'000'000'000ULL;
}

uint64_t IndexStore::GetBuildTimestamp() const {
    return buildTimestampNs_;
}

void IndexStore::SetLastMonitorStop(uint64_t nsSinceEpoch) {
    std::unique_lock lock(mutex_);
    lastMonitorStopNs_ = nsSinceEpoch;
}

uint64_t IndexStore::GetLastMonitorStop() const {
    return lastMonitorStopNs_;
}

}  // namespace indexed
