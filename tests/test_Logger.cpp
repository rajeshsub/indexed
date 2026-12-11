#include <gtest/gtest.h>
#include <sys/stat.h>

#include "settings/Logger.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

using indexed::Logger;
using indexed::LogLevel;

namespace {

std::string TempFilePath(const std::string& name) {
    std::string path = ::testing::TempDir() + "indexed_test_logger_" + name + ".log";
    std::filesystem::remove(path);
    return path;
}

std::string ReadFile(const std::string& path) {
    std::ifstream file(path);
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

}  // namespace

TEST(Logger, MessageAtThresholdSeverityIsWritten) {
    std::string path = TempFilePath("at_threshold");
    Logger logger(path, LogLevel::Warning);

    EXPECT_TRUE(logger.Log("careful", LogLevel::Warning));

    std::string contents = ReadFile(path);
    EXPECT_NE(contents.find("careful"), std::string::npos);
}

TEST(Logger, MessageBelowThresholdSeverityIsSuppressed) {
    std::string path = TempFilePath("below_threshold");
    Logger logger(path, LogLevel::Warning);

    EXPECT_TRUE(logger.Log("just fyi", LogLevel::Info));

    EXPECT_EQ(ReadFile(path), "");
}

TEST(Logger, MessageAboveThresholdSeverityIsWritten) {
    std::string path = TempFilePath("above_threshold");
    Logger logger(path, LogLevel::Warning);

    EXPECT_TRUE(logger.Log("on fire", LogLevel::Error));

    std::string contents = ReadFile(path);
    EXPECT_NE(contents.find("on fire"), std::string::npos);
}

TEST(Logger, ErrorSeverityIsAlwaysWrittenRegardlessOfThreshold) {
    std::string path = TempFilePath("error_always");
    Logger logger(path, LogLevel::Error);

    EXPECT_TRUE(logger.Log("boom", LogLevel::Error));

    std::string contents = ReadFile(path);
    EXPECT_NE(contents.find("boom"), std::string::npos);
}

TEST(Logger, LogWithNoLevelArgDefaultsToInfo) {
    std::string path = TempFilePath("default_info");
    Logger logger(path, LogLevel::Info);

    EXPECT_TRUE(logger.Log("plain message"));

    std::string contents = ReadFile(path);
    EXPECT_NE(contents.find("plain message"), std::string::npos);
    EXPECT_NE(contents.find("[INFO]"), std::string::npos);
}

TEST(Logger, WrittenLineIncludesLevelName) {
    std::string path = TempFilePath("level_name");
    Logger logger(path, LogLevel::Debug);

    logger.Log("careful", LogLevel::Warning);

    std::string contents = ReadFile(path);
    EXPECT_NE(contents.find("[WARNING]"), std::string::npos);
}

TEST(Logger, ParseLogLevelParsesEachValidNameCaseInsensitively) {
    EXPECT_EQ(indexed::ParseLogLevel("ERROR"), LogLevel::Error);
    EXPECT_EQ(indexed::ParseLogLevel("error"), LogLevel::Error);
    EXPECT_EQ(indexed::ParseLogLevel("Warning"), LogLevel::Warning);
    EXPECT_EQ(indexed::ParseLogLevel("info"), LogLevel::Info);
    EXPECT_EQ(indexed::ParseLogLevel("DEBUG"), LogLevel::Debug);
}

TEST(Logger, ParseLogLevelReturnsFallbackForUnrecognizedString) {
    EXPECT_EQ(indexed::ParseLogLevel("NOT_A_LEVEL", LogLevel::Debug), LogLevel::Debug);
    EXPECT_EQ(indexed::ParseLogLevel("", LogLevel::Error), LogLevel::Error);
}

TEST(Logger, LevelReturnsConstructedThreshold) {
    Logger logger(TempFilePath("level_accessor"), LogLevel::Debug);
    EXPECT_EQ(logger.Level(), LogLevel::Debug);
}

TEST(Logger, DefaultConstructedLevelIsWarning) {
    Logger logger(TempFilePath("default_level"));
    EXPECT_EQ(logger.Level(), LogLevel::Warning);
}

// The log can name folders only root can read once elevated (docs/adr/0018):
// it is created readable by its owner only, and an older 0644 log is tightened.
TEST(Logger, LogFileIsReadableByItsOwnerOnly) {
    const std::string path = TempFilePath("owner_only");
    const mode_t oldUmask = umask(0);
    Logger logger(path, LogLevel::Info);
    const bool logged = logger.Log("first");
    umask(oldUmask);
    ASSERT_TRUE(logged);
    struct stat st{};
    ASSERT_EQ(stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, mode_t{0600}) << "new log";

    ASSERT_EQ(chmod(path.c_str(), 0644), 0);
    ASSERT_TRUE(logger.Log("second"));
    ASSERT_EQ(stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, mode_t{0600}) << "existing 0644 log";
    EXPECT_NE(ReadFile(path).find("first"), std::string::npos);
    EXPECT_NE(ReadFile(path).find("second"), std::string::npos);
    std::filesystem::remove(path);
}
