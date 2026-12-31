#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <string_view>

namespace indexed {

// How the GUI controls the root helper (docs/adr/0019): one command per line
// on the helper's standard input, a pipe the GUI holds the other end of. The
// GUI can't signal the helper, because an unprivileged process may not signal
// one that runs as root. Closing the pipe is the stop command, so the helper
// also stops when the GUI crashes.
enum class HelperCommand { ReloadSettings, Reindex, Stop };

// The line to write for `command`. Stop has none: close the pipe instead.
std::string HelperCommandLine(HelperCommand command);

// Reads commands from `fd` and hands each to `onCommand` until the other end
// closes (reported as Stop), or `stop` is set (reported as nothing). Lines it
// doesn't know are ignored, so a newer GUI can drive an older helper.
void ListenForHelperCommands(int fd, const std::atomic<bool>& stop,
                             const std::function<void(HelperCommand)>& onCommand);

}  // namespace indexed
