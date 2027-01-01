#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests tools/ipc-budget.sh with small benchmark results. Run by ctest; usage: ipc_budget_tests.sh <source-dir>
set -u
src=$(cd "${1:?usage: $0 <source-dir>}" && pwd) || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT

failures=0
# report <description> <status>: status 0 is a pass; a failure prints what the script wrote.
report()
{
	if [ "$2" -eq 0 ]; then
		echo "ok: $1"
	else
		echo "FAILED: $1 (exit status $status)"
		sed 's/^/    /' "$tmp/stdout" "$tmp/stderr"
		failures=$((failures + 1))
	fi
}

# run <arguments...>: runs the script. jq ends lines with CRLF on Windows.
run()
{
	bash "$src/tools/ipc-budget.sh" "$@" > "$tmp/stdout.raw" 2> "$tmp/stderr.raw"
	status=$?
	tr -d '\r' < "$tmp/stdout.raw" > "$tmp/stdout"
	tr -d '\r' < "$tmp/stderr.raw" > "$tmp/stderr"
}

# measurement <mode> <frames> <overhead> <within budget>: one entry of the benchmark's pluginHosts results.
measurement()
{
	cat << JSON
{"mode": "$1", "blockSize": $2, "ipcOverheadMicrosecondsPerInstanceBlock": $3, "withinBudget": $4,
	"budgetMicrosecondsPerInstanceBlock": 33.333333, "medianMicrosecondsPerInstanceBlock": 12.34,
	"p99MicrosecondsPerInstanceBlock": 56.78, "inProcessMicrosecondsPerInstanceBlock": 0.26,
	"ipcMessagesPerInstanceBlock": 3, "ipcBytesCopiedPerInstanceBlock": 624}
JSON
}

# results <measurement> <measurement> <measurement>: the benchmark's JSON file.
results()
{
	printf '{"cases": {"pluginHosts": [%s,\n%s,\n%s]}}\n' "$1" "$2" "$3" > "$tmp/benchmarks.json"
}

# table <overhead> <overhead> <overhead>: the table expected for the three measurements.
table()
{
	cat << TABLE
### Plugin host IPC overhead, test-machine

Microseconds per instance and block. Budget: 33.3.

| Hosting mode | Frames | Overhead | Median | 99th percentile | In process | Messages | Bytes copied |
|---|---|---|---|---|---|---|---|
| \`shared\` | 32 | $1 | 12.3 | 56.8 | 0.3 | 3 | 624 |
| \`perVendor\` | 64 | $2 | 12.3 | 56.8 | 0.3 | 3 | 624 |
| \`perInstance\` | 128 | $3 | 12.3 | 56.8 | 0.3 | 3 | 624 |
TABLE
}

run
[ "$status" -eq 2 ] && grep -q "^usage:" "$tmp/stderr"
report "without arguments it prints its usage and exits with 2" $?
run "$tmp/benchmarks.json"
[ "$status" -eq 2 ] && grep -q "^usage:" "$tmp/stderr"
report "without the machine's name it prints its usage and exits with 2" $?
run "$tmp/benchmarks.json" test-machine more
[ "$status" -eq 2 ] && grep -q "^usage:" "$tmp/stderr"
report "with an argument too many it prints its usage and exits with 2" $?

# The sample results below stand for the benchmark's, so their keys must be the ones it writes.
missing=
for key in pluginHosts $(measurement shared 32 1 true | grep -o '"[A-Za-z0-9]*":' | tr -d '":'); do
	grep -q "\"$key\"" "$src/tests/bench/bench.cpp" || missing="$missing $key"
done
[ -z "$missing" ]
report "the benchmark writes the keys the script reads${missing:+, but not$missing}" $?

if command -v jq > /dev/null; then
	results "$(measurement shared 32 10.04 true)" "$(measurement perVendor 64 20.06 true)" \
		"$(measurement perInstance 128 33.3 true)"
	run "$tmp/benchmarks.json" test-machine
	table 10 20.1 33.3 > "$tmp/expected"
	[ "$status" -eq 0 ] && cmp -s "$tmp/expected" "$tmp/stdout"
	report "within the budget it prints the table" $?
	[ ! -s "$tmp/stderr" ]
	report "within the budget it warns of nothing" $?

	results "$(measurement shared 32 40.04 false)" "$(measurement perVendor 64 20.06 true)" \
		"$(measurement perInstance 128 51.26 false)"
	run "$tmp/benchmarks.json" test-machine
	table "40 (over budget)" 20.1 "51.3 (over budget)" > "$tmp/expected"
	[ "$status" -eq 0 ] && cmp -s "$tmp/expected" "$tmp/stdout"
	report "over the budget it marks those rows, and only them" $?
	warning="::warning title=Plugin host IPC over budget::test-machine: 2 measurements over 33.3 us per instance and"
	echo "$warning block, the largest 51.3 us" > "$tmp/expected"
	cmp -s "$tmp/expected" "$tmp/stderr"
	report "over the budget it prints one warning with the count and the largest overhead" $?
else
	echo "skipped: jq is not installed, so the table and the warning are not tested"
fi

[ "$failures" -eq 0 ] && echo "all IPC budget tests passed" && exit 0
echo "$failures IPC budget test(s) failed"
exit 1
