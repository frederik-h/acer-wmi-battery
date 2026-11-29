#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# READ-ONLY diagnostic for the Acer battery health WMI interface.
#
# This script does NOT call any WMI/ACPI method and does NOT load any
# kernel module. It only copies the ACPI tables and the binary MOF that the
# kernel already exposes, then disassembles and searches them.
#
# Requirements:  sudo pacman -S acpica      (iasl)
# Optional:      bmfdec (AUR) -> bmf2mof    (decodes the WMI MOF)
#
# Usage:         sudo ./tools/a315-58-probe.sh [output_dir]

set -euo pipefail

GUID="79772EC5-04B1-4BFD-843C-61E7F77B6CC9"
OUT="${1:-./a315-58-probe-$(date +%Y%m%d-%H%M%S)}"

if [[ $EUID -ne 0 ]]; then
	echo "Must be run with sudo (ACPI tables are only readable by root)." >&2
	exit 1
fi

mkdir -p "$OUT/tables" "$OUT/bmof"

echo "[1/5] DMI"
for f in sys_vendor product_name board_name bios_version bios_date ec_firmware_release; do
	printf '%s: %s\n' "$f" "$(cat /sys/class/dmi/id/$f)"
done | tee "$OUT/dmi.txt"

echo "[2/5] WMI device"
dev=$(ls -d /sys/bus/wmi/devices/${GUID}-* 2>/dev/null | head -n1 || true)
if [[ -z "$dev" ]]; then
	echo "GUID $GUID not present - interface not available." | tee "$OUT/wmi.txt"
	exit 2
fi
{
	echo "device: $dev"
	for f in object_id instance_count expensive modalias; do
		printf '%s: %s\n' "$f" "$(cat "$dev/$f")"
	done
	if [[ -L "$dev/driver" ]]; then
		printf 'driver: %s\n' "$(basename "$(readlink "$dev/driver")")"
	else
		echo "driver: none"
	fi
} | tee "$OUT/wmi.txt"
objid=$(cat "$dev/object_id")

echo "[3/5] Copy ACPI tables"
for t in /sys/firmware/acpi/tables/DSDT /sys/firmware/acpi/tables/SSDT*; do
	cp "$t" "$OUT/tables/$(basename "$t").dat"
done
for b in /sys/bus/wmi/devices/05901221-D566-11D1-B2F0-00A0C9062910-*/bmof; do
	n=$(basename "$(dirname "$b")")
	cp "$b" "$OUT/bmof/$n.bmof"
done
chown -R "${SUDO_UID:-0}:${SUDO_GID:-0}" "$OUT"

echo "[4/5] Disassemble"
if command -v iasl >/dev/null; then
	(cd "$OUT/tables" && iasl -e SSDT*.dat -d DSDT.dat >/dev/null 2>&1 || true)
	(cd "$OUT/tables" && for s in SSDT*.dat; do iasl -d "$s" >/dev/null 2>&1 || true; done)
else
	echo "iasl not found - install 'acpica' and run again." >&2
fi
if command -v bmf2mof >/dev/null; then
	for b in "$OUT"/bmof/*.bmof; do bmf2mof <"$b" >"${b%.bmof}.mof" 2>/dev/null || true; done
fi

echo "[5/5] Search"
{
	echo "== WM${objid} method definition location =="
	grep -n "Method (WM${objid}" "$OUT"/tables/*.dsl 2>/dev/null || echo "not found"
	echo
	echo "== _WDG references =="
	grep -ln "_WDG" "$OUT"/tables/*.dsl 2>/dev/null || true
	echo
	echo "== MOF: battery related classes/methods =="
	grep -n -i -E "battery|health|calibrat|GetBattery|SetBattery" "$OUT"/bmof/*.mof 2>/dev/null || echo "MOF not decoded (bmf2mof missing) or no match"
} | tee "$OUT/summary.txt"

# Extract the WMxx method body for manual review
for f in "$OUT"/tables/*.dsl; do
	if grep -q "Method (WM${objid}" "$f" 2>/dev/null; then
		awk -v m="Method (WM${objid}" '
			index($0, m) { p=1; depth=0 }
			p { print; depth += gsub(/{/, "{"); depth -= gsub(/}/, "}");
			    if (depth == 0 && seen) exit; if (depth > 0) seen=1 }
		' "$f" >"$OUT/WM${objid}.asl"
		echo "Method body: $OUT/WM${objid}.asl ($(wc -l <"$OUT/WM${objid}.asl") lines)"
	fi
done

echo
echo "Done. Nothing was written to the firmware."
echo "Share the following: $OUT/summary.txt, $OUT/WM${objid}.asl, $OUT/bmof/*.mof"
