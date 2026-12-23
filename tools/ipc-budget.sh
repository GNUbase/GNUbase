#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reports the plugin hosts' IPC overhead from gnubase-bench's JSON results (#76, docs/features/plugin-hosting.md):
# a Markdown table on stdout and, on stderr, one GitHub warning when a measurement is over the budget. Needs jq.
# It never fails because of the numbers: shared CI runners vary too much for that.
#
#   tools/ipc-budget.sh <benchmarks.json> <name of the machine>
set -euo pipefail

if [ $# -ne 2 ]; then
	echo "usage: tools/ipc-budget.sh <benchmarks.json> <name>" >&2
	exit 2
fi

jq -r --arg name "$2" '
	def us: . * 10 | round / 10;
	.cases.pluginHosts
	| "### Plugin host IPC overhead, \($name)\n",
	  "Microseconds per instance and block. Budget: \(.[0].budgetMicrosecondsPerInstanceBlock | us).\n",
	  "| Hosting mode | Frames | Overhead | Median | 99th percentile | In process | Messages | Bytes copied |",
	  "|---|---|---|---|---|---|---|---|",
	  (.[] | "| `\(.mode)` | \(.blockSize) | \(.ipcOverheadMicrosecondsPerInstanceBlock | us)"
		+ (if .withinBudget then "" else " (over budget)" end)
		+ " | \(.medianMicrosecondsPerInstanceBlock | us) | \(.p99MicrosecondsPerInstanceBlock | us)"
		+ " | \(.inProcessMicrosecondsPerInstanceBlock | us) | \(.ipcMessagesPerInstanceBlock)"
		+ " | \(.ipcBytesCopiedPerInstanceBlock) |")' "$1"

jq -r --arg name "$2" '
	[.cases.pluginHosts[] | select(.withinBudget | not)]
	| if length == 0 then empty else
		"::warning title=Plugin host IPC over budget::\($name): \(length) measurements over "
		+ "\(.[0].budgetMicrosecondsPerInstanceBlock * 10 | round / 10) us per instance and block, the largest "
		+ "\(map(.ipcOverheadMicrosecondsPerInstanceBlock) | max * 10 | round / 10) us"
	  end' "$1" >&2
