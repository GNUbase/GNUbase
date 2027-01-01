#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests tools/clang-tidy-shard.sh with a compile database of its own and a stub clang-tidy that logs the files it
# checks. Run by ctest; usage: clang_tidy_shard_tests.sh <source-dir>
set -u
src=$(cd "${1:?usage: $0 <source-dir>}" && pwd) || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

# The stub finds a problem in the files that $tmp/bad names.
cat > "$tmp/clang-tidy" << EOF
#!/bin/sh
case "\$1" in --version | --dump-config) exit 0 ;; esac
while [ "\$2" != -- ]; do shift; done
echo "\${1#$src/}" >> "$tmp/checked"
grep -qxF "\${1#$src/}" "$tmp/bad" || exit 0
echo "\$1: error: a finding"
exit 1
EOF
chmod +x "$tmp/clang-tidy"
export CLANG_TIDY="$tmp/clang-tidy"
: > "$tmp/bad"

# The files needn't exist: the compiler is false, so the cache has no key and always runs clang-tidy.
{
	echo "["
	for i in 1 2 3 4 5 6 7 8 9; do
		echo "{\"directory\": \"$tmp\", \"command\": \"false -Wextra -c f$i.cpp\", \"file\": \"$src/src/a/f$i.cpp\"},"
		echo "src/a/f$i.cpp" >> "$tmp/own"
	done
	echo "{\"directory\": \"$tmp\", \"command\": \"false -Wextra -c c.c\", \"file\": \"$src/src/a/c.c\"},"
	echo "{\"directory\": \"$tmp\", \"command\": \"false -c wrapper.cpp\", \"file\": \"$src/src/a/wrapper.cpp\"},"
	echo "{\"directory\": \"$tmp\", \"command\": \"false -Wextra -c e.cpp\", \"file\": \"$src/ext/lib/e.cpp\"}"
	echo "]"
} > "$tmp/compile_commands.json"

failures=0
# check <description> <expected exit status> [shard]: runs the script and leaves the checked files in $tmp/checked.
check()
{
	: > "$tmp/checked"
	bash "$src/tools/clang-tidy-shard.sh" "$tmp" "$tmp/cache" ${3:+"$3"} > "$tmp/output" 2>&1
	status=$?
	if [ "$status" -eq "$2" ]; then
		echo "ok: $1"
	else
		echo "FAILED: $1 (exit status $status, expected $2)"
		sed 's/^/    /' "$tmp/output"
		failures=$((failures + 1))
	fi
}
# checkedAll <description> <list of files>: whether the list holds each of GNUbase's own files once and no other.
checkedAll()
{
	if [ "$(sort "$2")" = "$(sort "$tmp/own")" ]; then
		echo "ok: $1"
	else
		echo "FAILED: $1"
		failures=$((failures + 1))
	fi
}

check "without a shard no findings pass" 0
checkedAll "and every file but the third-party ones is checked" "$tmp/checked"
for shard in 1/3 2/3 3/3; do
	check "shard $shard passes" 0 "$shard"
	cat "$tmp/checked" >> "$tmp/shards"
done
checkedAll "the shards check each file once" "$tmp/shards"
check "a shard that doesn't exist is an error" 2 4/3

echo "src/a/f5.cpp" > "$tmp/bad"
check "a finding fails" 1
checkedAll "and the other files are still checked" "$tmp/checked"
if grep -q "f5.cpp: error: a finding" "$tmp/output"; then
	echo "ok: the finding is printed"
else
	echo "FAILED: the finding is printed"
	failures=$((failures + 1))
fi
echo "[]" > "$tmp/compile_commands.json"
check "a database without GNUbase's files is an error" 2

[ "$failures" -eq 0 ] && echo "all clang-tidy shard tests passed" && exit 0
echo "$failures clang-tidy shard test(s) failed"
exit 1
