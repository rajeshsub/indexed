Status: Accepted

Amends `docs/adr/0007-fanotify-vs-inotify-monitoring.md`: its inotify degraded mode is
defined here, and its promised notice and periodic rescan are actually built.

## Context

Three user reports, diagnosed on the developer's machine on 2026-12-09:

1. KDE kept asking to raise `fs.inotify.max_user_watches`.
2. Sorting by Size stopped working once indexing finished: the list kept jumping and
   reshuffling.
3. Double-clicking a result sometimes did not open it.

Constraints (labels per the engineering standard: measured, stated, estimated, assumed):

- **Load-bearing.** `fs.inotify.max_user_watches` is one limit per user, shared by every
  process that user runs: the desktop, file managers, editors, sync clients (inotify(7);
  stated by the kernel documentation). Since kernel 5.11 its default is about 1% of RAM at
  roughly 1 KB of kernel memory per watch, clamped to 8,192..1,048,576
  (`fs/notify/inotify/inotify_user.c`). **Measured:** 524,288 here, set by `/etc/sysctl.d/99-inotify.conf`, which
  overrides the 532,480 that KDE's "increase" button wrote, so that button had no effect.
- **Measured:** `InotifyWatcher` watched every directory under each root. It ignored
  Excluded folders and crossed into other filesystems. `~/.local/share/containers` alone
  holds 543,714 directories: excluded from the index, but still watched. `/home` with the
  exclusions applied holds 149,422 directories. VS Code holds about 62,000 watches. So
  `indexed` took the whole limit, other applications lost theirs, and KDE's
  `kde-inotify-survey` complained.
- **Measured:** `WatchLimitExceeded()` was never read. ADR-0007's promised status-bar
  notice and interval-only rescan were never built.
- **Load-bearing.** A whole-filesystem watch (`FAN_MARK_FILESYSTEM`) needs
  `CAP_SYS_ADMIN`, so it exists only in the elevated helper (ADR-0008). Unprivileged
  monitoring must use per-directory inotify watches.
- **Measured:** every live change re-ran the current query and rebuilt the result list:
  one model reset, then a second for the sort. `std::sort` is unstable, so rows of equal
  size reshuffled each time. The events also came from places nobody can see: excluded
  folders (which `ApplyChangeEvent` also wrongly added to the index), the whole filesystem
  in elevated mode (the fanotify mark was never filtered to the roots), and one event per
  `write()` call (`IN_MODIFY` / `FAN_MODIFY`). Each such event also left a tombstone in the
  pool.
- **Measured:** `ResultView` had no double-click handler. Only Enter and context-menu Open
  emitted `OpenRequested`.
- **Stated** (developer): the app must never freeze (ADR-0014). Other applications' file
  watching must keep working.

## Options

### Which directories to watch, and how many

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. Watch everything under each root (status quo) | Trees far below the limit | None | n/a | Exhausts the shared limit on real home directories |
| b. Watch exactly what the scanner indexes, capped at 50% of the limit for the whole process | The indexed set usually fits; other applications must keep working | Small: shared path rules plus a process-wide budget | Low | Past the cap, some folders get no live updates |
| c. Raise the sysctl from the app | Root available, and the developer accepts a system-wide change | Needs elevation; another `sysctl.d` file can override it (seen here) | Medium | Changes system configuration behind the user's back |
| d. No inotify; rescans only | Very large trees | Smallest | Low | Loses "new files appear at once" |

### What happens when the cap is reached

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. Silent | Never (rule 33) | None | n/a | User trusts updates that don't happen |
| b. Status notice plus the Automatic Reindex interval also running while the app is open | Partial coverage is rare and the interval bounds staleness | Small | Low | Unwatched folders lag by up to the interval |
| c. Notice plus frequent rescans (e.g. hourly) | Freshness matters more than CPU | Small | Low | A full scan every hour |

### Refreshing the result list

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. Rebuild on every change (status quo) | Changes are rare | None | n/a | Jumps and reshuffles |
| b. Skip a refresh whose rows are unchanged, otherwise swap in pre-sorted rows (one reset) and restore the user's place | Results are capped (`kMaxSearchResults`), so comparing rows is cheap | Small | Low | A changed refresh is still a reset (selection and position are restored explicitly) |
| c. Incremental row inserts and removes | Very large, frequently changing result sets | Large: diffing plus fine-grained model signals | Medium | Most complex |

## Decision

Decided with the developer in a `/grill-me` round on 2026-12-09: **b** in each table.

- **Scope.** Live monitoring follows exactly the scanner's rules: the selected roots minus
  the Excluded folders, no symlinks, nothing on a filesystem other than the root's
  (`st_dev`, as `WalkScanner` does). `IsPathUnderOrEqual` / `IsPathExcluded` in
  `PathUtils` are the single implementation of that rule for both the scanner and the
  monitors. `MonitorScope` filters every event in `Indexer::StartLiveMonitoring`, for
  both backends, before it reaches the index. A rename across the scope boundary becomes
  `Removed(old)` when it leaves the scope and `Added(new)` when it enters.
- **Budget.** One `InotifyWatchBudget` per process (GUI and helper alike), shared by every
  root. It is half of `fs.inotify.max_user_watches`, read once at startup. If the value
  can't be read, it is half the kernel minimum (4,096). Every watch takes a slot; deleted,
  moved-out and stopped watches give theirs back. Once a directory is refused, by the
  budget or by the kernel (`ENOSPC`), coverage is reported incomplete.
- **Degraded mode.** The status bar appends "live updates partial (N folders watched)",
  with a tooltip that says what that means and that Elevate watches everything. The
  Automatic Reindex interval also applies while the app stays open: in the GUI when
  unprivileged (a 10-minute check, then a background rebuild that keeps search enabled
  and shows no progress), and in the helper when elevated. "Manual only" (0 hours) is
  never due and never treats a saved index as stale. Before this change, startup rescanned
  every time under "Manual only".
- **Event granularity.** Completed writes only: `IN_CLOSE_WRITE` and `FAN_CLOSE_WRITE`
  replace `IN_MODIFY` and `FAN_MODIFY`. An Added or Modified event stats exactly that path
  (`IFileSystemScanner::StatPath`). A new directory is added as itself: inotify reports its
  contents as their own events.
- **Result list.** Sorting is a total order: ties are broken by full path, so re-sorting
  the same rows never reorders them. A live refresh with unchanged rows does nothing. A
  changed one is sorted before its single reset and keeps the selection, current row,
  focus and the file at the top of the view. A new search starts at the top.
- **Double-click** opens through `doubleClicked`, never `activated`, which also fires on a
  single click under KDE's single-click setting.

## Consequences

- With the measured trees, `indexed` now needs about 151,000 watches (about 29% of the
  limit) instead of all of them. Other applications keep working, and KDE should stop
  asking.
- Folders past the cap get no live updates until the next reindex, and the status bar
  says so. Elevating removes the limitation.
- A file that stays open while it is written (a growing log, a database) shows its new
  size only once it is closed or reindexed. Writes through `mmap` were never reported by
  either mask.
- A background rebuild costs one full scan per interval while the app stays open (48 hours
  by default).
- A rebuild of the scope already being monitored with complete coverage (the Automatic
  Reindex, Rebuild Index Now, the helper's reindex) keeps monitoring running. Changes it reports are held,
  up to 100,000, and applied after the rebuilt pool is swapped in; past that they are
  dropped and coverage is reported incomplete until a rebuild loses none. A rebuild for
  a different scope (a Settings change), or one while coverage is partial, stops and
  restarts monitoring, so unwatched folders and lost changes get a fresh start. Replay
  drains the buffer in batches outside the lock monitors report through, so they never
  wait on it.
- A folder renamed, moved out or moved in is one event that covers its subtree
  (`FileChangeEvent::coversSubtree`, both backends). Indexer drops the old subtree
  (`RemoveEntriesUnderPath`, one pass over the index) and walks the new one with the live
  exclusions. That pass runs under the store's exclusive lock, so a burst of thousands of
  folder moves stalls searches for its length. A deleted folder's contents are reported
  one by one (a folder's watch is dropped just before its parent reports it deleted, and
  is still counted as watched), except below a folder that had no watch, which also
  covers its subtree.
- Coverage is also reported incomplete when the kernel drops events (`IN_Q_OVERFLOW`,
  `FAN_Q_OVERFLOW`), when a root can't be watched, when a root is deleted, renamed away
  or unmounted (its monitor then ends), and when a monitor stops on its own. It reads
  incomplete from the start until each monitor reports, so "live updates partial" shows
  while the initial watches are set up.
- Each monitor applies only changes under its own root: fanotify's filesystem-wide mark
  would otherwise make two roots on one filesystem apply every change twice.
- The walk of a moved-in folder stops when monitoring stops.
- When `fs.inotify.max_user_watches` runs out before the budget (other programs hold the
  rest), the watcher gives back a tenth of the budget, newest watches first and never a
  root, and caps the shared budget where it then stands.
- `truncate(2)` by path opens nothing, so no close-write follows; the new size shows at
  the next write-and-close or reindex.
- In elevated mode `FAN_MARK_FILESYSTEM` also reports changes inside nested btrfs
  subvolumes, which `WalkScanner` does not descend into (another `st_dev`), and
  `MonitorScope` does not check devices; such changes are added live although a scan
  would skip them. Decided in ADR-0017: walks stop at mounts, not at device changes, so
  the scan now enters writable subvolumes, and the scan and every monitor follow one
  rule.
- When the kernel limit runs out in a root holding too few watches to give back its
  share, the other roots' watchers give back the rest on their next pass (within
  150 ms). While coverage is partial, the watched-folder count is reported again when it
  changes, at most once a second.
- Fewer events means fewer tombstones between rebuilds (reclaimed by a rebuild only, as in
  ADR-0007, until ADR-0020).

## How this is checked

- Unit tests: `MonitorScope`, `InotifyWatchBudget`, `ReindexSchedule`, `PathUtils`, and
  `WalkScanner::StatPath`. Real-tree `InotifyWatcher` tests cover exclusions, other
  filesystems (`/dev`), the cap, returning slots and close-write. `Indexer` tests cover
  scope filtering and the coverage merge. `IndexService` has the background-rebuild test.
  `MainWindow` tests cover the in-session reindex, elevation and the partial notice.
  Watcher tests cover a folder recreated at the same path (also while held open and in
  one read batch), folder renames and moves as subtree events, queue overflow, an
  unwatchable root, and the reserve given back at the kernel limit (in a user namespace
  with a lowered `max_inotify_watches`). `Indexer` tests cover renames keeping metadata,
  folder moves without ghosts, the moved-in walk honouring exclusions, buffering and its
  overflow; `IndexService` covers a change surviving a same-scope rebuild.
  `ResultModel`/`ResultView` tests cover stable sort, unchanged refreshes, keeping the
  user's place, and double-click versus single-click activation.
- Not automatable here (needs a person): fanotify `FAN_CLOSE_WRITE` in a real elevated
  session; the helper's in-session reindex loop; whether KDE's prompt stops on the
  developer's desktop.

## Revisit when

- Partial coverage turns out to be common on ordinary home directories (the 50% cap is
  then too low, or the scope too wide).
- Unprivileged fanotify gains filesystem-wide marks (today `FAN_MARK_FILESYSTEM` still
  needs `CAP_SYS_ADMIN`).
- Users need live sizes of files held open for writing (bring back a rate-limited modify
  event).
- A refresh is measured over the ADR-0014 latency budget with a full result set.
- Folder moves are measured stalling searches (then index paths by prefix rather than
  scanning the pool in `RemoveEntriesUnderPath`).
