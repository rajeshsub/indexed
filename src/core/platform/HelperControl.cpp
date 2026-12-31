#include "platform/HelperControl.h"

#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <optional>

namespace indexed {

namespace {

constexpr std::string_view kReload = "reload";
constexpr std::string_view kReindex = "reindex";
// Longer than any command: a line past it can't be one, and isn't kept.
constexpr size_t kMaxLineLength = 64;
constexpr int kPollTimeoutMs = 200;

std::optional<HelperCommand> ParseCommand(std::string_view line) {
    if (line == kReload) {
        return HelperCommand::ReloadSettings;
    }
    if (line == kReindex) {
        return HelperCommand::Reindex;
    }
    return std::nullopt;
}

}  // namespace

std::string HelperCommandLine(HelperCommand command) {
    switch (command) {
        case HelperCommand::ReloadSettings:
            return std::string(kReload) + '\n';
        case HelperCommand::Reindex:
            return std::string(kReindex) + '\n';
        case HelperCommand::Stop:
            break;
    }
    return "";
}

void ListenForHelperCommands(int fd, const std::atomic<bool>& stop,
                             const std::function<void(HelperCommand)>& onCommand) {
    std::string line;
    std::array<char, 256> buffer{};
    while (!stop.load()) {
        struct pollfd pfd = {fd, POLLIN, 0};
        const int ready = poll(&pfd, 1, kPollTimeoutMs);
        if (ready == 0 || (ready < 0 && errno == EINTR)) {
            continue;
        }
        const ssize_t count = ready < 0 ? -1 : read(fd, buffer.data(), buffer.size());
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        if (count <= 0) {
            onCommand(HelperCommand::Stop);
            return;
        }
        for (const char c : std::string_view(buffer.data(), static_cast<size_t>(count))) {
            if (c != '\n') {
                if (line.size() <= kMaxLineLength) {
                    line += c;
                }
                continue;
            }
            if (const std::optional<HelperCommand> command = ParseCommand(line)) {
                onCommand(*command);
            }
            line.clear();
        }
    }
}

}  // namespace indexed
