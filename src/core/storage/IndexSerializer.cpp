#include "storage/IndexSerializer.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "storage/Crc32.h"
#include "storage/EntryMeta.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <type_traits>

namespace indexed {

namespace {

constexpr uint32_t kMagic = 0x44584449;  // "IDXD", little-endian bytes 'I','D','X','D'.
constexpr uint16_t kVersion = 1;

// Header: u32 magic + u16 version + u64 timestamp + u64 entryCount + u32 crc32.
constexpr size_t kHeaderSize =
    sizeof(uint32_t) + sizeof(uint16_t) + sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint32_t);

// Per-entry disk record: u64 size + u64 lastModified + u32 attributes + u64 pathOffset +
// u32 pathLen + u16 nameStart.
constexpr size_t kEntryRecordSize = sizeof(uint64_t) + sizeof(uint64_t) + sizeof(uint32_t) +
                                    sizeof(uint64_t) + sizeof(uint32_t) + sizeof(uint16_t);

// Appends a fixed-width integer to buffer via a straightforward native-representation
// byte copy (no explicit endianness handling: target platforms are x86-64/aarch64
// Linux, both little-endian, per the format spec).
template <typename T>
void AppendValue(std::vector<char>& buffer, T value) {
    static_assert(std::is_trivially_copyable_v<T>,
                  "AppendValue requires a trivially copyable type");
    size_t offset = buffer.size();
    buffer.resize(offset + sizeof(T));
    std::memcpy(buffer.data() + offset, &value, sizeof(T));
}

// Reads a fixed-width integer out of buffer at *offset, advancing it. Returns false
// (leaving value untouched) if the buffer doesn't have enough remaining bytes, so
// truncated/corrupt files are reported as a clean load failure instead of an
// out-of-bounds read.
template <typename T>
bool ReadValue(const std::vector<char>& buffer, size_t& offset, T& value) {
    if (offset + sizeof(T) > buffer.size()) {
        return false;
    }
    std::memcpy(&value, buffer.data() + offset, sizeof(T));
    offset += sizeof(T);
    return true;
}

// Without a bound, a file could make the root helper use up the machine's
// memory: at no cost in disk space if it is sparse, or by unpacking into many
// times its own size.
uint64_t DefaultMaxMemoryBytes() {
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pages <= 0 || pageSize <= 0) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(pages) * static_cast<uint64_t>(pageSize) / 2;
}

}  // namespace

std::vector<char> IndexSerializer::Serialize(const IndexPool& pool, uint64_t buildTimestampNs,
                                             uint64_t lastMonitorStopNs) {
    const std::vector<EntryMeta>& meta = pool.Meta();
    const std::vector<char>& pathPool = pool.PathPool();

    // The on-disk record has no deleted flag, so tombstones are dropped here
    // (and their path bytes compacted away) rather than written as live
    // entries that Load would resurrect.
    uint64_t liveCount = 0;
    uint64_t livePathBytes = 0;
    for (const EntryMeta& entry : meta) {
        if (entry.deleted == 0) {
            ++liveCount;
            livePathBytes += entry.pathLen;
        }
    }

    std::vector<char> body;
    body.reserve(sizeof(uint64_t) + livePathBytes + liveCount * kEntryRecordSize +
                 sizeof(uint64_t));

    AppendValue(body, livePathBytes);
    for (const EntryMeta& entry : meta) {
        if (entry.deleted == 0) {
            const auto begin = pathPool.begin() + static_cast<std::ptrdiff_t>(entry.pathOffset);
            body.insert(body.end(), begin, begin + entry.pathLen);
        }
    }

    uint64_t pathOffset = 0;
    for (const EntryMeta& entry : meta) {
        if (entry.deleted != 0) {
            continue;
        }
        AppendValue(body, entry.size);
        AppendValue(body, entry.lastModified);
        AppendValue(body, entry.attributes);
        AppendValue(body, pathOffset);
        AppendValue(body, entry.pathLen);
        AppendValue(body, entry.nameStart);
        pathOffset += entry.pathLen;
    }

    AppendValue(body, lastMonitorStopNs);

    const uint32_t crc = Crc32(std::string_view(body.data(), body.size()));

    std::vector<char> bytes;
    bytes.reserve(kHeaderSize + body.size());
    AppendValue(bytes, kMagic);
    AppendValue(bytes, kVersion);
    AppendValue(bytes, buildTimestampNs);
    AppendValue(bytes, liveCount);
    AppendValue(bytes, crc);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

bool IndexSerializer::Save(const std::string& filepath, const IndexPool& pool,
                           uint64_t buildTimestampNs, uint64_t lastMonitorStopNs) {
    return WriteFileAtomically(filepath, Serialize(pool, buildTimestampNs, lastMonitorStopNs));
}

bool IndexSerializer::WriteFileAtomically(const std::string& filepath,
                                          const std::vector<char>& bytes) {
    // Write to a sibling temp file and fsync+rename it over filepath rather than
    // truncating filepath in place: rename() is atomic on the same filesystem, so a
    // crash or power loss mid-write leaves either the old index or the new one intact,
    // never a truncated/partial file in filepath's place.
    const std::string tempPath = filepath + ".tmp";
    // Owner-only, whatever the umask or a leftover temp file's mode: an index
    // made while elevated holds names from folders only root can read
    // (docs/adr/0018).
    const int fd = open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                        S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return false;
    }
    bool written = fchmod(fd, S_IRUSR | S_IWUSR) == 0;
    for (size_t offset = 0; written && offset < bytes.size();) {
        const ssize_t n = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        written = n > 0;
        offset += written ? static_cast<size_t>(n) : 0;
    }
    written = written && fsync(fd) == 0;
    written = close(fd) == 0 && written;
    if (!written) {
        std::remove(tempPath.c_str());
        return false;
    }

    if (std::rename(tempPath.c_str(), filepath.c_str()) != 0) {
        std::remove(tempPath.c_str());
        return false;
    }

    // The rename is only durable once the directory entry naming the new file
    // is on disk too; without this a crash can still lose the replacement.
    std::string dirPath = std::filesystem::path(filepath).parent_path().string();
    if (dirPath.empty()) {
        dirPath = ".";
    }
    const int dirFd = open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) {
        return false;
    }
    const bool dirSynced = fsync(dirFd) == 0;
    close(dirFd);
    return dirSynced;
}

IndexSerializer::LoadResult IndexSerializer::Load(const std::string& filepath) {
    return Load(filepath, DefaultMaxMemoryBytes());
}

IndexSerializer::LoadResult IndexSerializer::Load(const std::string& filepath,
                                                  uint64_t maxMemoryBytes) {
    try {
        return LoadChecked(filepath, maxMemoryBytes);
    } catch (const std::bad_alloc&) {
        return {};  // no memory for it now: a rescan replaces it
    }
}

IndexSerializer::LoadResult IndexSerializer::LoadChecked(const std::string& filepath,
                                                         uint64_t maxMemoryBytes) {
    std::ifstream in(filepath, std::ios::binary | std::ios::ate);
    if (!in) {
        return {};
    }

    const std::streamoff fileSize = in.tellg();
    // The file and a copy of its paths are in memory at the same time.
    if (fileSize < 0 || static_cast<uint64_t>(fileSize) > maxMemoryBytes / 2) {
        return {};
    }
    in.seekg(0, std::ios::beg);

    std::vector<char> buffer(static_cast<size_t>(fileSize));
    if (!buffer.empty() && !in.read(buffer.data(), fileSize)) {
        return {};
    }

    size_t offset = 0;
    uint32_t magic = 0;
    uint16_t version = 0;
    uint64_t buildTimestampNs = 0;
    uint64_t entryCount = 0;
    uint32_t crc = 0;
    if (!ReadValue(buffer, offset, magic) || !ReadValue(buffer, offset, version) ||
        !ReadValue(buffer, offset, buildTimestampNs) || !ReadValue(buffer, offset, entryCount) ||
        !ReadValue(buffer, offset, crc)) {
        return {};
    }
    if (magic != kMagic || version != kVersion) {
        return {};
    }

    const std::string_view payload(buffer.data() + offset, buffer.size() - offset);
    if (Crc32(payload) != crc) {
        return {};
    }

    uint64_t pathPoolSize = 0;
    if (!ReadValue(buffer, offset, pathPoolSize)) {
        return {};
    }
    if (pathPoolSize > buffer.size() - offset) {
        return {};
    }
    std::vector<char> pathPool(buffer.begin() + static_cast<std::ptrdiff_t>(offset),
                               buffer.begin() + static_cast<std::ptrdiff_t>(offset + pathPoolSize));
    offset += pathPoolSize;

    // The file is untrusted input (the root helper parses a file the user
    // controls, docs/adr/0008): every field is checked against what the
    // buffer actually holds before it is used, not just covered by the CRC.
    if (entryCount > (buffer.size() - offset) / kEntryRecordSize) {
        return {};
    }
    std::vector<EntryMeta> meta;
    meta.reserve(entryCount);
    // Each entry has path bytes of its own. Entries sharing them would let a
    // small file unpack into one lowercase name each, gigabytes in all.
    uint64_t pathBytesLeft = pathPoolSize;
    for (uint64_t i = 0; i < entryCount; ++i) {
        EntryMeta entry;
        if (!ReadValue(buffer, offset, entry.size) ||
            !ReadValue(buffer, offset, entry.lastModified) ||
            !ReadValue(buffer, offset, entry.attributes) ||
            !ReadValue(buffer, offset, entry.pathOffset) ||
            !ReadValue(buffer, offset, entry.pathLen) ||
            !ReadValue(buffer, offset, entry.nameStart)) {
            return {};
        }
        if (entry.pathOffset > pathPoolSize || entry.pathLen > pathPoolSize - entry.pathOffset ||
            entry.nameStart > entry.pathLen || entry.pathLen > pathBytesLeft) {
            return {};
        }
        pathBytesLeft -= entry.pathLen;
        meta.push_back(entry);
    }

    uint64_t lastMonitorStopNs = 0;
    if (!ReadValue(buffer, offset, lastMonitorStopNs)) {
        return {};
    }

    if (offset != buffer.size()) {
        return {};
    }
    std::vector<char>().swap(buffer);  // free it before the pool is built
    if (IndexPool::MemoryToLoad(meta, pathPool) > maxMemoryBytes) {
        return {};
    }

    LoadResult result;
    result.success = true;
    result.pool = IndexPool::LoadFromPathPool(std::move(meta), std::move(pathPool));
    result.buildTimestampNs = buildTimestampNs;
    result.lastMonitorStopNs = lastMonitorStopNs;
    return result;
}

}  // namespace indexed
