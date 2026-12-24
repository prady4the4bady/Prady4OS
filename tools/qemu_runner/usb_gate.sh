#!/usr/bin/env bash
# DDR-1235: one boot with the USB devices that a gate names.
#   usb_gate.sh <arm> <image> "<device> ..." "<required lines>" ["<forbidden lines>"]
# A device is one of QEMU's own (usb-mouse, or pci:<device> for one that is not on
# the USB) or fake:<profile>, played by usb_fake.py. QEMU_USB_HC names another
# controller than qemu-xhci. USB_DO holds commands for QEMU's monitor, sent once the
# log has the line USB_WAIT (default: the driver waits for reports). The driver
# sets devices up before "[xhci] scan done" and at no other time. So the boot may
# stop at that line, and a forbidden hid-armed that is not in the log then would
# not have come later.
set -uo pipefail
arm=$1 img=$2 devs=$3 want=$4 never=${5:-}
cd "$(dirname "$0")/../.." || exit 2
mkdir -p build/gatelogs
base=build/gatelogs/usb-$arm
rm -f "$base".*

args="" fakes=() n=0 fake="" kids=()
trap '[ "${#kids[@]}" = 0 ] || kill "${kids[@]}" 2>/dev/null' EXIT
for d in $devs; do
    n=$((n + 1))
    if [ "${d#fake:}" != "$d" ]; then
        fakes+=("${d#fake:}=build/usb$n.sock")
        args+=" -chardev socket,id=usb$n,path=build/usb$n.sock -device usb-redir,chardev=usb$n,bus=xhci.0"
    elif [ "${d#pci:}" != "$d" ]; then
        args+=" -device ${d#pci:}"
    else
        args+=" -device $d,bus=xhci.0"
    fi
done
if [ "${#fakes[@]}" -gt 0 ]; then
    python3 tools/qemu_runner/usb_fake.py "$base.fake" "${fakes[@]}" &
    fake=$!
    kids+=("$fake")
    for _ in $(seq 100); do
        grep -qs '^listening' "$base.fake" && break
        sleep 0.1
    done
    grep -qs '^listening' "$base.fake" || { echo "[usb] $arm FAIL: usb_fake.py did not start"; exit 1; }
fi

if [ -n "${USB_DO:-}" ]; then
    args+=" -chardev socket,id=usbmon,path=build/usbmon.sock,server=on,wait=off -mon chardev=usbmon,mode=readline"
    python3 - "$base.log" build/usbmon.sock "$USB_DO" "${USB_WAIT:-[xhci] hid-armed}" <<'PY' &
import os, socket, sys, time
log, path, do, line = sys.argv[1:]
while not os.path.exists(log) or line.encode() not in open(log, "rb").read():
    time.sleep(0.1)                      # until the gate ends and stops this
time.sleep(0.5)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
for c in do.split(";"):
    s.sendall(c.encode() + b"\n")
    time.sleep(0.1)
PY
    kids+=("$!")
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
