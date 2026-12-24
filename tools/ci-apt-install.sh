#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Installs Ubuntu packages on a CI runner. The runner's first package mirror sometimes serves only a few KB/s, and apt
# moves on to the next one only when a mirror fails, not when it is slow. So the downloads, normally done in half a
# minute, get three minutes; then the first mirror is taken off the runner's list and they go on from the next.
# Usage: tools/ci-apt-install.sh <package>...
set -euo pipefail

mirrors=${GNUBASE_APT_MIRRORS:-/etc/apt/apt-mirrors.txt}

# download [<command prefix>...]: fetches the package lists and packages; apt keeps what it has for the next attempt.
download()
{
	sudo "$@" apt-get update &&
		sudo "$@" apt-get install -y --no-install-recommends --download-only "${packages[@]}"
}

packages=("$@")
if ! download timeout 180; then
	echo "::warning::Downloading the packages failed or took over three minutes, trying the next mirror"
	if [ -f "$mirrors" ] && [ "$(wc -l < "$mirrors")" -gt 1 ]; then
		sudo sed -i 1d "$mirrors"
	fi
	download
fi
sudo apt-get install -y --no-install-recommends "${packages[@]}"
