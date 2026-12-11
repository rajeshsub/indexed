#!/usr/bin/env bash
set -euo pipefail

# Checks an installed indexed package (docs/adr/0018): the helper is where the
# GUI and the polkit policy expect it, owned by root and writable by nobody
# but root, and both binaries find their libraries. Run after installing the
# .rpm or .deb.

helper=/usr/libexec/indexed/indexed-helper
policy=/usr/share/polkit-1/actions/org.indexed.helper.policy
fail() {
    echo "FAIL: $*" >&2
    exit 1
}

for path in "$helper" /usr/libexec/indexed /usr/libexec /usr /; do
    [[ "$(stat -c %u "$path")" == 0 ]] || fail "$path is not owned by root"
    mode=8#$(stat -c %a "$path")
    (( (mode & 8#002) == 0 )) || fail "$path is writable by others"
    (( (mode & 8#020) == 0 )) || [[ "$(stat -c %g "$path")" == 0 ]] ||
        fail "$path is writable by a group other than root"
done
[[ -f "$helper" && -x "$helper" ]] || fail "$helper is not an executable file"
grep -q "<annotate key=\"org.freedesktop.policykit.exec.path\">$helper</annotate>" "$policy" ||
    fail "$policy does not name $helper"
for binary in /usr/bin/indexed "$helper"; do
    if ldd "$binary" | grep -q "not found"; then
        fail "$binary is missing libraries: $(ldd "$binary" | grep 'not found')"
    fi
done
[[ -f /usr/share/applications/indexed.desktop ]] || fail "desktop file missing"
# Without PKEXEC_UID the helper exits with 1; this also proves it starts.
status=0
env -u PKEXEC_UID "$helper" 2>/dev/null || status=$?
[[ "$status" == 1 ]] || fail "$helper exited with $status without PKEXEC_UID, expected 1"
echo "installed package OK"
