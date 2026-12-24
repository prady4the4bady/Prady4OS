#!/usr/bin/env bash
# DDR-1235: one boot with the USB devices that a gate names.
#   usb_gate.sh <arm> <image> "<device> ..." "<required lines>" ["<forbidden lines>"]
# A device is one of QEMU's own (usb-mouse) or fake:<profile>, played by
# usb_fake.py. QEMU_USB_HC names another controller than qemu-xhci. The driver
# sets devices up before "[xhci] scan done" and at no other time. So the boot may
# stop at that line, and a forbidden hid-armed that is not in the log then would
# not have come later.
set -uo pipefail
arm=$1 img=$2 devs=$3 want=$4 never=${5:-}
cd "$(dirname "$0")/../.." || exit 2
mkdir -p build/gatelogs
base=build/gatelogs/usb-$arm
rm -f "$base".*

args="" fakes=() n=0 fake=""
for d in $devs; do
    n=$((n + 1))
    if [ "${d#fake:}" != "$d" ]; then
        fakes+=("${d#fake:}=build/usb$n.sock")
        args+=" -chardev socket,id=usb$n,path=build/usb$n.sock -device usb-redir,chardev=usb$n,bus=xhci.0"
    else
        args+=" -device $d,bus=xhci.0"
    fi
done
if [ "${#fakes[@]}" -gt 0 ]; then
    python3 tools/qemu_runner/usb_fake.py "$base.fake" "${fakes[@]}" &
    fake=$!
    trap 'kill "$fake" 2>/dev/null' EXIT
    for _ in $(seq 100); do
        grep -qs '^listening' "$base.fake" && break
        sleep 0.1
    done
    grep -qs '^listening' "$base.fake" || { echo "[usb] $arm FAIL: usb_fake.py did not start"; exit 1; }
fi

bad=0
SERIAL_LOG=$PWD/$base.log KEEP_SERIAL=1 TIMEOUT_S=${TIMEOUT_S:-90} QEMU_USB="$args" \
EXTRA_SENTINEL="$want"$'\n'"[xhci] scan done" \
    bash tools/qemu_runner/boot_test.sh "$img" > "$base.out" 2>&1 || bad=1
# boot_test.sh renames the capture of a boot that failed.
[ -e "$base.log" ] || mv "$base".log.fail-* "$base.log" 2>/dev/null
while IFS= read -r l; do
    if [ -n "$l" ] && grep -qaFs -- "$l" "$base.log"; then
        echo "[usb] $arm: forbidden line: $l"
        bad=1
    fi
done <<< "$never"
if [ "$bad" = 0 ]; then
    echo "[usb] $arm ok"
    exit 0
fi
echo "[usb] $arm FAIL"
grep -a "FAIL" "$base.out" | head -5
grep -as "\[xhci\]" "$base.log"
[ -z "$fake" ] || sed 's/^/[usb_fake] /' "$base.fake"
exit 1
