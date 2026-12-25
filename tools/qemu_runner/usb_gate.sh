#!/usr/bin/env bash
# DDR-1235: one boot with the USB devices that a gate names.
#   usb_gate.sh <arm> <image> "<device> ..." "<required lines>" ["<forbidden lines>"]
# A device is one of QEMU's own (usb-mouse, or pci:<device> for one that is not on
# the USB) or fake:<profile>[@<port>], played by usb_fake.py. QEMU_USB_HC names another
# controller than qemu-xhci. USB_DRIVES is "<name>=<image> ...", for devices with
# drive=<name>. USB_DO holds commands for QEMU's monitor, sent once the log has the line
# USB_WAIT (default: the driver waits for reports); "wait <text>" among them waits for
# another line. USB_SAID is a line
# that usb_fake.py must have written after the last reset of that device: what comes
# before it is the firmware's. USB_ORDER is two texts with a | between them: the first
# line with the one must come before the first line with the other. USB_ONCE holds
# lines, each of which must be in the log exactly once. The driver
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
for d in ${USB_DRIVES:-}; do
    args+=" -drive if=none,id=${d%%=*},format=raw,file=${d#*=}"
done
for d in $devs; do
    n=$((n + 1))
    if [ "${d#fake:}" != "$d" ]; then
        d=${d#fake:} at=""
        [ "${d%@*}" = "$d" ] || at=",port=${d#*@}"
        fakes+=("${d%@*}=build/usb$n.sock")
        args+=" -chardev socket,id=usb$n,path=build/usb$n.sock -device usb-redir,chardev=usb$n,bus=xhci.0$at"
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
def wait(line):
    while not os.path.exists(log) or line.encode() not in open(log, "rb").read():
        time.sleep(0.1)                  # until the gate ends and stops this
    time.sleep(0.5)
wait(line)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
for c in do.split(";"):
    if c.startswith("wait "):
        wait(c[5:])
        continue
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
if [ -n "${USB_SAID:-}" ]; then
    case $(tac "$base.fake" | sed "/^${USB_SAID%%:*}: reset\$/q") in
        *"$USB_SAID"*) ;;
        *) echo "[usb] $arm: usb_fake.py did not see: $USB_SAID"; bad=1 ;;
    esac
fi
if [ -n "${USB_ORDER:-}" ]; then
    first() { grep -anm1 -F -- "$1" "$base.log" | cut -d: -f1; }
    a=$(first "${USB_ORDER%%|*}") b=$(first "${USB_ORDER#*|}")
    if [ -z "$a" ] || [ -z "$b" ] || [ "$a" -gt "$b" ]; then
        echo "[usb] $arm: not in this order: $USB_ORDER (lines ${a:-none}, ${b:-none})"
        bad=1
    fi
fi
while IFS= read -r l; do
    [ -n "$l" ] || continue
    n=$(grep -acF -- "$l" "$base.log")
    [ "$n" = 1 ] || { echo "[usb] $arm: not once but $n times: $l"; bad=1; }
done <<< "${USB_ONCE:-}"
if [ "$bad" = 0 ]; then
    echo "[usb] $arm ok"
    exit 0
fi
echo "[usb] $arm FAIL"
grep -a "FAIL" "$base.out" | head -5
grep -as "\[xhci\]\|\[usbdisk\]\|\[usb\]\|\[usbfat\]\|USBFAT" "$base.log"
[ -z "$fake" ] || sed 's/^/[usb_fake] /' "$base.fake"
exit 1
