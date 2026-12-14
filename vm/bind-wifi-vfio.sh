#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Bind Intel AX210 Wi-Fi (8086:2725) on host to vfio-pci for macOS VM passthrough.
set -euo pipefail

WIFI_BDF=""
for d in /sys/bus/pci/devices/*; do
  if [[ "$(cat "$d/vendor")" == "0x8086" && "$(cat "$d/device")" == "0x2725" ]]; then
    WIFI_BDF="$(basename "$d")"
    break
  fi
done

if [[ -z "$WIFI_BDF" ]]; then
  echo "[FAIL] Intel AX210 (8086:2725) not found" >&2
  exit 1
fi

modprobe vfio-pci
cur_drv="$(basename "$(readlink -f "/sys/bus/pci/devices/$WIFI_BDF/driver" 2>/dev/null)" 2>/dev/null || true)"
if [[ "$cur_drv" == "vfio-pci" ]]; then
  echo "[ OK ] $WIFI_BDF already bound to vfio-pci"
else
  if [[ -n "$cur_drv" ]]; then
    printf '%s' "$WIFI_BDF" > "/sys/bus/pci/devices/$WIFI_BDF/driver/unbind"
  fi
  printf '%s' "vfio-pci" > "/sys/bus/pci/devices/$WIFI_BDF/driver_override"
  printf '%s' "$WIFI_BDF" > /sys/bus/pci/drivers_probe
  echo "[ OK ] $WIFI_BDF rebound from ${cur_drv:-none} -> vfio-pci"
fi

grp="$(basename "$(readlink -f "/sys/bus/pci/devices/$WIFI_BDF/iommu_group")")"
echo "[ OK ] IOMMU group $grp: $(ls -l "/dev/vfio/$grp")"
