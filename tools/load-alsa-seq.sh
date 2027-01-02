#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Loads the kernel's ALSA sequencer with its Midi Through port on a CI runner and lets every user open it, for the ALSA
# MIDI tests (docs/features/linux-midi.md). Azure's kernels, which most hosted runners run, are built without any sound
# support since 7.0, so where there is no module to load or install, it builds the sequencer's from the kernel's source
# for the running kernel. Needs sudo, and network access for the packages and the source.
# Usage: tools/load-alsa-seq.sh          exits with 0 once /dev/snd/seq is there
#        tools/load-alsa-seq.sh build <kernel release> <folder>     only builds the modules, into the folder
set -euo pipefail

# The modules, each after those it needs.
modules=(soundcore snd snd-timer snd-hrtimer snd-seq-device snd-seq snd-seq-dummy)

apt_install() {
	sudo DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "$@"
}

# Builds the modules for a kernel release into a folder. The sound core comes with its own headers, all from the
# release's kernel version, so that it fits itself; the rest are the release's own headers.
build() {
	local release=$1 folder=$2 headers=/lib/modules/$1/build
	[ -e "$headers" ] || headers=/usr/src/linux-headers-$release
	[ -e "$headers" ] || apt_install "linux-headers-$release"
	[ -e "$headers" ] || headers=/lib/modules/$release/build
	local version
	version=$(sed -E 's/^([0-9]+)\.([0-9]+)\.0-.*/\1.\2/; t; s/-.*//' <<<"$release") # 7.0.0-1020-azure is v7.0
	git -c advice.detachedHead=false clone --quiet --depth 1 --filter=blob:none --sparse --branch "v$version" \
		https://github.com/torvalds/linux.git "$folder/linux"
	git -C "$folder/linux" sparse-checkout set sound/core include/sound include/uapi/sound
	# The kernel's configuration has none of these, so make and the source both get them here.
	local options=(CONFIG_SOUND CONFIG_SND CONFIG_SND_TIMER CONFIG_SND_HRTIMER CONFIG_SND_SEQ_DEVICE
		CONFIG_SND_SEQUENCER CONFIG_SND_SEQ_DUMMY)
	{
		echo 'obj-m := soundcore.o core/'
		echo 'soundcore-y := sound_core.o'
		echo "LINUXINCLUDE := -I$folder/linux/include -I$folder/linux/include/uapi \$(LINUXINCLUDE)"
		echo "subdir-ccflags-y := ${options[*]/#/-D}" | sed -E 's/(-D[A-Z_]+)/\1_MODULE=1/g'
		echo 'subdir-ccflags-y += -DCONFIG_SND_SEQ_HRTIMER_DEFAULT=1'
	} >"$folder/linux/sound/Kbuild"
	make -C "$headers" M="$folder/linux/sound" -j "$(nproc)" "${options[@]/%/=m}" modules
	find "$folder/linux/sound" -name '*.ko' -exec cp {} "$folder" \;
}

load_built() {
	local folder module
	folder=$(mktemp -d)
	build "$(uname -r)" "$folder" || return 1
	for module in "${modules[@]}"; do
		sudo insmod "$folder/$module.ko" || return 1
	done
	rm -rf "$folder"
}

if [ "${1:-}" = build ]; then
	build "$2" "$(realpath "$3")"
	exit
fi

# udev sets the new device's mode some time after the device is there, so a chmod alone may be undone: its own rule says
# the same.
echo 'SUBSYSTEM=="sound", KERNEL=="seq", MODE="0666"' | sudo tee /etc/udev/rules.d/99-snd-seq.rules >/dev/null
sudo udevadm control --reload || true # without a running udev the chmod below is enough
if ! sudo modprobe snd-seq-dummy 2>/dev/null; then
	apt_install "linux-modules-extra-$(uname -r)" || true
	sudo modprobe snd-seq-dummy || load_built
fi
for _ in $(seq 50); do
	[ -e /dev/snd/seq ] && break
	sleep 0.1
done
sudo chmod a+rw /dev/snd/seq
