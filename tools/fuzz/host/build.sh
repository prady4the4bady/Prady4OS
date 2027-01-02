#!/usr/bin/env bash
# tools/fuzz/host/build.sh -- the kernel's parsers as programs of this machine (DDR-1264 4). From the top of the tree:
#   bash tools/fuzz/host/build.sh [target...]     -> build/fuzzhost/fz_<target>, build/fuzzhost/base/*.img
# gcc, because it reports compared values to a function of ours. `minsize` is a word that only Clang knows.
set -eu
H=tools/fuzz/host
B=build/fuzzhost
ALL="toy sfs ext4 fat32 pdrive part elf usb aml"
INC=$(find kernel -name '*.h' ! -path '*aarch64*' ! -path '*riscv64*' -printf '%h\n' | sort -u | sed 's/^/-iquote /')
CHECK="-fsanitize=address,undefined -fno-sanitize-recover=all"
COV="-fsanitize-coverage=trace-pc,trace-cmp"
CC="gcc -std=gnu11 -g -Wall -Wextra -Werror -fno-omit-frame-pointer -fno-stack-protector -iquote $H"

kernel_files() {
    case $1 in
    sfs)    echo kernel/fs/sfs/sfs.c kernel/fs/sfs/lz4.c ;;
    ext4)   echo kernel/fs/ext4/ext4.c ;;
    fat32)  echo kernel/fs/fat32/fat32.c ;;
    pdrive) echo kernel/fs/pdrive/pdrive.c ;;
    part)   echo kernel/drivers/blk/blk_part.c kernel/drivers/usb/usb_vol.c ;;
    elf)    echo kernel/exec/elf.c ;;
    usb)    echo kernel/drivers/usb/usb_desc.c kernel/drivers/usb/usb_hub.c kernel/drivers/usb/usb_scsi.c ;;
    esac                                        # toy has none; t_aml.c includes aml.c
}
build() {
    local t=$1 o=$B/o-$1 f src=$H/t_$1.c cov="$COV" d=
    mkdir -p "$o"
    case $t in
    sfs | ext4 | fat32 | pdrive) src=$H/t_fs.c cov= d="-DFS_NAME=\"$t\" -DFS_INIT=${t}_register" ;;
    esac
    [ "$t" != pdrive ] || d="$d -DFS_MEMORY=(1u<<20)"
    rm -f "$o"/*.o
    for f in $(kernel_files "$t"); do
        $CC -O1 $CHECK $COV $INC -Dminsize= -Dmemcmp=host_memcmp -c "$f" -o "$o/$(basename "$f" .c).o"
    done
    $CC -O1 $CHECK $cov $INC $d -c "$src" -o "$o/target.o"
    $CC -O1 $CHECK $INC -c $H/stand.c -o "$o/stand.o"
    $CC -O2 -c $H/engine.c -o "$o/engine.o"
    gcc $CHECK -pthread -o "$B/fz_$t" "$o"/*.o
}

mkdir -p $B/base
tar -xJf $H/base.tar.xz -C $B/base
for t in ${*:-$ALL}; do rm -f "$B/fz_$t"; build "$t" & done
wait
for t in ${*:-$ALL}; do [ -x "$B/fz_$t" ] || { echo "[fuzz-host] $t: not built"; exit 1; }; done
