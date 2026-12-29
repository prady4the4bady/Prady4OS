#!/bin/bash
# tools/fuzz/forbidden.sh -- the lines that no boot may print, one a line, from the one list there is.
source <(sed -n '/^GLOBAL_FORBIDDEN=/,/current FAIL.)"$/p' "$(dirname "$0")/../qemu_runner/boot_test.sh")
if [ "$(wc -l <<< "$GLOBAL_FORBIDDEN")" -lt 80 ]; then
    echo "the list in boot_test.sh was not found" >&2
    exit 1
fi
printf '%s\n' "$GLOBAL_FORBIDDEN"
