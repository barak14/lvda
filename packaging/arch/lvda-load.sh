#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
# Warn about installed kernels that have no lvda module, then load lvda into the
# running kernel. Called by 95-lvda-load.hook.

for image in /usr/lib/modules/*/vmlinuz; do
	[ -e "$image" ] || continue
	kver=$(basename "$(dirname "$image")")
	if ! modinfo -k "$kver" -n lvda >/dev/null 2>&1; then
		echo "==> WARNING: lvda is not built for $kver; virtual displays will not work on that kernel."
		echo "    Check its headers are installed, then run: sudo dkms install lvda/<version> -k $kver"
		echo "    If the build fails, rebuild and reinstall lvda from a version that supports $kver."
	fi
done

# Not booted with systemd: a chroot or container, whose kernel is not ours to change.
[ -d /run/systemd/system ] || exit 0
modinfo -n lvda >/dev/null 2>&1 || exit 0

if [ -d /sys/module/lvda ]; then
	if [ "$(cat /sys/module/lvda/srcversion 2>/dev/null)" != "$(modinfo -F srcversion lvda)" ]; then
		echo "==> The running lvda module differs from the installed one; reboot to use the new one."
	fi
elif modprobe lvda; then
	echo "==> Loaded lvda."
else
	echo "==> WARNING: lvda is installed but could not be loaded; see: journalctl -k"
fi
exit 0
