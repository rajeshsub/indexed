# indexed

Blazing fast file search for Linux. `indexed` builds a full index of your local
filesystems and returns results as you type, with no perceptible delay even across
millions of files. It is a feature-for-feature Linux port of
[winindex](https://github.com/rajeshsub/winindex).

![Platform](https://img.shields.io/badge/platform-Linux-blue)
![Language](https://img.shields.io/badge/language-C%2B%2B20-orange)
![License](https://img.shields.io/badge/license-MIT-green)
![CI](https://github.com/rajeshsub/indexed/actions/workflows/ci.yml/badge.svg)
[![Dependency Scan](https://github.com/rajeshsub/indexed/actions/workflows/dependency-scan.yml/badge.svg)](https://github.com/rajeshsub/indexed/actions/workflows/dependency-scan.yml)

![indexed regex search](src/assets/2.png)

---

## Features

- **Instant search** -- results appear as you type, debounced at 150 ms
- **Parallel directory-walk scanning** -- a `getdents64` + `statx` walker, parallelized
  across a thread pool (no raw on-disk filesystem structure to shortcut through on Linux
  -- see `docs/adr/0002-directory-walk-scanning-strategy.md`)
- **Live monitoring** -- fanotify whole-mount monitoring via a privileged helper, with an
  inotify fallback when unprivileged (see "Privileged monitoring" below for its limits).
  Only completed writes are reported, so a file that stays open while it grows (a log, a
  download in progress) shows its new size once it is closed
- **Regex support** -- powered by [RE2](https://github.com/google/re2); toggle with Alt+1
- **SIMD-accelerated substring search** -- AVX2/SSE4.2 on x86-64 with runtime dispatch;
  scalar on aarch64 in v0.1.0
- **Word-level matching** -- queries with spaces, underscores, or hyphens match filenames
  by token set, so `just rosy guitar` finds `LedZep_Just-Rosy_June-Bug_guitar.flac`
- **Search modes** -- case-sensitive, whole-word, match full path, ignore diacritics
- **Portable mode** -- place an `indexed.conf` next to the executable and all data stays
  in that directory
- **Persistent index** -- serialized to disk (CRC-32 validated) and loaded on startup;
  only rebuilt when stale, corrupt, or missing. This is a cached index kept current by
  live monitoring and periodic rescans, not a transactional, always-exact snapshot of the
  filesystem -- changes made while `indexed` isn't running are picked up on the next
  startup's staleness check or reindex, not retroactively replayed (see
  `docs/adr/0007-fanotify-vs-inotify-monitoring.md`)
- **Symlinks are not indexed** -- both symlinked files and symlinked directories are
  skipped during scanning and are not searchable. This is a deliberate policy applied
  consistently, including to explicitly configured index roots (see
  `docs/adr/0002-directory-walk-scanning-strategy.md`)
- **Mounts, btrfs subvolumes and snapshots** -- indexing stays on the mount of each
  indexed folder: another filesystem or a bind mount inside it is listed as a folder but
  not entered (add it as a folder of its own to index it; `/` and a separately mounted
  `/home` can both be indexed). Nested btrfs subvolumes are ordinary folders and are
  indexed; read-only subvolumes (snapper or btrbk snapshots) are listed but not searched
  into, so a file doesn't show up once per snapshot. Live updates follow the same rules
  (see `docs/adr/0017-walks-stop-at-mounts.md`)
- **Context menu** -- open file, open containing folder, copy full path, copy filename,
  cut (move), delete (to Trash), drag-and-drop out to file managers
- **Smart exclusions** -- pseudo-filesystems, container storage, and Flatpak data are
  excluded by default; fully user-configurable

`indexed` is **GUI-only** -- there is no CLI query mode (a deliberate scope decision; see
the Decisions Log in `indexed-plan.md` §18).

---

## How it works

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

The indexer/monitor runs in a separate privileged process (`indexed-helper`, elevated via
`pkexec` for the lifetime of the GUI session -- see
`docs/adr/0008-privileged-helper-and-elevation.md`); the GUI itself never runs as root and
only loads/searches the on-disk index in-process.

---

## Install

Each [release](https://github.com/rajeshsub/indexed/releases) has an `.rpm` (built on
Fedora 44), a `.deb` (built on Ubuntu 24.04) and an AppImage. Install a package if you
want **Index > Elevate for Full-System Access**:

```bash
sudo dnf install ./indexed-*.x86_64.rpm   # Fedora
sudo apt install ./indexed_*_amd64.deb    # Ubuntu, Debian
```

The packages install `indexed` and its root helper, `/usr/libexec/indexed/indexed-helper`.

The AppImage bundles Qt and runs without installing anything:

```bash
chmod +x indexed-x86_64.AppImage
./indexed-x86_64.AppImage
```

It doesn't contain the root helper, so on its own it runs unelevated (see "Privileged
monitoring"). With a package installed as well, the AppImage elevates through the
package's helper.

Each release also publishes a `SHA256SUMS` file. Verify what you downloaded before
running it:

```bash
sha256sum -c --ignore-missing SHA256SUMS
```

Git tags are not currently GPG-signed (docs/adr/0010-release-integrity-verification.md);
the checksum above confirms the download matches what CI built and published for that
tag, not that the tag itself was signed by the maintainer.

---

## Settings

Available from the menu bar (First-Run dialog shows the same fields on first launch):

- **Paths to index** -- add/remove the mounts or directories indexed
- **Automatic Reindex** -- "Manual only", or an interval in hours/days. The interval
  applies at startup and also while `indexed` stays open: once the index is that old it is
  rebuilt in the background, and search keeps working on the current index meanwhile.
  "Manual only" never rebuilds on its own (Index > Rebuild Index Now does)
- **Excluded folders** -- pseudo-filesystems, container storage, and Flatpak data are
  excluded by default; add/remove your own. A folder you add leaves the results at once;
  removing one rebuilds the index
- **Portable mode** -- place an `indexed.conf` next to the executable to keep all data
  (index, settings, logs) in that directory instead of `$XDG_*`

## Shortcuts

| Shortcut | Action |
|----------|--------|
| `Alt+1` | Toggle Regular Expression |
| `Alt+2` | Toggle Case Sensitive |
| `Alt+3` | Toggle Whole Word |
| `Alt+4` | Toggle Match Path |
| `Alt+5` | Toggle Ignore Diacritics |
| `Up` / `Down` (in search box) | Move selection in the result list |
| `Enter` / double-click | Open selected file |
| `Ctrl+Enter` | Open containing folder |
| `Ctrl+C` | Copy file(s) (paste into a file manager copies the file; plain-text path elsewhere) |
| `Ctrl+X` | Cut file(s) (paste into a file manager moves the file) |
| `Delete` | Move to Trash |
| `Shift+Delete` | Delete permanently (asks first) |

Characters in a file name that don't show, or that reorder the text around them, appear as
symbols or as `[U+202E]`. Trash and Delete refuse a file whose folder was replaced by a link
since it was indexed, and the Trash can't take a name that isn't valid UTF-8.

Drag a result onto a file manager to copy it there. `Ctrl+X` and drag-copy
follow the freedesktop `text/uri-list` and `x-special/gnome-copied-files`
conventions understood by Nautilus, Nemo, Caja, and Thunar; Dolphin pastes a
copy in every case.

## Privileged monitoring

Full-system live monitoring uses `fanotify`, which requires root. **Index > Elevate for
Full-System Access** asks for an administrator password through polkit and runs
`indexed-helper` as root until you close `indexed`, or it stops for any other reason (see
`docs/adr/0008-privileged-helper-and-elevation.md` and
`docs/adr/0019-helper-controlled-through-its-input.md`). Without elevation, `indexed` still
works fully, falling back to unprivileged `inotify` watches per indexed root.

What runs as root, and what it can see:

- Only the helper the `.rpm` or `.deb` installed. `indexed` won't run a helper that anyone
  but root could change, so a copy in a build folder or inside the AppImage is never used
  (`docs/adr/0018-helper-ships-in-native-packages.md`). The GUI itself never runs as root.
- The helper reads file names, sizes and dates under the folders you index, including
  folders your account can't open, such as other users' homes and `/root`. It doesn't read
  file contents.
- Those names end up in your index (`~/.cache/indexed/indexed.idx`), which is saved
  readable only by you (mode 0600), as are the helper's status file and log.

`inotify` needs one watch per folder, and `fs.inotify.max_user_watches` is a single
limit shared by every program you run (desktop, file managers, editors, sync clients).
So unelevated `indexed` watches only the folders it indexes (Excluded folders, other
mounts, snapshots and symlinks are skipped) and never takes more than half of that limit. If
your indexed folders need more than that, the folders past the cap get **no live
updates**: the status bar shows "live updates partial (N folders watched)", changes in
the unwatched folders appear at the next Automatic Reindex or Index > Rebuild Index
Now, and **Index > Elevate for Full-System Access** (fanotify, one watch for the whole
filesystem) lifts the limit. Raising `fs.inotify.max_user_watches` also helps; `indexed`
reads it at startup (see `docs/adr/0015-live-monitoring-scope-and-refresh.md`).

If other programs have already used up the system limit before `indexed` reaches its
half, `indexed` gives back a tenth of its share (the most recently watched folders,
taken from every indexed root if one alone doesn't hold enough) and stays below that, so the desktop doesn't start asking you to raise the limit; those
folders then count as unwatched. "Live updates partial" also appears when the system
drops change notifications because they arrived faster than they could be read, when a
root can't be watched or goes away, and briefly at startup while the folders are being
watched; in every case Index > Rebuild Index Now catches up at once and starts watching
afresh. In elevated mode the same notice reflects the helper's monitoring.

Changes made while the index rebuilds (the Automatic Reindex, or Rebuild Index Now with
the same folders) are kept and applied once the rebuild finishes. A burst of more than
about 100,000 changes during one rebuild is more than `indexed` holds on to; it then
shows "live updates partial" until the next rebuild.

Running `indexed` from a source build? Build and install the package once for the
helper, and the build-tree GUI will use it (see "Building the packages").

---

## Screenshots

| Substring search | Regex search | Settings |
|---|---|---|
| ![Substring search](src/assets/1.png) | ![Regex search](src/assets/2.png) | ![Settings dialog](src/assets/3.png) |

---

## Building

### Requirements

| Tool | Minimum version |
|------|----------------|
| Linux kernel | 5.4 to run; 5.9 for full fanotify monitoring |
| CMake | 3.28 |
| GCC or Clang | C++20 support |
| Qt 6 | Widgets + DBus (system package, e.g. `qt6-qtbase-devel` on Fedora) |
| Git | any recent |
| Python 3 | any recent (a test of `tools/deps_inventory.py`) |

Third-party dependencies (**re2**, **abseil**, **utf8proc**, **GoogleTest**) are fetched
automatically by CMake's `FetchContent` -- no manual installation needed. Each is pinned
to a full commit, and CI checks those commits for known vulnerabilities through
`osv-scanner-custom.json`, which `tools/deps_inventory.py` keeps in step with
`CMakeLists.txt`.

**Platform testing:** this is a solo side project. Day to day it runs on Fedora 44 with
KDE Plasma (Wayland). CI builds and installs the `.rpm` on Fedora 44 and the `.deb` on
Ubuntu 24.04 and runs the test suite on Ubuntu, but the GUI hasn't been used on other
distributions or desktops. If you hit an issue there,
[open an issue](https://github.com/rajeshsub/indexed/issues).

### Quick build

```bash
./build.sh debug
./build.sh release
```

Or with CMake presets directly:

```bash
cmake --preset linux-gcc-release
cmake --build --preset linux-gcc-release
```

### Running tests

```bash
./build.sh test
```

### Running benchmarks

Off by default (`docs/adr/0011-benchmark-tooling.md`); build with
`-DBUILD_BENCHMARKS=ON` to enable:

```bash
cmake --preset linux-gcc-release -DBUILD_BENCHMARKS=ON
cmake --build --preset linux-gcc-release --target bench_SearchEngine bench_WalkScanner
./build/release/benchmarks/bench_SearchEngine
./build/release/benchmarks/bench_WalkScanner
```

CI tracks both, plus test-suite duration, as trend charts on every run on `main`.

### Building the packages

```bash
packaging/build-package.sh rpm   # on Fedora; needs rpm-build
packaging/build-package.sh deb   # on Ubuntu or Debian; needs dpkg-dev
```

The package lands in `build/package/`. On Fedora without `rpm-build`, a container works:

```bash
podman run --rm -v "$PWD":/src:Z -w /src registry.fedoraproject.org/fedora:44 bash -c \
  'dnf install -y cmake gcc-c++ make git qt6-qtbase-devel libblkid-devel rpm-build python3 &&
   packaging/build-package.sh rpm'
```

### Building the AppImage

```bash
packaging/appimage/build-appimage.sh
```

Configures/builds a release tree if needed, then uses **linuxdeploy** +
**linuxdeploy-plugin-qt** (fetched on first run at pinned versions, checked against their
SHA-256, and cached under `packaging/appimage/tools/`) to produce `packaging/appimage/indexed-x86_64.AppImage`.

---

## Project structure

```
indexed/
  src/
    core/       indexer/, search/, settings/, storage/, platform/ (Qt-free, C++20)
    ui/         Qt MainWindow, search bar, result view
    helper/     privileged indexer + fanotify monitor entry point
  tests/        GoogleTest/GoogleMock unit tests
  benchmarks/   Google Benchmark perf tests (opt-in, -DBUILD_BENCHMARKS=ON)
  docs/adr/     Architecture Decision Records
  docs/architecture.md   Current system shape (components, data flow, runtime flows)
  packaging/
    indexed.desktop, icons/, metainfo/  desktop integration + AppStream metadata
    polkit/       polkit policy template for indexed-helper elevation
    appimage/     build-appimage.sh, AppImage output (gitignored)
    build-package.sh, check-installed-package.sh   .rpm/.deb build and install check
  tools/        deps_inventory.py (dependency pins and the OSV scan list)
  .github/workflows/  CI: lint, build+test (including root helper tests), ASAN,
                      coverage, benchmarks, dependency scan, .rpm/.deb packages,
                      release (packages and AppImage on tag)
  CMakeLists.txt
  CMakePresets.json
  build.sh      Convenience wrapper: build.sh [debug|release|asan|test|all|clean]
  indexed-plan.md   Full implementation plan and milestones
```

---

## Development setup

```bash
sudo apt-get install -y cppcheck=2.13.0-2ubuntu3  # pin matches .github/workflows/ci.yml
pip install pre-commit
pre-commit install
pre-commit install --hook-type pre-push
```

`pre-commit install` wires commit-time checks (clang-format, cppcheck).
`pre-commit install --hook-type pre-push` wires the pre-push gate that builds and runs
the full test suite before a push. `cppcheck` itself is a system dependency the
pre-commit hook shells out to (unlike clang-format, which pre-commit installs and pins
itself in `.pre-commit-config.yaml`) -- install the exact version above so local runs
match CI (rule 4 in the engineering-standards this repo follows).

To run all checks on the full codebase (one-time cleanup):

```bash
pre-commit run --all-files
```

---

## License

MIT
