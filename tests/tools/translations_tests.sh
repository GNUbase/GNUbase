#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Tests tools/translations.py on copies of the string tables. Run by ctest; usage: translations_tests.sh <source-dir>
set -u
src=$(cd "${1:?usage: $0 <source-dir>}" && pwd) || exit 1
tmp=$(mktemp -d) || exit 1
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/tools" "$tmp/resources/strings"
cp "$src/tools/translations.py" "$tmp/tools/"
strings="$tmp/resources/strings"
printf '{"b": "Bee", "a": "Ay", "tracks": {"one": "{count} track", "other": "{count} tracks"}}' > "$strings/en.json"
printf '{"tracks": {"one": "{count} Spur", "other": "{count} Spuren"}, "gone": "Weg", "b": "Bée"}' > "$strings/de.json"

failures=0
check()
{
	if [ "$2" != "$3" ]; then
		printf 'FAILED: %s\n  expected: %s\n  got:      %s\n' "$1" "$2" "$3"
		failures=$((failures + 1))
	fi
}
compact() { tr -d '\n\t'; }

check "prints what isn't translated" '{"a": "Ay"}' "$(python3 "$tmp/tools/translations.py" de 2> /dev/null | compact)"
check "sorts the file and drops what English lacks" \
	'{"b": "Bée","tracks": {"one": "{count} Spur","other": "{count} Spuren"}}' "$(compact < "$strings/de.json")"
python3 "$tmp/tools/translations.py" fr > /dev/null 2>&1
check "makes a new language" '{}' "$(compact < "$strings/fr.json")"
python3 "$tmp/tools/translations.py" en > /dev/null 2>&1 && check "refuses English" fails succeeds
python3 "$tmp/tools/translations.py" ../de > /dev/null 2>&1 && check "refuses a path" fails succeeds
[ "$failures" -eq 0 ] && echo "All checks passed."
exit "$failures"
