#include "indexer/InotifyWatchBudget.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>

namespace indexed {

namespace {

// The kernel's own default for max_user_watches is never below 8192
// (fs/notify/inotify/inotify_user.c); the fallback when the sysctl is unreadable.
constexpr size_t kKernelMinimumWatches = 8192;

}  // namespace

InotifyWatchBudget::InotifyWatchBudget(size_t limit) : limit_(limit) {}

size_t InotifyWatchBudget::FromSystemLimit() {
    std::ifstream in("/proc/sys/fs/inotify/max_user_watches");
    const std::string contents((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    return LimitFromSysctl(contents);
}

void InotifyWatchBudget::CapAt(size_t limit) {
    size_t current = limit_.load();
    while (limit < current && !limit_.compare_exchange_weak(current, limit)) {
    }
}

size_t InotifyWatchBudget::LimitFromSysctl(std::string_view sysctlContents) {
    while (!sysctlContents.empty() &&
           (sysctlContents.back() == '\n' || sysctlContents.back() == ' ')) {
        sysctlContents.remove_suffix(1);
    }
    uint64_t value = 0;
    const char* end = sysctlContents.data() + sysctlContents.size();
    const auto [ptr, ec] = std::from_chars(sysctlContents.data(), end, value);
    if (ec != std::errc() || ptr != end || value == 0) {
        value = kKernelMinimumWatches;
    }
    return static_cast<size_t>(value / 2);
}

bool InotifyWatchBudget::TryAcquire() {
    size_t current = inUse_.load();
    while (current < limit_.load()) {
        if (inUse_.compare_exchange_weak(current, current + 1)) {
            return true;
        }
    }
    return false;
}

void InotifyWatchBudget::Release(size_t count) {
    // Never below zero: a slot released twice would otherwise wrap inUse_
    // and lock every watcher out of the budget for good.
    size_t current = inUse_.load();
    while (!inUse_.compare_exchange_weak(current, current - std::min(count, current))) {
    }
}

size_t InotifyWatchBudget::Limit() const {
    return limit_.load();
}

size_t InotifyWatchBudget::InUse() const {
    return inUse_.load();
}

}  // namespace indexed
