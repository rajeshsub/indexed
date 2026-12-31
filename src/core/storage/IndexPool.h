#pragma once

#include <absl/container/flat_hash_map.h>

#include "indexer/IFileSystemScanner.h"
#include "storage/EntryMeta.h"
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace indexed {

// ASCII case-fold: 'A'-'Z' -> 'a'-'z', all other bytes (including UTF-8
// continuation bytes, always >= 0x80) pass through unchanged. Used to build
// IndexPool's nameLowerPool, and reused by SearchEngine (M2) to fold path
// text and query text on the fly for matchPath/case-insensitive search,
// since there is no precomputed pathLower pool (docs/adr/0006 defers it,
// matching winindex's own pathLower deferral).
std::string CaseFoldAscii(std::string_view text);

// Byte offset + length of one token within the text it was tokenized from.
// Offsets/lengths only (no string_view) so a span set stays valid to cache
// against a stable backing buffer and later reapply against a *different*
// string that has byte-identical layout at those offsets -- e.g. an
// entry's name vs. its nameLower, since CaseFoldAscii is a 1:1
// byte-length/position-preserving ASCII map that never touches the four
// separator characters (docs/adr/0012-cached-name-token-spans.md).
struct TokenSpan {
    uint32_t offset = 0;
    uint32_t length = 0;
};

bool operator==(const TokenSpan& a, const TokenSpan& b);

// Same splitting rules as TokenMatcher::Tokenize (space/underscore/hyphen/
// period separators, no empty tokens), but returns byte offset/length spans
// instead of string_views. Lives here (not TokenMatcher.h) because IndexPool
// is the sole caller, needing it to populate its own name-token-span cache
// at AddEntry/LoadFromPathPool time -- see docs/adr/0012.
std::vector<TokenSpan> TokenizeToSpans(std::string_view text);

// Slices `text` at each span in `spans` (in order), writing the resulting
// string_views into `out`. `out` is cleared first; its existing capacity is
// reused (same reused-buffer contract as TokenMatcher::TokenizeInto).
void ApplyTokenSpans(std::string_view text, std::span<const TokenSpan> spans,
                     std::vector<std::string_view>& out);

// Flat-pool in-memory index layout (docs/adr/0006-pool-based-index-layout.md):
// name/path strings live in two contiguous byte pools instead of per-entry
// heap allocations, so a sequential search scan stays cache-resident instead
// of chasing scattered pointers. nameLowerPool is never persisted to disk --
// LoadFromPathPool rebuilds it from pathPool via ASCII case-fold.
class IndexPool {
public:
    struct EntryView {
        std::string_view name;
        std::string_view nameLower;
        std::string_view path;
        uint64_t size = 0;
        uint64_t lastModified = 0;
        uint32_t attributes = 0;
        // Cached token spans for `name`/`nameLower` (docs/adr/0012), same
        // splitting rules as TokenMatcher::Tokenize: a name with no
        // separators is one span covering the whole name; a
        // separators-only (or empty) name is zero spans.
        std::span<const TokenSpan> nameTokenSpans;
    };

    using PathHash = uint64_t (*)(std::string_view path);

    IndexPool() = default;
    // Uses `pathHash` for the path index instead of abseil's hash: tests
    // pass a deliberately colliding one to exercise the collision list.
    explicit IndexPool(PathHash pathHash) : pathHash_(pathHash) {}

    // Appends entry to the pools. Removal only marks an entry (MarkDeleted);
    // WithoutDeleted copies the rest. A live entry
    // already at the same path is marked deleted: the newest one wins.
    void AddEntry(const FileEntry& entry);

    size_t Count() const;
    // Reserves room for `entries` entries' fixed-size records and path index.
    void Reserve(size_t entries);
    EntryView GetEntry(size_t index) const;

    void MarkDeleted(size_t index);
    // Marks every live entry at one of `folders` or beneath it as deleted.
    void MarkDeletedUnder(const std::vector<std::string>& folders);
    bool IsDeleted(size_t index) const;
    size_t DeletedCount() const;
    // A copy holding only the live entries, in the same order.
    IndexPool WithoutDeleted() const;

    // The live (not deleted) entry at exactly `path`, if any. Constant time
    // through an in-memory path index (docs/adr/0016-in-memory-path-index.md):
    // every live change looks a path up, and a scan per change over millions
    // of entries held the writer lock long enough to stall searches.
    std::optional<size_t> FindByPath(std::string_view path) const;

    const std::vector<EntryMeta>& Meta() const;
    const std::vector<char>& PathPool() const;
    const std::vector<char>& NameLowerPool() const;

    // About how much memory LoadFromPathPool would take at its peak, to refuse
    // a file whose contents unpack into far more than their own size.
    static uint64_t MemoryToLoad(const std::vector<EntryMeta>& meta,
                                 const std::vector<char>& pathPool);

    // Reconstructs a pool from serialized meta + pathPool (as IndexSerializer::Load
    // does), rebuilding nameLowerPool since it is never persisted on disk.
    static IndexPool LoadFromPathPool(std::vector<EntryMeta> meta, std::vector<char> pathPool);

private:
    std::vector<EntryMeta> meta_;
    size_t deletedCount_ = 0;
    std::vector<char> nameLowerPool_;
    std::vector<char> pathPool_;

    // Flat pool of name-token spans shared across every entry (docs/adr/0012),
    // in-memory only like nameLowerPool_ -- never persisted, rebuilt in
    // LoadFromPathPool. nameTokenStart_/nameTokenCount_ index into it,
    // parallel to meta_ (not folded into EntryMeta itself: that struct is
    // the on-disk record and this cache never touches disk).
    std::vector<TokenSpan> nameTokenSpans_;
    std::vector<uint32_t> nameTokenStart_;
    std::vector<uint16_t> nameTokenCount_;

    // Path index (docs/adr/0016), in-memory only and rebuilt on load: hash of
    // a live entry's path -> its index. Keyed by the hash rather than the
    // path so it holds no second copy of the path pool. Two live paths whose
    // hashes collide can't share a slot, so the later one goes in
    // collidedEntries_ and FindByPath falls back to scanning that (in
    // practice empty) list.
    static uint64_t DefaultPathHash(std::string_view path);
    PathHash pathHash_ = &DefaultPathHash;
    absl::flat_hash_map<uint64_t, uint32_t> liveIndexByPathHash_;
    std::vector<uint32_t> collidedEntries_;

    void IndexLivePath(size_t index);
    void UnindexLivePath(size_t index);
    // The same, with the path's hash already computed (hash once per call).
    std::optional<size_t> FindByHashedPath(std::string_view path, uint64_t hash) const;
    void UnindexHashedPath(size_t index, uint64_t hash);
    std::string_view PathAt(size_t index) const;
};

}  // namespace indexed
