#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs clang-tidy on every C++ file of GNUbase's own that a compile database lists, or on one of several equal shares of
# them, so that CI can check them in parallel jobs. It needs a configured build, not a compiled one. Files that wrap
# third-party code are left out: their targets don't get GNUbase's warnings (gnubase_target_defaults in
# CMakeLists.txt).
# Usage: tools/clang-tidy-shard.sh <build folder> <cache folder> [<shard>/<shards>]
# A file's share depends only on its path, so a share's cache (tools/clang-tidy-cache.sh) stays useful when other files
# come and go. Clang's own warnings count as findings too, as the build with Clang and -Werror would report them.
# CLANG_TIDY overrides the clang-tidy to use. Exit status: 0 no findings, 1 findings, 2 error.
set -u
usage="usage: $0 <build folder> <cache folder> [<shard>/<shards>]"
build=${1:?$usage} cache=${2:?$usage} share=${3:-1/1}
root=$(cd "$(dirname "$0")/.." && pwd) || exit 2
mkdir -p "$cache" && cache=$(cd "$cache" && pwd) || exit 2
commands=$(mktemp) || exit 2
trap 'rm -f "$commands"' EXIT

# One shell command per file and target, each ended by a NUL.
python3 - "$build/compile_commands.json" "$share" "$root" "$cache" "${CLANG_TIDY:-clang-tidy}" \
	> "$commands" <<'EOF' || exit 2
import json, shlex, sys, zlib
database, share, root, cache, tidy = sys.argv[1:]
shard, shards = map(int, share.split("/"))
if not 1 <= shard <= shards:
	sys.exit(f"No shard {share}")
found = mine = 0
for entry in json.load(open(database)):
	file = entry["file"]
	name = file[len(root) + 1:]
	args = shlex.split(entry["command"])
	if not file.startswith(root + "/") or name.startswith("ext/") or not name.endswith(".cpp") or "-Wextra" not in args:
		continue
	found += 1
	if zlib.crc32(name.encode()) % shards != shard - 1:
		continue
	mine += 1
	check = [root + "/tools/clang-tidy-cache.sh", cache, tidy, "--quiet", "--warnings-as-errors=*",
		"--checks=clang-diagnostic-*", "--extra-arg-before=--driver-mode=g++", file, "--"]
	print("cd", shlex.quote(entry["directory"]), "&&", shlex.join(["bash"] + check + args), end="\0")
if not found:
	sys.exit(f"{database} lists no C++ file with GNUbase's warnings")
print(f"clang-tidy on {mine} of {found} files (shard {share})", file=sys.stderr)
EOF

# One clang-tidy per hardware thread, or as many as tools/ci-local.sh gives each build;
# each prints its findings in one piece when it's done.
xargs -0 -r -P "${CMAKE_BUILD_PARALLEL_LEVEL:-$(getconf _NPROCESSORS_ONLN)}" -n 1 bash -c \
	'out=$(eval "$0" 2>&1); status=$?; [ $status -eq 0 ] || printf "%s\n" "$out"; exit $((status != 0))' < "$commands"
status=$?
[ $status -eq 0 ] && echo "No findings." && exit 0
[ $status -eq 123 ] && echo "clang-tidy found problems (above)." && exit 1
exit 2
