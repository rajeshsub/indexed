Status: Accepted

# 0017. Walks stop at mounts, not at device changes

## Context

`indexed-plan.md` §7.1 says the scanner must not cross mount boundaries "via `statx`
`stx_mnt_id` ... or by comparing `st_dev`". `WalkScanner` and `InotifyWatcher` compared
`st_dev`. ADR-0015 left one question open: in elevated mode, fanotify reported changes
inside nested btrfs subvolumes, which the scan skipped.

Constraints (labels per the engineering standard):

- **Measured** on the developer's Fedora 44 machine (kernel 7.3, btrfs):
  - A nested subvolume has its own `st_dev` but the same mount id as its parent, and
    `STATX_ATTR_MOUNT_ROOT` is not set on it.
  - A bind mount has the same `st_dev` as its source but its own mount id, and
    `STATX_ATTR_MOUNT_ROOT` is set on it.
  - The `BTRFS_IOC_SUBVOL_GETFLAGS` ioctl reports a subvolume's read-only flag without
    privilege, and fails on an ordinary directory.
  - `/` (subvolume `root`) and `/home` (subvolume `home`) are two mounts of one btrfs
    filesystem.

  So the device test was wrong both ways. It skipped subvolumes, whose files users
  expect to find, and it entered bind mounts, which indexed the same files twice. The
  unprivileged watcher also reported changes under the bind-mount path. **Load-bearing.**
- **Inferred from the code, then confirmed by a failing test**
  (`WalkScanner.SelectedRootOnAnotherMountInsideARootIsIndexedOnce`): choosing both `/`
  and `/home` kept only `/`, because nested roots were collapsed by name. The walk of
  `/` then stopped at the `/home` mount, so `/home` was never indexed.
- **Stated** by the developer: the product must simply work from the user's point of
  view.
- **Stated by tool authors, not measured here:** snapshot tools (snapper, btrbk) keep
  read-only subvolumes. Entering them would add one copy of every file per snapshot.
- **Assumed, needs a person:** whether the kernel accepts `FAN_MARK_FILESYSTEM` on a
  btrfs subvolume that is not the filesystem's top level. If it refuses, `IsAvailable`
  fails and the helper falls back to inotify, which follows the same rule.

## Options

| Option | Fits when | Cost now | Extension path | Trade-off |
|--------|-----------|----------|----------------|-----------|
| a. The boundary is the mount: `STATX_ATTR_MOUNT_ROOT` (kernel 5.8+, falling back to `st_dev` before). Subvolumes are entered, read-only ones are not. Live monitoring follows the same rule. | Users see subvolumes as folders | Medium: one shared rule for scan, watcher and live walks, plus a path check for fanotify | Another snapshot convention can be added to the same rule | One `statx` per directory where inotify watches a tree (was one `lstat`) |
| b. Live monitoring matches today's scan: drop fanotify events from another device | Subvolumes should stay invisible | Small | None | Files in subvolumes are never found; bind mounts are still indexed twice |
| c. Enter every subvolume, snapshots included | No snapshot tooling in use | Small | None | Search results and index size multiply by the snapshot count |

## Decision

Option a, agreed with the developer on 2026-12-09.

- `platform/WalkBoundary` holds the one rule. A walk lists every directory it reaches.
  It enters one unless that directory is a mount point, or a btrfs subvolume (another
  device on the same mount) that is read-only. The read-only question is asked only at
  subvolume roots, so ordinary folders cost nothing extra.
- `WalkScanner`, `InotifyWatcher` (initial tree, new folders, folders moved in) and
  `Indexer::AddPathAndSubtree` all use it. A folder moved in is walked with
  `ScanOptions::rootsAreSelected = false`, so a snapshot moved in stays a single folder
  entry. A selected root is always walked: selecting it was the user's choice.
- Walks never cross a mount, not even into a selected root. `CollapseRedundantRoots`
  drops a nested root only when a walk of the outer root would reach it. Every remaining
  root is walked and monitored on its own. Paths that don't exist still collapse by
  name. This supersedes `indexed-plan.md` §18 item 14's rule of collapsing by name
  alone.
- What is redundant depends on what is mounted at the time (a drive's mount point is a
  plain folder while the drive is unplugged). So Settings and the Settings dialog store
  the selection as chosen, only normalized (`NormalizeRoots`: canonical, sorted, no
  duplicates). The scanner and the monitors collapse it when they use it, on worker
  threads, never the UI thread.
- A Settings change that removes a root nested with one that stays rebuilds the
  remaining roots in full. Removing entries under the removed root would also remove
  what the other root still covers.
- fanotify's whole-filesystem mark also reports other subvolumes and mounts of the same
  filesystem. The resolver keeps a path only when it names the reported directory
  (same device and inode) on the root's own mount (`PathNamesDirectoryOnMount`), so
  `/home`'s changes are never applied under `/`.

## Consequences

- Files in writable nested subvolumes (containers, VMs, games, machine images) are found
  and kept up to date live.
- Snapshots appear as folders but are not searched into.
- Bind mounts inside a root are listed and not entered. Their files are found at their
  real path, if that path is in scope.
- `/` and `/home` can both be selected and are both indexed. A `/home` that a user's
  earlier save already collapsed away has to be added again in Settings. Choosing `/`
  while `/data` (same mount) is listed now keeps both entries in the list; indexing
  treats them as one.
- A newly indexed subvolume shows up after the next rebuild. Live changes add its new
  files until then.
- Every walk statxes each directory once. The scanner and `InotifyWatcher` carry the
  parent's device down the walk (`WalkDeviceStack`, `DeviceIfWalkEnters`); only a single
  directory with no
  walk around it (a root being collapsed, a folder moved in) also statxes its parent
  (`DeviceIfWalkEntersPath`). Measured on warm caches: 25,360 folders under `/usr` take 23 ms
  this way against 74 ms when each folder also statxes its parent; 699,912 folders
  take 1.3 s against 4.9 to 6.7 s.

## How this is checked

- `WalkBoundary.*`: the rule as a pure function, including the fallback for old
  kernels. It is also tested on real directories: a mount point, a subvolume, a
  snapshot, and a bind mount made in a user and mount namespace.
- `WalkScanner.FilesInANestedSubvolumeAreIndexed`,
  `ReadOnlySubvolumeIsListedButNotEntered`,
  `BindMountInsideARootIsListedButNotEnteredAgain`,
  `SelectedRootOnAnotherMountInsideARootIsIndexedOnce` and
  `UnselectedRootIsEnteredOnlyWhereAWalkWould`.
- `InotifyWatcher.NestedSubvolumeIsWatched` and
  `BindMountIsNotWatchedAndChangesKeepTheirRealPath`.
- `Indexer.MovedInSnapshotIsAddedButNotWalked`.
- `PathUtils.CollapseRedundantRootsKeepsANestedRootOnAnotherMount`,
  `PathUtils.NormalizeRootsKeepsNestedEntriesSortedWithoutDuplicates`,
  `Settings.NestedRootSurvivesSaveAndLoadWhateverIsMounted` and
  `IndexService.RemovingOneOfTwoNestedRootsRebuildsTheOther`.
- `FanotifyMonitor.PathCheckAcceptsTheRealPathOnly`.
- The btrfs tests run where the build tree is on btrfs and skip elsewhere. The mount
  tests skip where user namespaces are unavailable.
- Not automatable here (needs a person): fanotify in a real elevated session with both
  `/` and `/home` selected on btrfs, and whether the kernel accepts the
  whole-filesystem mark on a subvolume.

## Revisit when

- Users report snapshots they want searched (then make snapshots a setting rather than a
  fixed rule).
- A snapshot tool is found that keeps writable snapshots inside indexed trees.
- `statx` gains a subvolume-root attribute (proposed as `STATX_ATTR_SUBVOLUME_ROOT`),
  which would replace the ioctl.
