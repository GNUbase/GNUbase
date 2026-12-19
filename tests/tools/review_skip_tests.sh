#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests tools/review-skip.sh in a temporary repository: which pushes the review agent starts no new review for.
# Run by ctest; usage: review_skip_tests.sh <source-dir>
set -u
src=$(cd "${1:?usage: $0 <source-dir>}" && pwd) || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
export GIT_CONFIG_GLOBAL="$tmp/gitconfig" GIT_CONFIG_NOSYSTEM=1
: > "$GIT_CONFIG_GLOBAL"
export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@example.com GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@example.com

failures=0
repo="$tmp/repo"
git init -q -b main "$repo"
cd "$repo" || exit 1

# commit <file> <content>: commits a file with the given content on the current branch.
commit()
{
	printf '%s\n' "$2" > "$1"
	git add "$1"
	git commit -q -m "change $1"
}
sha() { git rev-parse "$1"; }

# expect <description> <skip|review> <base> <head> <handled...>: runs the script from the history's folder.
expect()
{
	description=$1 want=$2
	shift 2
	sh "$src/tools/review-skip.sh" "$@" > "$tmp/output" 2>&1
	status=$?
	if { [ "$want" = skip ] && [ "$status" -eq 0 ]; } || { [ "$want" = review ] && [ "$status" -eq 1 ]; }; then
		echo "ok: $description"
	else
		echo "FAILED: $description (exit status $status, expected $want)"
		sed 's/^/    /' "$tmp/output"
		failures=$((failures + 1))
	fi
}

# main: a.txt, b.txt, then the pull request branch "pr" with its first reviewed commit.
commit a.txt "one"
commit b.txt "one"
git switch -q -c pr
commit pr.txt "one"
reviewed=$(sha HEAD)
expect "a head that was reviewed already needs no review" skip "$(sha main)" "$reviewed" "$reviewed"

commit pr.txt "two"
expect "a commit of its own since the review is reviewed" review "$(sha main)" "$(sha HEAD)" "$reviewed"
second=$(sha HEAD)
git reset -q --hard "$reviewed"
expect "a handled commit that the head no longer contains (a force-push) is reviewed" review "$(sha main)" "$(sha HEAD)" "$second"

# New commits on main, brought into the branch by merges.
git switch -q main
commit c.txt "one"
git switch -q pr
git merge -q --no-ff -m "Merge main" main
expect "a clean merge of the base branch is skipped" skip "$(sha main)" "$(sha HEAD)" "$reviewed"
expect "the first handled commit may be unrelated" skip "$(sha main)" "$(sha HEAD)" "$(sha main)" "$reviewed"
expect "a handled commit off the branch's line doesn't count" review "$(sha main)" "$(sha HEAD)" "$(sha main)"
merged=$(sha HEAD)

commit pr.txt "three"
expect "a commit after a clean merge is reviewed" review "$(sha main)" "$(sha HEAD)" "$reviewed"
expect "reviewing since that commit leaves nothing to review" skip "$(sha main)" "$(sha HEAD)" "$(sha HEAD)"
git reset -q --hard "$merged"

# A merge with a change made by hand.
git switch -q main
commit d.txt "one"
git switch -q pr
git merge -q --no-ff --no-commit main > /dev/null 2>&1
printf 'by hand\n' > pr.txt
git add pr.txt
git commit -q -m "Merge main with a change"
expect "a merge that changes something by hand is reviewed" review "$(sha main)" "$(sha HEAD)" "$merged"
git reset -q --hard "$merged"

# A merge that resolves a conflict.
git switch -q main
commit pr.txt "main's version"
git switch -q pr
git merge -q --no-ff --no-commit main > /dev/null 2>&1
printf 'resolved\n' > pr.txt
git add pr.txt
git commit -q -m "Merge main, resolve pr.txt"
expect "a merge that resolves a conflict is reviewed" review "$(sha main)" "$(sha HEAD)" "$merged"
git reset -q --hard "$merged"

# A merge committed with the tree that git merge-tree writes for a conflict, markers and all.
conflicted=$(git merge-tree --write-tree --no-messages pr main | head -n 1)
git commit-tree "$conflicted" -p pr -p main -m "Merge main, markers left in" > "$tmp/marker-merge"
git reset -q --hard "$(cat "$tmp/marker-merge")"
expect "a merge whose tree is merge-tree's conflicted tree is reviewed" review "$(sha main)" "$(sha HEAD)" "$merged"
git reset -q --hard "$merged"

# A merge that keeps the branch's own tree.
git merge -q --no-ff -s ours -m "Merge main, ours" main
expect "a merge that keeps the first parent's tree is skipped" skip "$(sha main)" "$(sha HEAD)" "$merged"
git reset -q --hard "$merged"

# A merge of a branch that the base branch can't reach.
git switch -q -c other main~1
commit other.txt "one"
git switch -q pr
git merge -q --no-ff -m "Merge other" other
expect "a clean merge of a branch the base can't reach is reviewed" review "$(sha main)" "$(sha HEAD)" "$merged"
expect "unless that branch is the base" skip "$(sha other)" "$(sha HEAD)" "$merged"
git reset -q --hard "$merged"

# An octopus merge is reviewed.
git switch -q -c more1 main~1
commit more1.txt "one"
git switch -q -c more2 main~1
commit more2.txt "one"
git switch -q pr
git merge -q --no-ff -m "Merge many" more1 more2 > /dev/null 2>&1
expect "a merge of three parents is reviewed" review "$(sha main)" "$(sha HEAD)" "$merged"

[ "$failures" -eq 0 ] || {
	echo "$failures failure(s)"
	exit 1
}
