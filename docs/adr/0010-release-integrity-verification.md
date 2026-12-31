Status: Accepted

## Context

Tagged releases publish a prebuilt `indexed-x86_64.AppImage` to GitHub Releases (README
"Releases"). An engineering-standards audit flagged that the release carries no integrity
proof: no checksums, no signed tags, no verification instructions. A stranger downloading
the AppImage currently has no way to confirm it matches the tagged source.

## Options

| Option | Fits when | Cost now | Extension path | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. SHA-256 checksums generated in CI, published alongside the artifact; signed tags deferred | Solo maintainer, no existing key-custody or CI-secret infrastructure for signing | One CI step, no secrets to manage | Add GPG-signed tags later without touching this step | Checksums alone don't prove the artifact came from the maintainer, only that it wasn't corrupted/tampered in transit from the point the checksum was published |
| b. GPG-signed tags now, checksums published | Project ready to maintain a signing key long-term | Generate + custody a private key, store it as a CI secret, publish the public key, document verification | Already maximal | Key compromise/rotation becomes an ongoing maintenance burden the project isn't set up for yet |

## Decision

Use **option a**. CI generates a `SHA256SUMS` file alongside `indexed-x86_64.AppImage` on
every tagged release; the README documents how to verify against it. Signed git tags are
deferred until the project has a maintained signing key and a plan for its custody --
tracked as future work, not silently dropped.

## Consequences

- Every tagged release gets a `SHA256SUMS` file generated in the same CI job that builds
  the AppImage, published as a second release asset.
- README's "Releases" section documents `sha256sum -c SHA256SUMS`.
- Tags remain unsigned for now; `git tag -v` will not verify. Revisit this ADR (supersede,
  don't edit) if/when a signing key is set up.

## Follow-up -- what runs beside the publishing token (2026-12-31)

A checksum says that a file is the one CI published. It says nothing about the tools that
made it, and those were fetched from "continuous" releases, which upstream replaces in
place, in the same job that could write to the repository. So:

- `build-appimage.sh` pins every tool it downloads, AppImage runtime included, to a dated
  release and its SHA-256, and stops on a mismatch.
- The AppImage is built in a job of its own with a read-only token, on every run started by
  hand too, so a change to the tools is tried before a tag. The release job downloads what
  the other jobs built, writes the checksums and publishes. It is the only job with write
  access, and it builds nothing.
- A release waits for the dependency scan, which now looks at every pinned dependency. The
  pull-request variant it used compares a commit with itself on any other run, so it never
  reported anything.
- `cmake/Hardening.cmake` sets the compiler's hardening (position-independent executables,
  stack protector, fortified libc calls, read-only relocations) in the build. Fedora's
  compiler has it off by default, so the `.rpm` helper had none of it.
  `check-installed-package.sh` checks both packages.
