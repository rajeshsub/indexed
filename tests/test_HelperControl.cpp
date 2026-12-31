#include <gtest/gtest.h>
#include <unistd.h>

#include "platform/HelperControl.h"
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using indexed::HelperCommand;
using indexed::HelperCommandLine;
using indexed::ListenForHelperCommands;

namespace {

// The commands a helper sees when the GUI writes `sent` and then goes away.
std::vector<HelperCommand> CommandsFrom(std::string_view sent) {
    int fds[2] = {-1, -1};
    EXPECT_EQ(pipe(fds), 0);
    std::vector<HelperCommand> received;
    const std::atomic<bool> stop{false};
    std::thread helper([&]() {
        ListenForHelperCommands(fds[0], stop,
                                [&](HelperCommand command) { received.push_back(command); });
    });
    EXPECT_EQ(write(fds[1], sent.data(), sent.size()), static_cast<ssize_t>(sent.size()));
    close(fds[1]);
    helper.join();
    close(fds[0]);
    return received;
}

}  // namespace

TEST(HelperControl, EachLineIsOneCommandAndClosingThePipeIsStop) {
    const std::string sent = HelperCommandLine(HelperCommand::ReloadSettings) +
                             HelperCommandLine(HelperCommand::Reindex);
    EXPECT_EQ(CommandsFrom(sent), (std::vector{HelperCommand::ReloadSettings,
                                               HelperCommand::Reindex, HelperCommand::Stop}));
    EXPECT_EQ(CommandsFrom(""), std::vector{HelperCommand::Stop});
}

TEST(HelperControl, IgnoresLinesItDoesNotKnow) {
    const std::string sent = "future command\n\n" + std::string(100'000, 'x') + "\n" +
                             HelperCommandLine(HelperCommand::Reindex) + "unfinished";
    // More than a pipe holds, so this also covers a line split across reads.
    EXPECT_EQ(CommandsFrom(sent), (std::vector{HelperCommand::Reindex, HelperCommand::Stop}));
}

TEST(HelperControl, ReturnsWithoutACommandOnceToldToStop) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(pipe(fds), 0);
    std::atomic<bool> stop{false};
    int commands = 0;
    std::thread helper(
        [&]() { ListenForHelperCommands(fds[0], stop, [&](HelperCommand) { ++commands; }); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true);
    helper.join();  // the other end is still open
    EXPECT_EQ(commands, 0);
    close(fds[0]);
    close(fds[1]);
}
