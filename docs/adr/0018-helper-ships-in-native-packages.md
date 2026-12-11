Status: Accepted

# 0018. The root helper ships in .rpm and .deb packages

## Context

The GUI ran `pkexec indexed-helper` and relied on PATH to find it. Nothing put the helper
on PATH: the AppImage keeps it inside its own mount and a build-tree run keeps it in the
build folder, so Elevate failed in both. Running either copy wouldn't have been safe
anyway. pkexec runs the program as root, and a file the user's account can change lets
any program running as that user swap it before the password is typed. Root also can't
read inside a user's AppImage mount, since FUSE refuses other users, root included.

Constraints:

- One user today (stated); releases are public on GitHub (measured).
- **Root only runs a file that only root can change** (security; the decision rests on
  this).
- An AppImage doesn't install system files (AppImage guidance).
- polkit matches an action to a program by its exact `exec.path` (polkit manual).

## Options

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. `.rpm`/`.deb` install the helper root-owned in `/usr/libexec/indexed`, with a policy naming that path; the GUI runs pkexec on it | Desktop tools with a root helper (GParted and Timeshift ship this way) | Medium: CPack, two CI jobs | Low | The AppImage alone can't elevate |
| b. The app copies its helper to a root-owned path on first Elevate | No package-manager route exists | Medium: install and update flow | Low | Not a Linux convention; the copy still trusts a user-writable source |
| c. pkexec the helper sitting next to the GUI | A developer's own machine | Low | Low | Root runs a user-writable file; fails from an AppImage |

## Decision

Option a. CMake installs the helper to `${libexecdir}/indexed/indexed-helper` and
generates the polkit policy with that `exec.path`. The GUI looks for the helper at the
path it was built with and at `/usr/libexec/indexed/indexed-helper`, and uses it only if
the file and every folder above it are owned by root and writable only by root or group root
(`HelperLocator`). It runs `/usr/bin/pkexec` by full path, checked the same way, since a
fake `pkexec` earlier in PATH could catch the password. With no trusted helper or
pkexec, Elevate says the package is needed and runs nothing. CI builds the `.rpm` on
Fedora and the `.deb` on Ubuntu, installs and checks each, and the release ships both
beside the AppImage, which now holds the GUI only.

ADR-0008's pkexec-on-demand, session-lifetime helper and root-write rules are unchanged.

## Consequences

- Elevate works from any GUI, packaged, built from source or AppImage, once the package
  is installed.
- A build-tree GUI runs the installed helper even when its own build is newer. The status
  file already tolerates a helper of another version.
- The `.deb` is built on Ubuntu 24.04 and the `.rpm` on Fedora 44. Older releases of
  either may lack the Qt or glibc they link against and would need their own build.
- With only the AppImage, `indexed` runs unelevated (inotify).

Checked by the `HelperLocator` tests, the policy `exec.path` test, CI's package jobs
(`packaging/check-installed-package.sh`) and the `HelperElevated` tests, which CI runs as
root.

## Revisit when

- polkit or the major distributions move desktop tools from pkexec to D-Bus-activated
  helpers.
- A distribution packages `indexed` in its own repositories.
