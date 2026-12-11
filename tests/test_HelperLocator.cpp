#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include "FsFixtures.h"
#include "platform/HelperLocator.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>

using namespace indexed;

namespace {

constexpr const char* kHelper = "/usr/libexec/indexed/indexed-helper";

PathOwner RootDir() {
    PathOwner owner;
    owner.isDirectory = true;
    owner.mode = 0755;
    return owner;
}

PathOwner RootFile() {
    PathOwner owner;
    owner.isRegularFile = true;
    owner.mode = 0755;
    return owner;
}

// A package-style install: every folder from / down, and the helper, owned by
// root with mode 0755.
std::map<std::string, PathOwner> InstalledTree() {
    return {{"/", RootDir()},
            {"/usr", RootDir()},
            {"/usr/libexec", RootDir()},
            {"/usr/libexec/indexed", RootDir()},
            {kHelper, RootFile()}};
}

PathOwnerLookup LookupIn(const std::map<std::string, PathOwner>& tree) {
    return [tree](const std::string& path) -> std::optional<PathOwner> {
        auto it = tree.find(path);
        if (it == tree.end()) {
            return std::nullopt;
        }
        return it->second;
    };
}

}  // namespace

TEST(HelperLocator, RootOwnedHelperInRootOwnedFoldersIsTrusted) {
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(InstalledTree())), HelperTrust::kTrusted);
}

TEST(HelperLocator, MissingHelperIsReportedMissing) {
    auto tree = InstalledTree();
    tree.erase(kHelper);
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(tree)), HelperTrust::kMissing);
}

TEST(HelperLocator, RelativePathIsNeverTrusted) {
    EXPECT_EQ(CheckHelperTrust("indexed-helper", LookupIn(InstalledTree())), HelperTrust::kMissing);
}

TEST(HelperLocator, HelperOwnedByAUserIsRefused) {
    auto tree = InstalledTree();
    tree[kHelper].uid = 1000;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(tree)), HelperTrust::kNotOwnedByRoot);
}

TEST(HelperLocator, HelperWritableByAnotherGroupOrOthersIsRefused) {
    auto groupWritable = InstalledTree();
    groupWritable[kHelper].mode = 0775;
    groupWritable[kHelper].gid = 100;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(groupWritable)), HelperTrust::kWritableByOthers);

    auto otherWritable = InstalledTree();
    otherWritable[kHelper].mode = 0757;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(otherWritable)), HelperTrust::kWritableByOthers);
}

// Group write for group root (gid 0) still leaves it to root; some systems
// have / and /usr as 0775 root:root.
TEST(HelperLocator, WritableByTheRootGroupIsTrusted) {
    auto tree = InstalledTree();
    tree["/"].mode = 0775;
    tree["/usr"].mode = 0775;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(tree)), HelperTrust::kTrusted);
}

TEST(HelperLocator, FolderOwnedByAUserIsRefused) {
    auto tree = InstalledTree();
    tree["/usr/libexec/indexed"].uid = 1000;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(tree)), HelperTrust::kNotOwnedByRoot);
}

TEST(HelperLocator, FolderWritableByOthersIsRefusedEvenWithTheStickyBit) {
    auto tree = InstalledTree();
    tree["/usr"].mode = 01777;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(tree)), HelperTrust::kWritableByOthers);
}

TEST(HelperLocator, SymlinkedHelperOrFolderIsRefused) {
    auto linkedHelper = InstalledTree();
    linkedHelper[kHelper].isRegularFile = false;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(linkedHelper)), HelperTrust::kNotRegularFile);

    auto linkedFolder = InstalledTree();
    linkedFolder["/usr/libexec"].isDirectory = false;
    EXPECT_EQ(CheckHelperTrust(kHelper, LookupIn(linkedFolder)), HelperTrust::kNotRegularFile);
}

TEST(HelperLocator, FindTrustedHelperPicksTheFirstTrustedCandidate) {
    auto tree = InstalledTree();
    tree["/opt"] = RootDir();
    tree["/opt/indexed-helper"] = RootFile();
    tree["/opt/indexed-helper"].uid = 1000;  // untrusted, skipped

    EXPECT_EQ(FindTrustedHelper({"/opt/indexed-helper", "/nowhere/indexed-helper", kHelper},
                                LookupIn(tree)),
              std::optional<std::string>(kHelper));
    EXPECT_EQ(FindTrustedHelper({"/opt/indexed-helper"}, LookupIn(tree)), std::nullopt);
}

TEST(HelperLocator, ElevationCommandRunsPkexecByItsFullPath) {
    auto tree = InstalledTree();
    tree["/usr/bin"] = RootDir();
    tree[kPkexecPath] = RootFile();
    tree[kPkexecPath].mode = 04755;

    EXPECT_EQ(ElevationCommand({kHelper}, LookupIn(tree)),
              (std::vector<std::string>{kPkexecPath, kHelper}));
}

TEST(HelperLocator, ElevationCommandIsEmptyWithoutATrustedPkexecOrHelper) {
    auto noPkexec = InstalledTree();
    noPkexec["/usr/bin"] = RootDir();
    EXPECT_TRUE(ElevationCommand({kHelper}, LookupIn(noPkexec)).empty());

    auto userPkexec = noPkexec;
    userPkexec[kPkexecPath] = RootFile();
    userPkexec[kPkexecPath].uid = 1000;
    EXPECT_TRUE(ElevationCommand({kHelper}, LookupIn(userPkexec)).empty());

    auto noHelper = noPkexec;
    noHelper[kPkexecPath] = RootFile();
    noHelper.erase(kHelper);
    EXPECT_TRUE(ElevationCommand({kHelper}, LookupIn(noHelper)).empty());
}

TEST(HelperLocator, CandidatesAreAbsoluteDistinctAndIncludeThePackagePath) {
    const std::vector<std::string> candidates = HelperInstallCandidates();
    ASSERT_FALSE(candidates.empty());
    EXPECT_NE(std::find(candidates.begin(), candidates.end(), kHelper), candidates.end());
    EXPECT_EQ(std::set<std::string>(candidates.begin(), candidates.end()).size(),
              candidates.size());
    for (const std::string& candidate : candidates) {
        EXPECT_EQ(candidate.front(), '/') << candidate;
    }
}

// pkexec matches the policy to the program by exec.path, so the policy built
// alongside this GUI must name the path the GUI runs first.
TEST(HelperLocator, PolicyExecPathMatchesTheInstalledHelperPath) {
    std::ifstream in(INDEXED_POLICY_FILE);
    ASSERT_TRUE(in) << INDEXED_POLICY_FILE;
    std::stringstream text;
    text << in.rdbuf();
    const std::string policy = text.str();
    std::smatch match;
    ASSERT_TRUE(std::regex_search(
        policy, match,
        std::regex(R"(key="org\.freedesktop\.policykit\.exec\.path">([^<]+)</annotate>)")));
    EXPECT_EQ(match[1].str(), HelperInstallCandidates().front());
}

TEST(HelperLocator, LstatLookupReportsTypeOwnerAndMode) {
    indexed::testing::ScratchDir dir("helperlocator");
    const std::string file = dir.Path() + "/helper";
    std::ofstream(file) << "x";
    ASSERT_EQ(chmod(file.c_str(), 0750), 0);
    const std::string link = dir.Path() + "/link";
    std::filesystem::create_symlink(file, link);

    const PathOwnerLookup lookup = LstatOwnerLookup();
    const std::optional<PathOwner> fileOwner = lookup(file);
    ASSERT_TRUE(fileOwner.has_value());
    EXPECT_TRUE(fileOwner->isRegularFile);
    EXPECT_FALSE(fileOwner->isDirectory);
    EXPECT_EQ(fileOwner->uid, getuid());
    EXPECT_EQ(fileOwner->gid, getgid());
    EXPECT_EQ(fileOwner->mode & 07777, mode_t{0750});

    const std::optional<PathOwner> dirOwner = lookup(dir.Path());
    ASSERT_TRUE(dirOwner.has_value());
    EXPECT_TRUE(dirOwner->isDirectory);

    const std::optional<PathOwner> linkOwner = lookup(link);
    ASSERT_TRUE(linkOwner.has_value());
    EXPECT_FALSE(linkOwner->isRegularFile);
    EXPECT_FALSE(linkOwner->isDirectory);

    EXPECT_FALSE(lookup(dir.Path() + "/missing").has_value());
}
