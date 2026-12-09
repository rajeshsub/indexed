#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace indexed {

// Attribute bitfield for FileEntry::attributes / EntryMeta::attributes.
enum FileAttribute : uint32_t {
    kAttrDirectory = 1u << 0,
    kAttrSymlink = 1u << 1,
    kAttrHidden = 1u << 2,
};

struct FileEntry {
    std::string name;  // basename only
    std::string path;  // full absolute path
    uint64_t size = 0;
    uint64_t lastModified = 0;  // nanoseconds since Unix epoch (statx stx_mtime-derived)
    uint32_t attributes = 0;    // bitfield: see FileAttribute
};

using ScanCallback = std::function<void(const FileEntry&)>;
using ProgressCallback = std::function<void(uint64_t filesFound, const std::string& currentDir)>;

struct ScanOptions {
    std::vector<std::string> rootPaths;
    std::vector<std::string> excludedPaths;
    // True: the roots are the user's selection and are always walked. False:
    // a root is walked only where a walk from its parent would enter it
    // (docs/adr/0017), as for a folder moved in while monitoring.
    bool rootsAreSelected = true;
};

// Implemented by WalkScanner (M3). Declared now so storage/ and future
// callers can depend on FileEntry without waiting on the M3 implementation.
class IFileSystemScanner {
public:
    virtual ~IFileSystemScanner() = default;
    virtual bool FastScanAvailable(const std::string& root) const = 0;
    virtual void Scan(const ScanOptions& options, ScanCallback onEntry, ProgressCallback onProgress,
                      const std::atomic<bool>& cancelToken) = 0;
    // Stats exactly one path (a directory is not walked) and returns its
    // entry, or nullopt if it is missing, inaccessible or a symlink (the
    // no-follow-symlinks policy, docs/adr/0002). Live monitoring uses this to
    // turn a bare changed path into an index entry.
    virtual std::optional<FileEntry> StatPath(const std::string& path) const = 0;
};

}  // namespace indexed
