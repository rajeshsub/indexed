# Architecture

Current system shape. For *why* a decision was made, see `docs/adr/`; for the full
spec/rationale, see `indexed-plan.md`. This document tracks *how the system is now* and
is updated when structure changes (engineering-standards rule 19).

## Components

| Directory | CMake target | Depends on | Responsibility |
|-----------|-------------|------------|----------------|
| `src/core/storage/` | part of `indexed_core` | -- | On-disk/in-memory index: `EntryMeta`, `IndexPool` (flat byte-pool layout, `docs/adr/0006`, with an in-memory path index, `docs/adr/0016`), `IndexStore`, `IndexSerializer` (binary format, `docs/adr/0003`), CRC-32 validation |
| `src/core/search/` | part of `indexed_core` | `storage/` | Query execution: `ISearchEngine` contract, `TokenMatcher` (word-set matching), `SimdSearch` (AVX2/SSE4.2 substring search with runtime dispatch), RE2-backed regex (`docs/adr/0001`) |
| `src/core/indexer/` | part of `indexed_core` | `storage/`, `search/`, `platform/` | Orchestration: `WalkScanner` (`getdents64`+`statx` directory walk, `docs/adr/0002`), `Indexer` (scan/load/monitor control flow), `IndexService` (the GUI's worker: runs every index load, scan, save, Settings change, reload and Trash/Delete off the UI thread, `docs/adr/0014`), `SaveThrottle` (helper live-save pacing), `FanotifyMonitor`/`InotifyWatcher` (`IChangeMonitor` implementations, `docs/adr/0007`), `MonitorScope` (which live events may touch the index: roots minus exclusions), `InotifyWatchBudget` (process-wide cap of half of `fs.inotify.max_user_watches`), `ReindexSchedule` (when the Automatic Reindex is due, `docs/adr/0015`), `StatusFile` (GUI<->helper status handoff) |
| `src/core/platform/` | part of `indexed_core` | -- | `MountEnumerator` (mount/hotplug detection via `/proc/self/mountinfo` + libblkid), `Elevation` (pkexec/PKEXEC_UID handling, `docs/adr/0008`), `HelperLocator` (finds the installed root helper and refuses one that anyone but root could change, `docs/adr/0018`), `WalkBoundary` (where every directory walk stops: mount points and read-only btrfs subvolumes; used by the scanner, the inotify watcher and live folder walks, `docs/adr/0017`) |
| `src/core/settings/` | part of `indexed_core` | -- | `Settings`+`IniFile` (persisted config, schema in `indexed-plan.md` §12.1), `PathUtils` (XDG/portable-mode data dir resolution; the one "path under or excluded" rule the scanner and monitors share), `Logger` (severity-filtered append log, `docs/adr/0009`) |
| `src/ui/` | `indexed_ui_core`, `indexed_ui_widgets`, `indexed` (executable: `main.cpp` only) | `indexed_core`, Qt 6 (Widgets, DBus) | `MainWindow`, search bar, result view/model, Settings/FirstRun dialogs, `IndexFileWatcher`, `UiStallDetector`, `AppIdentity` (window icon built in from `packaging/icons`, desktop file name `indexed`). Only process in the system that is never privileged. The UI thread never does index work, joins a thread, or waits on the file manager over D-Bus (`docs/adr/0014`). |
| `src/helper/` | `indexed-helper` (executable) | `indexed_core` | Privileged process: runs the actual directory scan and live-monitoring, elevated via `pkexec` for the lifetime of the GUI session. Installed root-owned to `/usr/libexec/indexed` by the `.rpm`/`.deb` packages (`docs/adr/0018`) |

`indexed_core` is Qt-free C++20 (testable without a display); `indexed_ui_*` is the only
Qt-dependent code.

## Boundaries and data flow

```
   WalkScanner (getdents64)
           |
           | scan
           v
        Indexer  ----------->  IndexStore (memory + .idx)
                    index               |
   FanotifyMonitor  -------> (apply     | entries
   InotifyWatcher    change)  changes)  |
                                        v
                               SearchEngine (RE2 / SIMD / token)
                                        |
                                        v
                                 Qt MainWindow
```

- **`indexed` (GUI, unprivileged)** and **`indexed-helper` (privileged)** are two separate
  OS processes. The GUI never runs as root; `indexed-helper` is launched once via
  `pkexec` for the GUI session's lifetime (`docs/adr/0008`), from its installed path
  only (`docs/adr/0018`).
- **GUI <-> helper channel:** commands on the helper's standard input (`HelperControl`:
  reload settings, reindex; end of input means stop, so the helper can't outlive the GUI,
  `docs/adr/0019`) plus a shared `StatusFile` for progress. The on-disk index (`.idx`) is whole-file-reload,
  not a delta protocol -- the GUI loads/searches it in-process; it never talks to the
  helper's in-memory state directly.
- **Fallback:** without root, `indexed-helper` cannot use `fanotify` and falls back to
  per-root `inotify` watches (`docs/adr/0007`); the GUI remains fully functional either
  way, only live-monitoring coverage differs. inotify watches only what the scanner
  indexes, and never more than half of `fs.inotify.max_user_watches` per process; past
  that the status bar says live updates are partial (`docs/adr/0015`).

## Key runtime flows

0. **Threading rule (`docs/adr/0014`):** `MainWindow` never does index work itself. It
   posts requests to `IndexService`, which runs them on its worker thread (and Trash/Delete
   on a second thread) and reports back through callbacks that hop to the UI thread. The
   search box is disabled only while a full rebuild or Settings change runs; a newer one
   cancels the running scan. `UiStallDetector` logs any UI freeze over 250 ms, and
   `tests/test_MainWindow.cpp` fails CI if any user action pauses the UI for over 100 ms.
1. **Startup:** GUI resolves data dir (`PathUtils`, portable-mode or XDG) -> loads
   `Settings` -> `IndexService` loads a valid non-stale `.idx` if one exists, otherwise
   scans, then attaches monitoring.
2. **Search:** query text -> `SearchEngine` dispatches to RE2 (regex mode), SIMD substring
   search, or token-set matching (word-level, e.g. `just rosy guitar`) depending on active
   search modes -> results streamed into `ResultModel`/`ResultView`.
3. **Live update:** filesystem change -> `InotifyWatcher` (unprivileged, in the GUI; one
   watch per indexed directory, drawn from the shared `InotifyWatchBudget`) or
   `FanotifyMonitor` (in `indexed-helper` when elevated; one whole-filesystem mark). Both
   report creates, deletes, moves and completed writes (close-after-write, never one event
   per `write()`). `Indexer::StartLiveMonitoring` drops anything outside `MonitorScope`
   (a rename across its edge becomes a remove or an add), then
   `Indexer::ApplyChangeEvent` stats just that path (`StatPath`) and applies it into
   `IndexStore` under lock; a file rename carries its entry over, and a folder renamed,
   moved out or moved in (`coversSubtree`) drops the old subtree and walks the new one. Monitors report coverage; an incomplete one shows as "live
   updates partial" in the status bar. Unprivileged path: `IndexService` runs the
   monitors; the mutation callback reaches `MainWindow`, which debounces
   (`liveRefreshTimer_`, 400 ms) and re-runs the visible query. `ResultView::ApplyResults`
   ignores a refresh whose rows are unchanged, and otherwise swaps in rows already sorted
   by the active column (ties broken by full path) and puts the selection, current row
   and top visible file back. Elevated path: the helper
   saves live changes to `.idx` with an idle gap of at least 2 s (and 5x the last save's
   duration) after each save
   (`SaveThrottle`, via `ReplaceFileForRootWrite`); the GUI's `IndexFileWatcher` (re-arms
   after each rename-replace) asks `IndexService` to reload it in the background, then the
   visible query re-runs.
4. **Settings change:** `IndexService` diffs old vs. new `SelectedRoots` -> incremental
   `IndexPaths`/`RemovePaths` when only one side changed, a full rebuild when both did,
   then saves and restarts monitoring. A newly excluded folder leaves the index first, and
   at once; one no longer excluded needs a full rebuild.
5. **Automatic Reindex while running (`docs/adr/0015`):** every 10 minutes `MainWindow`
   asks `ReindexSchedule` whether the index is past `ReindexIntervalHours`; if so, and the
   app isn't elevated or already rebuilding, `IndexService::RequestBackgroundRebuild`
   rescans without disabling search or showing progress. When elevated, the helper's main
   loop runs the same check. "Manual only" is never due. A rebuild of the scope already
   monitored keeps monitoring running: `Indexer` holds the changes it reports and replays
   them after the rebuilt pool is swapped in.
6. **Move to Trash / Delete:** rows turn grey (pending); `IndexService`'s file-operations
   thread performs them and removes them from the index; the rows disappear on the next
   refresh, and any failures are listed in one non-modal dialog.

## External dependencies

| Dependency | Brought in via | Purpose |
|------------|----------------|---------|
| Qt 6 (Widgets, DBus, Test) | system `find_package` | GUI toolkit; DBus for `FileManager1` reveal-in-folder |
| RE2 | FetchContent (`docs/adr/0004`), pinned to a commit and scanned through `osv-scanner-custom.json` | Regex search backend |
| abseil-cpp | FetchContent | RE2 dependency |
| utf8proc | FetchContent | UTF-8 case-folding/diacritics decomposition |
| GoogleTest/GoogleMock | FetchContent | Test suite |
| libblkid, libudev | system `pkg_check_modules` (optional) | Mount labels, hotplug events |
| linuxdeploy, linuxdeploy-plugin-qt, AppImage runtime, patchelf | downloaded at AppImage build time, pinned by SHA-256 (`packaging/appimage/build-appimage.sh`) | AppImage packaging, not a runtime dependency |
| CPack | part of CMake (`cmake/Packaging.cmake`) | `.rpm`/`.deb` packaging (`docs/adr/0018`) |

## Performance instrumentation

`benchmarks/` (Google Benchmark, `docs/adr/0011`), built only with `-DBUILD_BENCHMARKS=ON`:
`bench_SearchEngine` (substring/token/regex search modes over a synthetic `IndexPool`) and
`bench_WalkScanner` (directory-walk scan over a synthetic on-disk tree). CI's `benchmarks`
job runs both plus test-suite wall-clock duration on every CI run on `main`, tracked as
trend charts via `benchmark-action/github-action-benchmark` (cached history, no gh-pages
write needed).
