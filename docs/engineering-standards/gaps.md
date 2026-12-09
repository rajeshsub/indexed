# Engineering standards: gap audit findings

First audit: 2026-08-22. All 9 gaps found were selected by the developer for closure in
the same session. None deferred or declined.

| # | Gap | Decision | Date |
|---|-----|----------|------|
| 1 | G2 Coverage: `.codecov.yml` target 70% (below 80% floor), no measured-scope config | Closed | 2026-08-22 |
| 2 | G3: no dependency vulnerability scanning wired | Closed | 2026-08-22 |
| 3 | G3/rule 4: `cppcheck` binary unpinned in CI/local, could drift | Closed | 2026-08-22 |
| 4 | G3/rule 27: GitHub Actions pinned to mutable tags, no `concurrency:` on release | Closed | 2026-08-22 |
| 5 | G5: `Logger` had no severity levels, not externally configurable | Closed | 2026-08-22 |
| 6 | G6: no `architecture.md` | Closed | 2026-08-22 |
| 7 | G6/rule 6: em dashes throughout docs/comments/UI strings | Closed | 2026-08-22 |
| 8 | G6/rule 28: no release checksums, unsigned tags, no verification docs | Closed | 2026-08-22 |
| 9 | G8: no execution-timing instrumentation on hot paths | Closed | 2026-08-22 |

See `applied.md` for the verified gate list and what remains unverified (CI-only steps
not exercised by a push this session).

## Test-integrity findings (2026-08-31)

Not standards-selection gaps, but defects the existing tests failed to catch because they
asserted on code paths the running application never reached (rule 3):

| # | Finding | Decision | Date |
|---|---------|----------|------|
| 10 | `ResultView` drag-out was dead in the app -- `ResultModel` never overrode `flags()`, so rows lacked `Qt::ItemIsDragEnabled` and `QAbstractItemView` never called `startDrag`. The DnD tests passed by calling `startDrag`/`BuildDragMimeData` directly. | Fixed + real-gesture test added (`docs/adr/0013`) | 2026-08-31 |
| 11 | Unprivileged live indexing did not refresh the results view, and `WalkScanner` could not scan a single-file path, so `Indexer::ApplyChangeEvent`'s Added path never indexed a new file. `test_Indexer` passed against a mock scanner that ignored the root type. | Fixed + `WalkScanner` file-root tests + `Indexer` mutation-callback tests added | 2026-08-31 |

## Live-monitoring findings (2026-12-09)

Found while diagnosing the inotify exhaustion, result-list refresh and double-click reports
(`docs/adr/0015`):

| # | Finding | Decision | Date |
|---|---------|----------|------|
| 12 | ADR-0007's inotify degraded mode (status-bar notice + interval rescan) was never built: `InotifyWatcher::WatchLimitExceeded()` had no reader, and the watcher ignored Excluded folders and other filesystems, exhausting the per-user limit. | Fixed: watch scope + shared 50% budget, "live updates partial" notice, Automatic Reindex while running (`docs/adr/0015`) | 2026-12-09 |
| 13 | A live Added event for a new directory ran a full multi-threaded scan of it, every thread writing one unsynchronised local (a data race); only one random descendant was indexed and the folder itself never was. | Fixed: `IFileSystemScanner::StatPath`, one `statx`, no walk | 2026-12-09 |
| 14 | "Manual only" Automatic Reindex became a 0-second staleness threshold, so every startup rescanned instead of loading the saved index. | Fixed: `ReindexSchedule` | 2026-12-09 |
| 15 | Live events were applied with no scope check: changes in Excluded folders, and in elevated mode anywhere on the filesystem, were added to the index; `IN_MODIFY` / `FAN_MODIFY` produced one event (and one tombstone) per `write()`. | Fixed: `MonitorScope`, close-write events | 2026-12-09 |
| 16 | `ResultView` had no double-click handler; double-click opened nothing. | Fixed: `doubleClicked` | 2026-12-09 |
| 17 | `IndexStore::ApplyRename` stores the new path with size 0, no mtime and no directory flag, and leaves a renamed directory's descendants under their old paths (inotify re-adds them under the new path, so the old entries linger until a rebuild). Editors that save by writing a temp file and renaming it over the original hit this, so a just-saved file shows 0 B. | Fixed: `ApplyRename` keeps size, dates and attributes; a folder rename covers its subtree (old entries dropped, new path walked); `ApplyAdd` replaces a live entry at the same path, so duplicates are gone too | 2026-12-09 |
| 18 | `FanotifyMonitor` reports a directory move as Removed(old) + Added(the directory only): its contents are not re-added under the new path until a rebuild. Same for a folder moved into scope from an Excluded or unindexed place. | Fixed: folder moves carry `coversSubtree`; Indexer drops the old subtree and walks the new one, with the live exclusions | 2026-12-09 |
| 19 | `InotifyWatcher` lost a folder deleted or moved out and replaced at the same path: its stale watch made the new one look watched, a pending move flushed at batch end removed it again, and its Removed arrived after the new folder's Added. | Fixed: watches detach on delete/move-out, ordered watch table, pending move flushed on the next event | 2026-12-09 |
| 20 | `IN_Q_OVERFLOW` was ignored and a root that could not be watched (or a monitor that stopped on its own) still counted as complete coverage. | Fixed: all three report coverage incomplete | 2026-12-09 |
| 21 | When the kernel's `max_user_watches` ran out before indexed's half, indexed kept every watch it had, leaving other programs none (the desktop then asks to raise the limit). | Fixed: gives back a tenth of its budget, newest watches first, and caps the budget there | 2026-12-09 |
| 22 | Changes made while a rebuild ran were lost: monitoring stopped for the rebuild, and changes applied during it went to the pool the rebuild then replaced. | Fixed: same-scope rebuilds keep monitoring and buffer changes, replayed after the swap (capped; overflow reports coverage incomplete) | 2026-12-09 |
| 23 | Restoring the selection after a live refresh selected row by row (quadratic: about 5 s at 10,000 selected rows, on the UI thread); a view at the top hid rows added above; a new search typed during a refresh kept the old scroll position. | Fixed: one merged selection, top stays top, preserve keyed to the refreshed query | 2026-12-09 |
| 24 | The elevated helper's live coverage never reached the GUI, its WatchingForChanges status showed "0 files", and late local statuses could overwrite the helper's. | Fixed: coverage keys in the status file; statuses ignored while elevated | 2026-12-09 |
| 25 | `IndexPool::FindByPath` scanned the whole pool, under the store's exclusive lock, for every live change. | Fixed: in-memory path index (`docs/adr/0016`) | 2026-12-09 |
| 26 | Second review of the fixes above: every folder in an `rm -rf` triggered a whole-index pass; partial coverage never recovered (rebuilds kept the old monitor); a deleted or renamed root went unwatched while reported complete; a cancelled rebuild cleared the lost-changes flag; with fanotify, two roots on one filesystem applied every change twice; `FAN_Q_OVERFLOW` was ignored; a moved-in folder's walk and a steady event stream could hold up a stop; replay blocked the monitors; coverage read complete before the watches were set up; staging a rebuild took the search lock. | Fixed, each with a test (fanotify overflow needs root: built, not run) | 2026-12-09 |
| 27 | Walks compared `st_dev` instead of mounts (plan §7.1 asks for mounts): nested btrfs subvolumes were skipped (their files never found), bind mounts were entered (files indexed twice; inotify reported their changes under the bind-mount path), and selecting `/` plus a separately mounted `/home` collapsed to `/`, whose walk then stopped at `/home`, so `/home` was never indexed. | Fixed: one walk-boundary rule (`docs/adr/0017`): stop at mount points and read-only subvolumes; nested roots are dropped only when the outer walk reaches them; fanotify keeps a path only if it names the reported folder on the root's mount (needs root to run end to end) | 2026-12-09 |
| 28 | Leftovers from the second review: the inotify reserve came from one root only; the watched-folder count went stale while partial; a new folder was walked twice; every live folder walk started a thread per CPU (about 250 us per tiny folder); the status reader rejected keys a newer helper adds; `IndexLivePath` hashed each path twice. | Fixed: give-back shared through the budget; count re-reported (at most once a second); single-pass walk; helper threads only while folders queue up; unknown well-formed keys ignored; hash once | 2026-12-09 |
