#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests tools/ci-apt-install.sh with stubs: sudo runs its command, timeout gives up on it while $tmp/slow exists, and
# apt-get logs its calls and fails while $tmp/broken exists.
# Run by ctest; usage: ci_apt_install_tests.sh <source-dir>
set -u
src=$(cd "${1:?usage: $0 <source-dir>}" && pwd) || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

mkdir "$tmp/bin"
printf '#!/bin/sh\nexec "$@"\n' > "$tmp/bin/sudo"
printf '#!/bin/sh\nshift\n[ -e "%s/slow" ] && exit 124\nexec "$@"\n' "$tmp" > "$tmp/bin/timeout"
printf '#!/bin/sh\necho "$*" >> "%s/calls"\n[ ! -e "%s/broken" ]\n' "$tmp" "$tmp" > "$tmp/bin/apt-get"
chmod +x "$tmp/bin/"*
export GNUBASE_APT_MIRRORS="$tmp/mirrors"

failures=0
# check <description> <expected exit code> <expected first mirror> <expected last call>: runs the script on two mirrors.
check()
{
	: > "$tmp/calls"
	printf 'first\nsecond\n' > "$tmp/mirrors"
	PATH="$tmp/bin:$PATH" bash "$src/tools/ci-apt-install.sh" ninja-build ccache > "$tmp/output" 2>&1
	code=$?
	if [ "$code" -eq "$2" ] && [ "$(head -n 1 "$tmp/mirrors")" = "$3" ] && [ "$(tail -n 1 "$tmp/calls")" = "$4" ]; then
		echo "ok: $1"
	else
		echo "FAILED: $1 (exit code $code)"
		sed 's/^/    /' "$tmp/mirrors" "$tmp/calls" "$tmp/output"
		failures=$((failures + 1))
	fi
}

install="install -y --no-install-recommends ninja-build ccache"
check "it installs the packages from the first mirror" 0 first "$install"
touch "$tmp/slow"
check "a slow mirror is dropped for the next one" 0 second "$install"
rm "$tmp/slow"
touch "$tmp/broken"
check "it fails when the next mirror fails too" 1 second "update"

[ "$failures" -eq 0 ] && echo "all CI package install tests passed" && exit 0
echo "$failures CI package install test(s) failed"
exit 1
