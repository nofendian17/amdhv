#!/bin/bash
#
# Copies build/AMDHV.kext into a mounted OpenCore EFI and adds the boot-args.
# The kext and the edited config.plist are staged and validated first; the
# installed copies are swapped only after every check has passed, so a failure
# mid-run never leaves a half-installed kext or a half-edited config behind.
# Each run backs up the previous config.plist as config.plist.amdhv-backup-<stamp>
# (the first-ever backup is also kept as config.plist.amdhv-backup).
#
#   ./scripts/install-to-efi.sh /Volumes/EFI
#
# Boot-args added: amdhv_enable_svm=1 amdhv_hv=1
#   amdhv_enable_svm=1  turn SVM on at boot (required)
#   amdhv_hv=1          register as the Hypervisor.framework provider (required for HVF clients)
#   kern.hv_support is flipped to 1 by the kext itself once the traps are registered.
#
# The kext is loaded unsigned via OpenCore (Kernel -> Add). This script only adds it
# if the entry is not there yet; an existing entry is left alone. Paths are relative
# to the kext bundle: OpenCore joins BundlePath with them, so prefixing them with
# AMDHV.kext/ makes it look for AMDHV.kext/AMDHV.kext/... and silently skips the kext.

set -eu

EFI="${1:-}"
[ -n "$EFI" ] || { echo "usage: $0 <mounted EFI volume> (the volume with EFI/OC in it)" >&2; exit 2; }
OC="$EFI/EFI/OC"
[ -d "$OC" ] || { echo "no EFI/OC under $EFI - is this the OpenCore EFI volume?" >&2; exit 2; }

HERE="$(cd "$(dirname "$0")/.." && pwd)"
KEXT="$HERE/build/AMDHV.kext"
[ -d "$KEXT" ] || { echo "build the kext first: make kext" >&2; exit 1; }

PLIST="$OC/config.plist"
[ -f "$PLIST" ] || { echo "no config.plist under $OC" >&2; exit 1; }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/amdhv-install.XXXXXX")"
STAGE="$OC/Kexts/.AMDHV.kext.staging"
OLDBAK="$OC/Kexts/.AMDHV.kext.old"
cleanup() { rm -rf "$WORK" "$STAGE"; }
trap cleanup EXIT

# --- stage: edit a copy of config.plist, validate it, stage the kext -------
WPLIST="$WORK/config.plist"
cp "$PLIST" "$WPLIST"

/usr/libexec/PlistBuddy -c "Print :Kernel:Add" "$WPLIST" >/dev/null 2>&1 || {
    echo "config.plist has no Kernel -> Add array, add the kext entry by hand:" >&2
    echo "  BundlePath: AMDHV.kext  Arch: x86_64  Enabled: true" >&2
    echo "  ExecutablePath: Contents/MacOS/AMDHV  PlistPath: Contents/Info.plist  MinKernel/MaxKernel: empty" >&2
    exit 1
}

# Kernel -> Add entry (skip when it is already there).
if ! /usr/libexec/PlistBuddy -c "Print :Kernel:Add" "$WPLIST" | grep -q "AMDHV.kext"; then
    N=$(/usr/libexec/PlistBuddy -c "Print :Kernel:Add" "$WPLIST" | grep -c "BundlePath" || true)
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N dict" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:BundlePath string AMDHV.kext" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:Comment string AMDHV - Hypervisor.framework on AMD (QEMU)" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:Enabled bool true" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:Arch string x86_64" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:ExecutablePath string Contents/MacOS/AMDHV" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:PlistPath string Contents/Info.plist" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:MinKernel string \"\"" "$WPLIST"
    /usr/libexec/PlistBuddy -c "Add :Kernel:Add:$N:MaxKernel string \"\"" "$WPLIST"
    echo "added Kernel -> Add entry for AMDHV.kext (staged)"
else
    echo "Kernel -> Add already has AMDHV.kext"
fi

# Boot-args (append what is missing).
ARGS="amdhv_enable_svm=1 amdhv_hv=1"
CUR=$(/usr/libexec/PlistBuddy -c "Print :NVRAM:Add:7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args" "$WPLIST" 2>/dev/null || echo "")
ADD=""
for a in $ARGS; do
    case " $CUR " in *" $a "*) ;; *) ADD="$ADD $a" ;; esac
done
if [ -n "$ADD" ]; then
    /usr/libexec/PlistBuddy -c "Set :NVRAM:Add:7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args $CUR$ADD" "$WPLIST"
else
    CUR="$CUR (already complete)"
fi

plutil -lint "$WPLIST" >/dev/null || { echo "edited config.plist does not validate; nothing installed" >&2; exit 1; }

mkdir -p "$OC/Kexts"
rm -rf "$STAGE"
ditto "$KEXT" "$STAGE"
[ -x "$STAGE/Contents/MacOS/AMDHV" ] || { echo "staged kext is missing its executable; nothing installed" >&2; exit 1; }
plutil -lint "$STAGE/Contents/Info.plist" >/dev/null || { echo "staged kext Info.plist does not validate; nothing installed" >&2; exit 1; }

# --- backups, then swap both into place ------------------------------------
STAMP="$(date +%Y%m%d-%H%M%S)"
cp "$PLIST" "$PLIST.amdhv-backup-$STAMP"
[ -f "$PLIST.amdhv-backup" ] || cp "$PLIST" "$PLIST.amdhv-backup"

DEST="$OC/Kexts/AMDHV.kext"
rm -rf "$OLDBAK"
if [ -e "$DEST" ]; then mv "$DEST" "$OLDBAK"; fi
if ! mv "$STAGE" "$DEST"; then
    [ -e "$OLDBAK" ] && mv "$OLDBAK" "$DEST"
    echo "installing the kext failed; previous copy restored" >&2
    exit 1
fi
cp "$WPLIST" "$PLIST.tmp.amdhv" && mv "$PLIST.tmp.amdhv" "$PLIST"
rm -rf "$OLDBAK"

echo "installed: $DEST"
echo "config.plist updated (previous version: config.plist.amdhv-backup-$STAMP)"
echo "boot-args now:$CUR$ADD"
echo
echo "Next: reboot from this EFI, then check with build/amdhv-info (SVM active on every CPU)"
echo "and 'sysctl kern.hv_support' (must print 1). Keep a working EFI WITHOUT this kext."
