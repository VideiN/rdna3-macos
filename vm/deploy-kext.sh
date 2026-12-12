#!/usr/bin/env bash
# Inject RDNA3Graphics.kext into the OpenCore image with mtools (no sudo, no loop mount).
#
#   deploy-kext.sh [path/to/RDNA3Graphics.kext]   copy the bundle + Kernel->Add entry Enabled=True
#   deploy-kext.sh --disable                      set the RDNA3Graphics entry Enabled=False (bundle stays)
#
# Refuses to run while QEMU is running (the image is attached read-write to the VM).
# Creates OpenCore-vfio.img.pre-kext.bak once. Graft/ReimsGraphics/RgfxGate are kept Enabled=False.
set -euo pipefail

VM_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(dirname "$VM_DIR")"
IMG="$VM_DIR/OpenCore-vfio.img"
PART="$IMG@@32256"
BAK="$VM_DIR/OpenCore-vfio.img.pre-kext.bak"
NAME=RDNA3Graphics
export MTOOLS_SKIP_CHECK=1

die() { echo "deploy-kext: ERROR: $*" >&2; exit 1; }

MODE=enable
KEXT="$REPO/kext/RDNA3Graphics/build/$NAME.kext"
case "${1:-}" in
	--disable) MODE=disable ;;
	-h|--help) sed -n '2,9p' "$0"; exit 0 ;;
	"") ;;
	*) KEXT="$1" ;;
esac

for t in mcopy mdir mdeltree mmd python3; do command -v "$t" >/dev/null || die "$t not found"; done
[[ -f "$IMG" ]] || die "$IMG missing"
if pgrep -a qemu-system >/dev/null; then
	pgrep -a qemu-system >&2
	die "QEMU is running; stop the VM first"
fi
if [[ $MODE == enable ]]; then
	[[ -f "$KEXT/Contents/Info.plist" && -f "$KEXT/Contents/MacOS/$NAME" ]] || die "not a built kext bundle: $KEXT"
fi

if [[ ! -e "$BAK" ]]; then
	cp --sparse=always "$IMG" "$BAK"
	chmod 444 "$BAK"
	echo "backup: $BAK"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

if [[ $MODE == enable ]]; then
	if mdir -i "$PART" "::/EFI/OC/Kexts/$NAME.kext" >/dev/null 2>&1; then
		mdeltree -i "$PART" "::/EFI/OC/Kexts/$NAME.kext"
		echo "removed old ::/EFI/OC/Kexts/$NAME.kext"
	fi
	mcopy -s -i "$PART" "$KEXT" "::/EFI/OC/Kexts/"
	echo "copied $KEXT -> ::/EFI/OC/Kexts/"
	mdir -/ -i "$PART" "::/EFI/OC/Kexts/$NAME.kext" | grep -E "$NAME|Info|plist" || true
fi

mcopy -n -i "$PART" ::/EFI/OC/config.plist "$TMP/config.plist.orig"
cp "$TMP/config.plist.orig" "$TMP/config.plist"

python3 -I - "$TMP/config.plist" "$MODE" "$NAME" <<'PY'
import plistlib, sys
path, mode, name = sys.argv[1:4]
with open(path, "rb") as f:
    cfg = plistlib.load(f)
add = cfg["Kernel"]["Add"]
bundle = f"{name}.kext"
for e in add:
    if e.get("BundlePath") in ("Graft.kext", "ReimsGraphics.kext", "RgfxGate.kext") and e.get("Enabled"):
        print(f"forcing {e['BundlePath']} Enabled=False")
        e["Enabled"] = False
entry = next((e for e in add if e.get("BundlePath") == bundle), None)
if mode == "disable":
    if entry is None:
        print(f"no {bundle} entry; nothing to disable")
    else:
        entry["Enabled"] = False
else:
    if entry is None:
        entry = {}
        add.append(entry)
    entry.update({
        "Arch": "x86_64",
        "BundlePath": bundle,
        "Comment": "RDNA3Graphics Phase 1 (BAR + IP discovery, read-only)",
        "Enabled": True,
        "ExecutablePath": f"Contents/MacOS/{name}",
        "MaxKernel": "",
        "MinKernel": "",
        "PlistPath": "Contents/Info.plist",
    })
with open(path, "wb") as f:
    plistlib.dump(cfg, f, sort_keys=False)
for e in add:
    print(f"Kernel.Add: {e.get('BundlePath')} Enabled={e.get('Enabled')}")
PY

mcopy -o -i "$PART" "$TMP/config.plist" ::/EFI/OC/config.plist
mcopy -n -i "$PART" ::/EFI/OC/config.plist "$TMP/config.plist.check"
cmp -s "$TMP/config.plist" "$TMP/config.plist.check" || die "config.plist read-back mismatch"
echo "--- config.plist diff ---"
diff -u "$TMP/config.plist.orig" "$TMP/config.plist" || true
echo "config.plist sha256: $(sha256sum "$TMP/config.plist" | cut -c1-16)…"
echo "deploy-kext: $MODE done"
