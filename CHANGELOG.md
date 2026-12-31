# Changelog

All notable changes to this project are documented in this file.
The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

## [0.7.0] - 2026-12-31

### Fixed
- The root helper stops when you close `indexed`. It used to keep running as
  root until the machine shut down. If you elevated with 0.6.0 or earlier,
  restart the computer once after updating.
- Settings changes and Rebuild Index Now work while elevated.
- A folder you exclude leaves the results at once, and one you stop excluding
  comes back. Both used to wait for the next rebuild.
- Memory no longer grows while other programs create and delete many files.
- Open, Copy, Cut and Delete act on the right file when its name isn't valid
  UTF-8. Move to Trash refuses such a name and says why.

### Changed
- Characters in file names that don't show or that reorder the text around
  them are made visible.
- The release tools are pinned to exact versions and checksums, and a release
  waits for the dependency scan.

### Security
- Scanning and deleting no longer follow a folder that was replaced by a link
  after it was indexed.
- The root helper refuses settings and index files built to use up memory, and
  opens only folders and regular files as roots.
- The programs in the `.rpm` have the same compiler hardening as those in the
  `.deb`.
- abseil is updated to 20240722.2 (CVE-2025-0838).

## [0.6.0] - 2026-12-11

### Added
- `.rpm` and `.deb` packages. They install `indexed` and its root helper, which
  Index > Elevate for Full-System Access needs. Without one, Elevate says
  what to install.
- Each GitHub release carries its notes from this changelog.

### Fixed
- Elevate for Full-System Access works again. It looked for `indexed-helper`
  on PATH, where nothing installed it, so it failed from the AppImage and
  from a source build.
- The index is saved readable only by you. After an elevated session, the
  GUI's next save could leave names from other users' folders readable by
  others.

### Changed
- The AppImage no longer contains the root helper, since root can't run a
  program from inside a mounted AppImage. Install the package to elevate;
  the AppImage then uses its helper.
- Third-party libraries are pinned to exact commits, and the dependency scan
  now checks them for known vulnerabilities.
- The README says what the root helper reads and where its output goes.

### Security
- Elevate only runs a helper that root owns and nobody else can change, so
  another program running as you can't swap it before you type the password.

## [0.5.0] - 2026-12-11

### Fixed
- `indexed` no longer uses up the system's inotify watch limit (KDE kept
  asking to raise it). Unelevated, it watches only the folders it indexes,
  skipping Excluded folders, other filesystems and symlinks, and never more
  than half of `fs.inotify.max_user_watches`.
- Sorting by Size (or any column) stays put while files change: a live
  refresh with unchanged results does nothing, a changed one keeps the sort,
  the selection and the scroll position, and rows of equal size no longer
  reshuffle.
- Double-clicking a result opens it, whatever the desktop's click setting.
- Changes inside Excluded folders, and in elevated mode anywhere outside the
  indexed paths, no longer get added to the index or refresh the results.
- A folder created while `indexed` runs now shows up in search right away.
- "Manual only" Automatic Reindex no longer rescans on every startup.
- A renamed file keeps its size and date (an editor's save-by-rename used to
  show the file as 0 B), and a file reported twice no longer appears twice.
- Renaming or moving a folder no longer leaves its old contents behind in
  search, and a folder moved into an indexed location gets its contents
  indexed, elevated or not.
- A folder deleted or moved away and recreated at once is watched again.
- When another program has used up the system's inotify watches, `indexed`
  gives some of its own back instead of holding on to all of them.
- Changes made while the index is rebuilding are no longer lost.
- Live refreshes with thousands of selected rows no longer freeze the
  window; a list scrolled to the top shows new rows at the top; a new search
  typed during a refresh starts at the top.
- In elevated mode the status bar shows whether live updates are partial,
  instead of "0 files".
- Selecting both `/` and a separately mounted `/home` indexes both; `/home`
  used to be dropped and never indexed.
- Files inside nested btrfs subvolumes are indexed and kept up to date;
  read-only subvolumes (snapshots) are listed but not searched into.
- A bind mount inside an indexed folder no longer indexes the same files
  twice or reports their changes under the wrong path.
- In elevated mode, changes on another mount of the same btrfs filesystem
  (such as `/home` when `/` is indexed) are no longer added under the wrong
  folder.
- With several indexed folders, giving inotify watches back to other
  programs now takes them from every folder, not just one.
- The "N folders watched" count stays current while live updates are
  partial.
- A status file from a newer `indexed-helper` no longer breaks the status
  bar.
- A folder moved into an indexed location no longer starts a thread per CPU
  to walk it.
- The taskbar and window switcher show the `indexed` icon instead of a
  generic one (on Plasma Wayland, a "W"), even when no `.desktop` file is
  installed.

### Changed
- New app icon: a file listing under a magnifier, redrawn to stay clear at
  taskbar sizes.
- Settings keeps the indexed folders as chosen: adding `/` no longer removes
  `/data` from the list. A folder the outer one already covers is still
  indexed once.
- Live updates report a file once its write completes, not once per write;
  a file held open while it grows shows its new size when it is closed.
- The Automatic Reindex interval also applies while `indexed` stays open;
  the rebuild runs in the background with search still available.
- When not every folder can be watched, or the system drops change
  notifications, the status bar says "live updates partial" and its tooltip
  explains what that means and how to catch up.

## [0.4.0] - 2026-09-25

### Fixed
- Removed roots no longer reappear after a restart (e.g. a drive reindexed
  under a new mount point showed up under both).
- Elevated mode saves the index again; rebuilds and settings changes were
  silently failing since 0.3.1's crash-safe saves.
- Elevated mode now picks up every index update, not just the first.
- Elevated mode reflects live file changes within seconds instead of only
  after a full rebuild.
- Index saves now fsync the containing directory too, closing a
  crash-right-after-save data-loss window.
- Size column sort no longer drops on a new search.

### Changed
- The search window no longer freezes: index loading, rebuilds, settings
  changes, elevated reloads, and Trash/Delete all run in the background.
- Closing the window during a rebuild is now immediate.
- Declining the elevation prompt returns to local indexing instead of
  hanging.
- Typing no longer waits on the previous search.
- Reveal in File Manager no longer blocks on a slow/missing file manager.
- UI freezes over 250 ms are logged as WARNINGs.
- `indexed.log` must be user-owned; a root-owned one from an older version
  is replaced on next elevation.

### Security
- `indexed-helper` (root) validates every directory in a path before
  opening it, refusing a symlink swapped in mid-operation, planted pipes,
  or hard links.
- Index files are validated against their declared size before parsing.

## [0.3.1] - 2026-09-18

### Fixed
- Selected result and keyboard focus no longer drop every few seconds under
  a monitored, actively-changing folder: a live-monitoring refresh reset the
  result list wholesale, losing selection/focus even when the selected file
  was untouched. Selection now follows the row by path across the refresh.
- Index persistence is now crash-safe: the on-disk index is written to a
  temp file, fsynced, and renamed into place instead of being truncated in
  place, so an interruption mid-write can no longer destroy the last good
  index.
- Fixed a heap-use-after-free: saving the index while a live-monitoring
  mutation was landing on another thread could read the index pool's
  backing storage mid-reallocation. Both save paths now hold the same lock
  as every other pool access.
- Benchmark delta table now actually shows a comparison instead of always
  reporting "nothing to compare against" (a CI cache-key collision between
  two unrelated jobs).

### Changed
- The serialized index format now rejects files with trailing bytes past
  the declared payload, tightening the existing CRC-based validation.
- Documented, in the README, two already-deliberate but previously implicit
  policies: symlinks are never indexed, and the persisted index is a
  monitored cache, not a transactional snapshot. Tombstone reclamation is
  confirmed rebuild-only (no separate compaction pass) and recorded as a
  permanent decision in `docs/adr/0007`.

Full test suite green; clang-format and cppcheck clean; new tests cover
persistence-failure paths, sustained mutation churn, and concurrent
index reload against live monitoring (the last of which is what caught
the use-after-free above).

## [0.3.0] - 2026-08-31

### Added
- `Shift+Delete` in the result list permanently deletes the selected file(s)
  after a confirmation dialog; plain `Delete` still moves to Trash without
  asking (`docs/adr/0013`).
- Right-click Copy and Cut entries in the result context menu, matching the
  `Ctrl+C` / `Ctrl+X` behaviour.

### Changed
- `Ctrl+C` now copies the file object, not just its path: pasting into
  Nautilus, Nemo, Caja, or Thunar copies the actual file, while a plain-text
  path is still available for text editors. `Ctrl+X` is its move-on-paste
  counterpart. Supersedes `docs/adr/0005` with `docs/adr/0013`.

### Fixed
- Live monitoring changes now reach the results view. A file created, copied
  in from a USB drive or network share, or deleted under a monitored folder
  did not change the visible search results until a manual "Rebuild Index
  Now": `WalkScanner` could not scan a single-file path (so newly added files
  were never indexed), and even a correct index change did not refresh the
  on-screen query. Both are fixed; bursts of changes are coalesced into one
  refresh.
- Live monitoring no longer loses files that already exist inside a directory
  the moment it appears. `mkdir d && touch d/f`, or moving an already-populated
  folder into a watched location, created a window between the directory
  existing and `inotify` watching it during which the kernel reported nothing;
  `InotifyWatcher` now walks the new directory's current contents and reports
  them, in addition to watching it for future changes.
- Dragging a result row out to a file manager now works. `ResultModel` did
  not mark its rows drag-enabled, so the view never started the drag.
- Crash on first launch: `IndexStore::AddEntry` was called concurrently by
  `WalkScanner`'s worker threads without a lock, corrupting the staging pool's
  heap ("double free or corruption"). It now takes the same exclusive lock as
  every other store mutator.
- Adding a root in Settings now behaves like a real reindex: it shows
  "Indexing…" and disables search while scanning, honors excluded folders,
  persists the updated index to disk (previously a restart within the reindex
  interval silently resurrected the pre-change index), and restarts live
  monitoring so the new root is watched.
- Clearing the search box (or backspacing below 2 characters) now clears the
  result list instead of leaving the previous query's results on screen; a
  search still in flight when the box is cleared can no longer repopulate it.
- Token-set search now matches per-token substrings, not exact tokens:
  `just rosy guit` keeps matching `LedZep_Just-Rosy_June-Bug_guitar.flac`
  while the last word is still being typed (search-as-you-type parity with
  winindex's documented behavior). Query tokens still never match across a
  separator.
- AppImage no longer segfaults at startup on distros built with RELR
  relocations (Fedora 40+, Ubuntu 24.04+): linuxdeploy's bundled patchelf
  0.15.0 silently corrupted every bundled library; the build script now
  fetches patchelf 0.19.1 and points linuxdeploy at it via `$PATCHELF`.
- `packaging/indexed.desktop` no longer lists two main XDG menu categories.

### Changed
- RegexSearch: two-phase RE2 matching -- a cheap boolean-only `PartialMatch` filters every
  entry first (RE2 takes its fast DFA-only path when no output is requested), and only
  entries that pass pay the slower capturing call to extract the match span. ~1.75-1.8x
  throughput at 100k/1M-entry scale.
- TokenSetSearch: name-token spans are now cached in `IndexPool` at index-build/load time
  instead of being re-tokenized on every search (`docs/adr/0012-cached-name-token-spans.md`).
  ~1.75x throughput at 1M-entry scale; `matchPath`/`ignoreDiacritics` searches are unaffected
  (still live-tokenized, as before).

### Added
- CI: benchmark results are now rendered as a markdown table directly in the job summary,
  readable without expanding the "Run benchmarks" step log.
- Packaging: AppStream metainfo, app icon set (`packaging/icons/`), AppImage build
  script (`packaging/appimage/build-appimage.sh`, linuxdeploy + linuxdeploy-plugin-qt),
  CI `release` job that builds and attaches the AppImage to a GitHub Release on `v*`
  tags. README rewritten with Settings/Shortcuts/Releases/privileged-monitoring
  documentation (M6).
- Live monitoring & privileged helper: `InotifyWatcher` (unprivileged, default),
  `FanotifyMonitor` + `indexed-helper` binary for full-system monitoring, pkexec/polkit
  session-lifetime elevation with `PKEXEC_UID`-based root-write hardening, signal/status-file
  control channel, GUI index reload on change, mountinfo-poll hotplug detection (M5).
- Qt GUI: `MainWindow` with debounced search, virtual `ResultModel`/`ResultView`
  (Name/Path/Size/Date, sortable, drag-out), `SearchLineEdit`, open/reveal/copy/cut/trash
  actions, First-Run and Settings dialogs, About dialog (M4).
- Scanner & indexer: `WalkScanner` (parallel `getdents64`/`statx` walk with exclusions
  and symlink/mount handling), `Indexer` orchestration (build/load/save/stale/incremental),
  `MountEnumerator`, `Settings`/`IniFile`/`PathUtils`/`Logger` (M3).
- Search engine: `SearchEngine`, `SimdSearch` (AVX2/SSE4.2 runtime dispatch, scalar on
  aarch64), `TokenMatcher`, utf8proc case-fold/diacritics handling, `ISearchEngine` (M2).
- Core data model & storage: `FileEntry`/`EntryMeta`, `IndexPool`, `IndexStore`,
  `IndexSerializer` with binary format v1 and round-trip tests (M1).
- Project scaffold: top-level CMake + presets, FetchContent dependencies (googletest,
  abseil, re2, utf8proc), `indexed_core`/`indexed`/`indexed-helper` targets, CI, repo
  hygiene files, and ADRs recording the structural decisions made before implementation
  (M0).
