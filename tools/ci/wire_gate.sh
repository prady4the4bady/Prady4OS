#!/usr/bin/env bash
# DDR-1239 P1: one boot with tools/ci/wirepeer.py on the other end of the wire.
# The arms are judged HERE, on the peer's own log: what the guest really sent,
# not what it says it sent. WIRE_REQUIRED holds the exact lines, one per line.
set -u
IMG="$1"
NAME="$2"
mkdir -p build/gatelogs
LOG="build/gatelogs/$NAME-peer.log"
: > "$LOG"
# A unix socket path has at most 107 bytes, so not under build/.
DIR="$(mktemp -d)"
python3 tools/ci/wirepeer.py "$DIR" "$LOG" ${3:+"$3"} 2>"$LOG.err" &   # 6: a router; fw: the firewall's arms
PEER=$!
cleanup() {
    kill "$PEER" 2>/dev/null
    wait "$PEER" 2>/dev/null
    unlink "$DIR/peer.sock" 2>/dev/null
    unlink "$DIR/guest.sock" 2>/dev/null
    unlink "$DIR/done" 2>/dev/null
    rmdir "$DIR" 2>/dev/null
}
trap cleanup EXIT
for _ in $(seq 1 50); do
    grep -q '^wire peer up$' "$LOG" && break
    sleep 0.1
done
if ! grep -q '^wire peer up$' "$LOG"; then
    echo "[wire] FAIL -- the peer did not start"; cat "$LOG.err"
    exit 2
fi

QEMU_NET_WIRE="$DIR" bash tools/qemu_runner/boot_test.sh "$IMG"
rc=$?
# Judged on every run, so that a red boot still shows what the peer saw.
echo "[wire] peer log:"; sed 's/^/    /' "$LOG"
[ -s "$LOG.err" ] && { echo "[wire] FAIL -- the peer broke:"; cat "$LOG.err"; exit 2; }
fail=0
while IFS= read -r want; do
    [ -n "$want" ] || continue
    grep -qxF "$want" "$LOG" || { echo "[wire] FAIL -- missing: $want"; fail=1; }
done <<REQ
$WIRE_REQUIRED
REQ
[ "$rc" -eq 0 ] || exit "$rc"
[ "$fail" -eq 0 ] || exit 3
echo "[wire] PASS -- $NAME"
