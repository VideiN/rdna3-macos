#!/usr/bin/env bash
# Discard all guest changes: recreate tahoe-work.qcow2 as a fresh overlay on tahoe-base.qcow2.
set -euo pipefail
VM_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$VM_DIR"

if pgrep -f "qemu-system.*tahoe-(work|base)\.qcow2" >/dev/null; then
  echo "ERROR: QEMU is running with the Tahoe disk; stop the VM first:" >&2
  pgrep -af "qemu-system.*tahoe-(work|base)\.qcow2" >&2
  exit 1
fi
[[ -f tahoe-base.qcow2 ]] || { echo "ERROR: tahoe-base.qcow2 missing" >&2; exit 1; }

rm -f tahoe-work.qcow2
qemu-img create -f qcow2 -F qcow2 -b tahoe-base.qcow2 tahoe-work.qcow2
qemu-img info tahoe-work.qcow2 | grep -E '^(image|virtual size|backing file)'
echo "tahoe-work.qcow2 reset OK"
