#!/usr/bin/env bash
# tools/lwip_src.sh <dir> -- put the lwIP sources that we compile into <dir>, with our patches (DDR-1272).
# The submodule is never changed: third_party/lwip-port/patches/*.patch is applied to this copy. A patch that no
# longer fits stops the build.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TO=$1
mkdir -p "$TO/src/netif"
cp -r "$ROOT/third_party/lwip/src/core" "$TO/src/"
cp "$ROOT/third_party/lwip/src/netif/ethernet.c" "$TO/src/netif/"
shopt -s nullglob
for p in "$ROOT"/third_party/lwip-port/patches/*.patch; do
  patch -s -p1 -F0 -d "$TO" < "$p" || { echo "[lwip] patch does not fit: $(basename "$p")" >&2; exit 1; }
done
