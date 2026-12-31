Status: Accepted

# 0019. The GUI controls the root helper through its standard input

## Context

ADR-0007 has the GUI signal the helper: `SIGHUP` to re-read the settings, `SIGUSR1` to
reindex, `SIGTERM` to stop. The kernel only lets a process signal another one that runs as
the same user (or for a privileged sender). The GUI runs as the user and the helper as root,
so every one of those signals is refused (measured with the packaged helper under a stand-in
for pkexec; `kill` returns `EPERM`). The tests missed it because they started the helper and
sent the signals as the same user.

The effect was that closing `indexed` left the helper running as root, still indexing, until
the machine shut down, and each later session added another. A settings change or Rebuild
Index Now did nothing while elevated.

Constraints:

- **The helper must end when the GUI does, crash included** (security; the decision rests on
  this).
- The helper takes orders from the GUI that started it and nobody else.
- Three commands, no replies needed: the status and index files already report back
  (ADR-0007).

## Options

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. The helper reads commands from its standard input, a pipe the GUI holds; end of input means stop | One parent, one child, a few one-way commands | Low: `QProcess` already makes the pipe and pkexec passes it on | Low | One direction only |
| b. A Unix socket in the user's runtime folder | Several clients, or replies | Medium: create it safely as root, check who connects | Medium | Needs its own way to notice that the GUI is gone |
| c. A file the helper watches | No parent-child link | Low | Low | Any program of the user's can write it; doesn't notice that the GUI is gone |
| d. The helper polls whether its parent still exists | Only the stop matters | Low | Low | Doesn't carry commands; process ids get reused |

## Decision

Option a (`HelperControl`). One command per line: `reload`, `reindex`. Unknown lines are
ignored, so a newer GUI can drive an older installed helper (ADR-0018 allows that mix). End
of input is the stop command: the GUI closes the pipe on exit, and the kernel closes it if
the GUI crashes or is killed. A thread of its own reads the pipe, and a stop cancels a
scan in progress, so the helper usually ends within a second. Loading or saving a large
index is finished first. A first scan cut short this way is not saved. The GUI waits for up
to three seconds when it closes, and then leaves the helper to finish.

`SIGTERM`, `SIGINT` and `SIGHUP` all stop the helper, for a system shutdown or an
administrator. This replaces the control channel of ADR-0007 and the "`SIGTERM` on exit" of
ADR-0008; the status file and the one-prompt-per-session lifetime are unchanged.

A reload does what the change needs and no more. It cancels a scan in progress, since that
one uses the old settings. Newly excluded folders are taken out of the index and its file at
once; only a change of roots, or a folder that is no longer excluded, needs a rebuild. The
GUI leaves excluded folders out of every index it reloads, so a save made just before the
helper read the change doesn't bring them back.

The helper also opens a root from the settings only after checking that it is a folder or a
regular file: opening a pipe waits for a writer, and opening some devices has effects.

## Consequences

- Closing the window, or killing it, ends the root process.
- Settings changes and Rebuild Index Now work while elevated.
- A GUI from this version on doesn't stop a 0.6.0 helper, which never reads its input. They
  are installed together by the package; only an AppImage beside an older package mixes them.

Checked by the `HelperControl` tests, `HelperElevated.ObeysTheGuiThroughStandardInput` and
`HelperElevated.StopsInTheMiddleOfAScan` (as root, in CI) and `test_MainWindow.theHelperIsToldThroughItsInputAndStopsWithTheWindow`,
whose stand-in helper ignores the old signals.

## Revisit when

- The GUI needs an answer to a command, or more than one program controls the helper.
