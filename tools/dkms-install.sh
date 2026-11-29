#!/usr/bin/env bash
# Install (or upgrade) acer-wmi-battery via DKMS for every installed kernel
# that has headers, then reload the module. Usage: sudo ./tools/dkms-install.sh
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "Run with sudo." >&2; exit 1; }

cd "$(dirname "$0")/.."
NAME=acer-wmi-battery
VER=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' dkms.conf)

# Remove previously installed versions
for old in $(dkms status "$NAME" 2>/dev/null | sed -n "s|^$NAME/\([^,]*\),.*|\1|p" | sort -u); do
	dkms remove "$NAME/$old" --all || true
	rm -rf "/usr/src/$NAME-$old"
done

mkdir -p "/usr/src/$NAME-$VER"
cp acer-wmi-battery.c Makefile dkms.conf "/usr/src/$NAME-$VER/"

for b in /usr/lib/modules/*/build; do
	dkms install "$NAME/$VER" -k "$(basename "$(dirname "$b")")"
done

modprobe -r acer_wmi_battery 2>/dev/null || true
modprobe acer_wmi_battery
dkms status "$NAME"
