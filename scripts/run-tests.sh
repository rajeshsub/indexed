#!/usr/bin/env bash
set -euo pipefail

# As the pre-push hook: nothing to build when the push brings only files that are neither built
# nor tested. The names come from git, not from pre-commit, which leaves deleted files out.
if [ -n "${PRE_COMMIT_FROM_REF:-}" ] &&
    brought="$(git diff --name-only --no-renames "$PRE_COMMIT_FROM_REF" "$PRE_COMMIT_TO_REF")" &&
    ! grep -qvE '^(docs/.*|\.github/.*|[^/]*\.md|LICENSE|Doxyfile)$' <<<"${brought:-src}"; then
    echo "Only documents or workflows changed: not building."
    exit 0
fi

cmake --preset linux-gcc-debug
cmake --build --preset linux-gcc-debug --parallel
ctest --test-dir build/debug --output-on-failure --parallel "$(nproc)"
