#include <gtest/gtest.h>

#include "indexer/IFileSystemScanner.h"
#include "storage/IndexPool.h"
#include <map>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

using indexed::ApplyTokenSpans;
using indexed::FileEntry;
using indexed::IndexPool;
using indexed::TokenizeToSpans;
using indexed::TokenSpan;

namespace {

FileEntry MakeEntry(std::string name, std::string path, uint64_t size, uint64_t lastModified,
                    uint32_t attributes = 0) {
    FileEntry entry;
    entry.name = std::move(name);
    entry.path = std::move(path);
    entry.size = size;
    entry.lastModified = lastModified;
    entry.attributes = attributes;
    return entry;
}

}  // namespace

TEST(IndexPool, AddEntryIncrementsCount) {
    IndexPool pool;
    EXPECT_EQ(pool.Count(), 0u);

    pool.AddEntry(MakeEntry("a.txt", "/home/user/a.txt", 10, 100));
    EXPECT_EQ(pool.Count(), 1u);

    pool.AddEntry(MakeEntry("b.txt", "/home/user/b.txt", 20, 200));
    EXPECT_EQ(pool.Count(), 2u);
}

TEST(IndexPool, GetEntryReturnsStoredFields) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("Report.pdf", "/home/user/docs/Report.pdf", 4096, 123456789,
                            indexed::kAttrHidden));

    auto entry = pool.GetEntry(0);
    EXPECT_EQ(entry.name, "Report.pdf");
    EXPECT_EQ(entry.path, "/home/user/docs/Report.pdf");
    EXPECT_EQ(entry.size, 4096u);
    EXPECT_EQ(entry.lastModified, 123456789u);
    EXPECT_EQ(entry.attributes, indexed::kAttrHidden);
}

TEST(IndexPool, NameLowerIsCaseFoldedAscii) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("Report.PDF", "/home/user/Report.PDF", 1, 1));

    EXPECT_EQ(pool.GetEntry(0).nameLower, "report.pdf");
}

TEST(IndexPool, MultipleEntriesPreserveIndependentOffsets) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("short.txt", "/a/short.txt", 1, 1));
    pool.AddEntry(
        MakeEntry("a-much-longer-filename.dat", "/a/b/c/a-much-longer-filename.dat", 2, 2));
    pool.AddEntry(MakeEntry("z.log", "/z.log", 3, 3));

    EXPECT_EQ(pool.GetEntry(0).name, "short.txt");
    EXPECT_EQ(pool.GetEntry(0).path, "/a/short.txt");

    EXPECT_EQ(pool.GetEntry(1).name, "a-much-longer-filename.dat");
    EXPECT_EQ(pool.GetEntry(1).path, "/a/b/c/a-much-longer-filename.dat");

    EXPECT_EQ(pool.GetEntry(2).name, "z.log");
    EXPECT_EQ(pool.GetEntry(2).path, "/z.log");
}

TEST(IndexPool, MarkDeletedSetsIsDeleted) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("a.txt", "/a.txt", 1, 1));
    pool.AddEntry(MakeEntry("b.txt", "/b.txt", 1, 1));

    EXPECT_FALSE(pool.IsDeleted(0));
    pool.MarkDeleted(0);
    EXPECT_TRUE(pool.IsDeleted(0));
    EXPECT_FALSE(pool.IsDeleted(1));
}

TEST(IndexPool, FindByPathLocatesEntry) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("a.txt", "/home/user/a.txt", 1, 1));
    pool.AddEntry(MakeEntry("b.txt", "/home/user/b.txt", 1, 1));

    auto found = pool.FindByPath("/home/user/b.txt");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(*found, 1u);

    EXPECT_FALSE(pool.FindByPath("/nonexistent").has_value());
}

TEST(IndexPool, LoadFromPathPoolRebuildsNameLowerAndAllFields) {
    IndexPool original;
    original.AddEntry(MakeEntry("Alpha.TXT", "/x/Alpha.TXT", 111, 222, indexed::kAttrDirectory));
    original.AddEntry(MakeEntry("Beta.log", "/x/y/Beta.log", 333, 444));

    // Simulate what IndexSerializer::Load does: reconstruct from meta + pathPool only
    // (nameLower is never persisted on disk -- see docs/adr/0003-binary-index-format.md).
    IndexPool reloaded = IndexPool::LoadFromPathPool(original.Meta(), original.PathPool());

    ASSERT_EQ(reloaded.Count(), 2u);

    auto e0 = reloaded.GetEntry(0);
    EXPECT_EQ(e0.name, "Alpha.TXT");
    EXPECT_EQ(e0.nameLower, "alpha.txt");
    EXPECT_EQ(e0.path, "/x/Alpha.TXT");
    EXPECT_EQ(e0.size, 111u);
    EXPECT_EQ(e0.lastModified, 222u);
    EXPECT_EQ(e0.attributes, indexed::kAttrDirectory);

    auto e1 = reloaded.GetEntry(1);
    EXPECT_EQ(e1.name, "Beta.log");
    EXPECT_EQ(e1.nameLower, "beta.log");
    EXPECT_EQ(e1.path, "/x/y/Beta.log");
}

TEST(TokenSpanFreeFunctions, ApplyTokenSpansSlicesTextInOrder) {
    std::vector<TokenSpan> spans = {{0, 4}, {5, 4}};
    std::vector<std::string_view> out;

    ApplyTokenSpans("just rosy", spans, out);

    EXPECT_EQ(out, std::vector<std::string_view>({"just", "rosy"}));
}

TEST(TokenSpanFreeFunctions, ApplyTokenSpansClearsPriorOutContentsFirst) {
    std::vector<std::string_view> out;
    ApplyTokenSpans("aaaa bbbb", std::vector<TokenSpan>{{0, 4}, {5, 4}}, out);
    ASSERT_EQ(out.size(), 2u);

    ApplyTokenSpans("solo", std::vector<TokenSpan>{{0, 4}}, out);

    EXPECT_EQ(out, std::vector<std::string_view>({"solo"}));
}

TEST(IndexPool, AddEntrySpansSliceNameLowerIntoTheSameTokensAsTokenize) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("LedZep_Just-Rosy.flac", "/x/LedZep_Just-Rosy.flac", 1, 1));

    auto entry = pool.GetEntry(0);
    std::vector<std::string_view> tokens;
    ApplyTokenSpans(entry.nameLower, entry.nameTokenSpans, tokens);

    EXPECT_EQ(tokens, std::vector<std::string_view>({"ledzep", "just", "rosy", "flac"}));
}

TEST(IndexPool, AddEntrySpansAlsoSliceOriginalCaseNameCorrectly) {
    // CaseFoldAscii is byte-length/position-preserving and never touches
    // separator chars, so nameLower-computed offsets must transfer
    // unchanged onto entry.name (docs/adr/0012).
    IndexPool pool;
    pool.AddEntry(MakeEntry("LedZep_Just-Rosy.flac", "/x/LedZep_Just-Rosy.flac", 1, 1));

    auto entry = pool.GetEntry(0);
    std::vector<std::string_view> tokens;
    ApplyTokenSpans(entry.name, entry.nameTokenSpans, tokens);

    EXPECT_EQ(tokens, std::vector<std::string_view>({"LedZep", "Just", "Rosy", "flac"}));
}

TEST(IndexPool, AddEntryNameWithNoSeparatorsProducesOneSpanCoveringWholeName) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("guitar", "/x/guitar", 1, 1));

    EXPECT_EQ(pool.GetEntry(0).nameTokenSpans.size(), 1u);
}

TEST(IndexPool, AddEntrySeparatorsOnlyNameProducesZeroSpans) {
    IndexPool pool;
    pool.AddEntry(MakeEntry("___", "/x/___", 1, 1));

    EXPECT_EQ(pool.GetEntry(0).nameTokenSpans.size(), 0u);
}

TEST(IndexPool, LoadFromPathPoolRebuildsNameTokenSpansIdenticallyToAddEntry) {
    IndexPool original;
    original.AddEntry(MakeEntry("LedZep_Just-Rosy.flac", "/x/LedZep_Just-Rosy.flac", 1, 1));

    IndexPool reloaded = IndexPool::LoadFromPathPool(original.Meta(), original.PathPool());

    auto originalEntry = original.GetEntry(0);
    auto reloadedEntry = reloaded.GetEntry(0);
    std::vector<std::string_view> originalTokens;
    std::vector<std::string_view> reloadedTokens;
    ApplyTokenSpans(originalEntry.nameLower, originalEntry.nameTokenSpans, originalTokens);
    ApplyTokenSpans(reloadedEntry.nameLower, reloadedEntry.nameTokenSpans, reloadedTokens);

    EXPECT_EQ(reloadedTokens, originalTokens);
}

// The path index behind FindByPath (gaps.md #17) must track adds, deletes,
// re-adds, loads and moves of the pool.
TEST(IndexPool, FindByPathTracksAddsDeletesAndReAdds) {
    IndexPool pool;
    for (int i = 0; i < 1000; ++i) {
        const std::string name = "f" + std::to_string(i);
        pool.AddEntry(MakeEntry(name, "/d/" + name, 1, 1));
    }
    ASSERT_TRUE(pool.FindByPath("/d/f500").has_value());
    EXPECT_EQ(*pool.FindByPath("/d/f500"), 500u);
    pool.MarkDeleted(500);
    EXPECT_FALSE(pool.FindByPath("/d/f500").has_value());
    pool.AddEntry(MakeEntry("f500", "/d/f500", 2, 2));
    ASSERT_TRUE(pool.FindByPath("/d/f500").has_value());
    EXPECT_EQ(*pool.FindByPath("/d/f500"), 1000u);
    EXPECT_FALSE(pool.FindByPath("/d/f5000").has_value());
    ASSERT_TRUE(pool.FindByPath("/d/f50").has_value());
    EXPECT_EQ(*pool.FindByPath("/d/f50"), 50u);
}

TEST(IndexPool, FindByPathWorksAfterALoadAndAMove) {
    IndexPool built;
    built.AddEntry(MakeEntry("a", "/x/a", 1, 1));
    built.AddEntry(MakeEntry("b", "/x/b", 1, 1));
    IndexPool loaded = IndexPool::LoadFromPathPool(built.Meta(), built.PathPool());
    ASSERT_TRUE(loaded.FindByPath("/x/b").has_value());
    EXPECT_EQ(*loaded.FindByPath("/x/b"), 1u);

    IndexPool moved = std::move(loaded);
    ASSERT_TRUE(moved.FindByPath("/x/a").has_value());
    EXPECT_EQ(*moved.FindByPath("/x/a"), 0u);
}

// gaps.md #25, differential: with a hash that collides constantly, the path
// index (hash slots plus the collision list, including promotion when a
// slot frees up) must agree with a plain map of live paths over random
// adds, re-adds and deletes.
TEST(IndexPool, FindByPathAgreesWithAReferenceUnderConstantCollisions) {
    IndexPool pool([](std::string_view path) -> uint64_t { return path.size() % 3; });
    std::map<std::string, size_t> reference;
    std::mt19937 rng(20261209);
    std::uniform_int_distribution<int> pathDist(0, 59);
    std::uniform_int_distribution<int> opDist(0, 2);
    const auto pathFor = [](int n) {
        return "/p/" + std::string(static_cast<size_t>(n % 7), 'x') + std::to_string(n);
    };

    for (int step = 0; step < 5000; ++step) {
        const std::string path = pathFor(pathDist(rng));
        if (opDist(rng) == 0) {
            const auto live = reference.find(path);
            if (live != reference.end()) {
                pool.MarkDeleted(live->second);
                reference.erase(live);
            }
        } else {
            pool.AddEntry(MakeEntry(path.substr(3), path, 1, 1));
            reference[path] = pool.Count() - 1;
        }
        if (step % 50 == 0) {
            for (int n = 0; n < 60; ++n) {
                const std::string probe = pathFor(n);
                const auto expected = reference.find(probe);
                const std::optional<size_t> found = pool.FindByPath(probe);
                if (expected == reference.end()) {
                    ASSERT_FALSE(found.has_value()) << probe << " at step " << step;
                } else {
                    ASSERT_TRUE(found.has_value()) << probe << " at step " << step;
                    ASSERT_EQ(*found, expected->second) << probe << " at step " << step;
                }
            }
        }
    }
}
