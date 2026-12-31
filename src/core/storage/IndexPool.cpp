#include "storage/IndexPool.h"

#include <absl/hash/hash.h>

#include "settings/PathUtils.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

namespace indexed {

bool operator==(const TokenSpan& a, const TokenSpan& b) {
    return a.offset == b.offset && a.length == b.length;
}

namespace {
bool IsSeparator(char c) {
    return c == ' ' || c == '_' || c == '-' || c == '.';
}
}  // namespace

std::vector<TokenSpan> TokenizeToSpans(std::string_view text) {
    std::vector<TokenSpan> spans;

    size_t tokenStart = 0;
    bool inToken = false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (IsSeparator(text[i])) {
            if (inToken) {
                spans.push_back(TokenSpan{static_cast<uint32_t>(tokenStart),
                                          static_cast<uint32_t>(i - tokenStart)});
                inToken = false;
            }
        } else if (!inToken) {
            tokenStart = i;
            inToken = true;
        }
    }
    if (inToken) {
        spans.push_back(TokenSpan{static_cast<uint32_t>(tokenStart),
                                  static_cast<uint32_t>(text.size() - tokenStart)});
    }

    return spans;
}

void ApplyTokenSpans(std::string_view text, std::span<const TokenSpan> spans,
                     std::vector<std::string_view>& out) {
    out.clear();
    out.reserve(spans.size());
    std::transform(spans.begin(), spans.end(), std::back_inserter(out),
                   [text](const TokenSpan& span) { return text.substr(span.offset, span.length); });
}

std::string CaseFoldAscii(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(), [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return result;
}

void IndexPool::AddEntry(const FileEntry& entry) {
    EntryMeta meta;
    meta.size = entry.size;
    meta.lastModified = entry.lastModified;
    meta.attributes = entry.attributes;

    meta.pathOffset = pathPool_.size();
    meta.pathLen = static_cast<uint32_t>(entry.path.size());
    pathPool_.insert(pathPool_.end(), entry.path.begin(), entry.path.end());

    // nameStart is the basename's offset within the path, e.g. path
    // "/a/b/c.txt" with name "c.txt" -> nameStart = 5.
    meta.nameStart = static_cast<uint16_t>(entry.path.size() - entry.name.size());

    std::string nameLower = CaseFoldAscii(entry.name);
    meta.nameLowerOffset = nameLowerPool_.size();
    meta.nameLowerLen = static_cast<uint32_t>(nameLower.size());
    nameLowerPool_.insert(nameLowerPool_.end(), nameLower.begin(), nameLower.end());

    std::vector<TokenSpan> spans = TokenizeToSpans(nameLower);
    nameTokenStart_.push_back(static_cast<uint32_t>(nameTokenSpans_.size()));
    // A name can't have more separator-delimited tokens than it has bytes;
    // uint16_t is the same "a filename component is bounded" assumption
    // ADR-0006 already makes for nameStart.
    nameTokenCount_.push_back(static_cast<uint16_t>(spans.size()));
    nameTokenSpans_.insert(nameTokenSpans_.end(), spans.begin(), spans.end());

    meta_.push_back(meta);
    IndexLivePath(meta_.size() - 1);
}

void IndexPool::Reserve(size_t entries) {
    meta_.reserve(entries);
    nameTokenStart_.reserve(entries);
    nameTokenCount_.reserve(entries);
    liveIndexByPathHash_.reserve(entries);
}

size_t IndexPool::Count() const {
    return meta_.size();
}

IndexPool::EntryView IndexPool::GetEntry(size_t index) const {
    const EntryMeta& meta = meta_.at(index);
    EntryView view;
    view.path = std::string_view(pathPool_.data() + meta.pathOffset, meta.pathLen);
    view.name = view.path.substr(meta.nameStart);
    view.nameLower =
        std::string_view(nameLowerPool_.data() + meta.nameLowerOffset, meta.nameLowerLen);
    view.size = meta.size;
    view.lastModified = meta.lastModified;
    view.attributes = meta.attributes;
    view.nameTokenSpans = std::span<const TokenSpan>(
        nameTokenSpans_.data() + nameTokenStart_[index], nameTokenCount_[index]);
    return view;
}

void IndexPool::MarkDeleted(size_t index) {
    EntryMeta& meta = meta_.at(index);
    if (meta.deleted != 0) {
        return;
    }
    UnindexLivePath(index);
    meta.deleted = 1;
    ++deletedCount_;
}

void IndexPool::MarkDeletedUnder(const std::vector<std::string>& folders) {
    if (folders.empty()) {
        return;
    }
    for (size_t i = 0; i < meta_.size(); ++i) {
        if (meta_[i].deleted == 0 && IsPathExcluded(PathAt(i), folders)) {
            MarkDeleted(i);
        }
    }
}

bool IndexPool::IsDeleted(size_t index) const {
    return meta_.at(index).deleted != 0;
}

size_t IndexPool::DeletedCount() const {
    return deletedCount_;
}

IndexPool IndexPool::WithoutDeleted() const {
    IndexPool live(pathHash_);
    live.Reserve(meta_.size() - deletedCount_);
    for (size_t i = 0; i < meta_.size(); ++i) {
        if (meta_[i].deleted != 0) {
            continue;
        }
        const EntryView entry = GetEntry(i);
        EntryMeta meta = meta_[i];
        meta.pathOffset = live.pathPool_.size();
        live.pathPool_.insert(live.pathPool_.end(), entry.path.begin(), entry.path.end());
        meta.nameLowerOffset = live.nameLowerPool_.size();
        live.nameLowerPool_.insert(live.nameLowerPool_.end(), entry.nameLower.begin(),
                                   entry.nameLower.end());
        live.nameTokenStart_.push_back(static_cast<uint32_t>(live.nameTokenSpans_.size()));
        live.nameTokenCount_.push_back(nameTokenCount_[i]);
        live.nameTokenSpans_.insert(live.nameTokenSpans_.end(), entry.nameTokenSpans.begin(),
                                    entry.nameTokenSpans.end());
        live.meta_.push_back(meta);
        live.IndexLivePath(live.meta_.size() - 1);
    }
    return live;
}

uint64_t IndexPool::DefaultPathHash(std::string_view path) {
    return absl::HashOf(path);
}

std::string_view IndexPool::PathAt(size_t index) const {
    const EntryMeta& meta = meta_[index];
    return {pathPool_.data() + meta.pathOffset, meta.pathLen};
}

void IndexPool::IndexLivePath(size_t index) {
    const std::string_view path = PathAt(index);
    const uint64_t hash = pathHash_(path);
    if (const auto existing = FindByHashedPath(path, hash)) {
        // The same path is live already: the newer entry replaces it, so a
        // path never has two live rows. This also cleans duplicates out of
        // an index written before this rule existed, as it loads.
        UnindexHashedPath(*existing, hash);
        meta_[*existing].deleted = 1;
        ++deletedCount_;
    }
    const auto [slot, inserted] =
        liveIndexByPathHash_.try_emplace(hash, static_cast<uint32_t>(index));
    if (!inserted) {
        collidedEntries_.push_back(static_cast<uint32_t>(index));
    }
}

void IndexPool::UnindexLivePath(size_t index) {
    UnindexHashedPath(index, pathHash_(PathAt(index)));
}

void IndexPool::UnindexHashedPath(size_t index, uint64_t hash) {
    const auto slot = liveIndexByPathHash_.find(hash);
    if (slot != liveIndexByPathHash_.end() && slot->second == index) {
        liveIndexByPathHash_.erase(slot);
        // A collided entry with the same hash can now take the freed slot.
        const auto heir =
            std::find_if(collidedEntries_.begin(), collidedEntries_.end(),
                         [&](uint32_t other) { return pathHash_(PathAt(other)) == hash; });
        if (heir != collidedEntries_.end()) {
            liveIndexByPathHash_.emplace(hash, *heir);
            collidedEntries_.erase(heir);
        }
        return;
    }
    std::erase(collidedEntries_, static_cast<uint32_t>(index));
}

std::optional<size_t> IndexPool::FindByPath(std::string_view path) const {
    return FindByHashedPath(path, pathHash_(path));
}

std::optional<size_t> IndexPool::FindByHashedPath(std::string_view path, uint64_t hash) const {
    const auto slot = liveIndexByPathHash_.find(hash);
    if (slot != liveIndexByPathHash_.end() && PathAt(slot->second) == path) {
        return slot->second;
    }
    const auto collided = std::find_if(collidedEntries_.begin(), collidedEntries_.end(),
                                       [&](uint32_t index) { return PathAt(index) == path; });
    if (collided != collidedEntries_.end()) {
        return *collided;
    }
    return std::nullopt;
}

const std::vector<EntryMeta>& IndexPool::Meta() const {
    return meta_;
}

const std::vector<char>& IndexPool::PathPool() const {
    return pathPool_;
}

const std::vector<char>& IndexPool::NameLowerPool() const {
    return nameLowerPool_;
}

uint64_t IndexPool::MemoryToLoad(const std::vector<EntryMeta>& meta,
                                 const std::vector<char>& pathPool) {
    // A vector that grows by doubling holds up to three times its contents
    // while it moves.
    constexpr uint64_t kGrowth = 3;
    constexpr uint64_t kPerEntry =
        sizeof(EntryMeta) + kGrowth * (sizeof(uint32_t) + sizeof(uint16_t)) +
        2 * (sizeof(std::pair<uint64_t, uint32_t>) + 1);  // the path index, at worst half full
    uint64_t names = 0;
    uint64_t tokens = 0;
    for (const EntryMeta& m : meta) {
        names += m.pathLen - m.nameStart;
        bool inToken = false;
        for (uint64_t i = m.pathOffset + m.nameStart; i < m.pathOffset + m.pathLen; ++i) {
            const bool separator = IsSeparator(pathPool[i]);
            tokens += !separator && !inToken ? 1 : 0;
            inToken = !separator;
        }
    }
    return pathPool.size() + meta.size() * kPerEntry +
           kGrowth * (names + tokens * sizeof(TokenSpan));
}

IndexPool IndexPool::LoadFromPathPool(std::vector<EntryMeta> meta, std::vector<char> pathPool) {
    IndexPool pool;
    pool.pathPool_ = std::move(pathPool);
    pool.meta_ = std::move(meta);

    // nameLower is never persisted (docs/adr/0003-binary-index-format.md); rebuild it
    // from the path pool + nameStart/pathLen, and fix up each entry's nameLower
    // offset/length to point into the freshly rebuilt pool.
    pool.nameLowerPool_.clear();
    for (EntryMeta& m : pool.meta_) {
        std::string_view path(pool.pathPool_.data() + m.pathOffset, m.pathLen);
        std::string_view name = path.substr(m.nameStart);
        std::string nameLower = CaseFoldAscii(name);

        m.nameLowerOffset = pool.nameLowerPool_.size();
        m.nameLowerLen = static_cast<uint32_t>(nameLower.size());
        pool.nameLowerPool_.insert(pool.nameLowerPool_.end(), nameLower.begin(), nameLower.end());

        std::vector<TokenSpan> spans = TokenizeToSpans(nameLower);
        pool.nameTokenStart_.push_back(static_cast<uint32_t>(pool.nameTokenSpans_.size()));
        pool.nameTokenCount_.push_back(static_cast<uint16_t>(spans.size()));
        pool.nameTokenSpans_.insert(pool.nameTokenSpans_.end(), spans.begin(), spans.end());
    }
    pool.liveIndexByPathHash_.reserve(pool.meta_.size());
    for (size_t i = 0; i < pool.meta_.size(); ++i) {
        if (pool.meta_[i].deleted == 0) {
            pool.IndexLivePath(i);
        }
    }
    return pool;
}

}  // namespace indexed
