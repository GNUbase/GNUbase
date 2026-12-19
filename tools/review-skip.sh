#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tells whether a push to a pull request needs a new review by the hosted review agent (.github/workflows/review.yml).
# Runs in a clone that has the commits and trees of the pull request's head and base, not their files: a merge's result
# is compared through its tree, and merge-tree fetches the few files it needs.
# Usage: tools/review-skip.sh <base> <head> <handled>...
# <handled> are commits whose changes a review covers or is about to cover: the one the agent's last review is for and
# the heads of its running sessions. Exit status: 0 nothing new to review since one of them, 1 review, 2 error.
#
# Only the head's first-parent line counts, merge commits included. The commits since a handled commit need no review
# when each is a merge that adds nothing by hand:
# - its tree is its first parent's (a merge that keeps the branch's own side, such as -s ours), or
# - its second parent is reachable from <base>, which other pull requests reviewed, and its tree is what a clean merge
#   of its parents gives (git merge-tree --write-tree): a conflict resolution or any other change to the result is
#   reviewed, and so is whatever comes from a branch that <base> can't reach.
# A commit of the branch's own is always reviewed, and so is a merge of more than two parents.
set -u
[ $# -ge 3 ] || {
	echo "Usage: $0 <base> <head> <handled>..." >&2
	exit 2
}
base=$1 head=$2
shift 2

# Prints the reason the commit needs a review and returns 1, or returns 0 when it adds nothing by hand.
covered()
{
	parents=$(git rev-list --parents -n 1 "$1") || return 1
	set -- $parents
	[ $# -eq 3 ] || { echo "$1 is not a merge of two parents"; return 1; }
	commit=$1 first=$2 second=$3
	tree=$(git rev-parse "$commit^{tree}") || return 1
	[ "$tree" != "$(git rev-parse "$first^{tree}")" ] || return 0
	git merge-base --is-ancestor "$second" "$base" || { echo "$commit merges $second, which $base can't reach"; return 1; }
	# On a conflict merge-tree exits with status 1 and still prints a tree, one with conflict markers: that is no clean
	# merge, even when the commit's tree is exactly it.
	merged=$(git merge-tree --write-tree "$first" "$second" 2> /dev/null) || { echo "$commit merges with a conflict"; return 1; }
	[ "$merged" = "$tree" ] || { echo "$commit changes more than a clean merge does"; return 1; }
}

for handled in "$@"; do
	git merge-base --is-ancestor "$handled" "$head" 2> /dev/null || continue
	pending=$(git rev-list --first-parent "$handled..$head") || exit 2
	ok=1
	for commit in $pending; do
		covered "$commit" || { ok=0; break; }
	done
	if [ "$ok" = 1 ]; then
		echo "Nothing but merges of the base branch since the review of $handled: no new review."
		exit 0
	fi
done
exit 1
