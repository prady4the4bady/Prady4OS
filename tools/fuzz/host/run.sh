#!/usr/bin/env bash
# tools/fuzz/host/run.sh -- run the parsers that build.sh made (DDR-1264 4.5). From the top of the tree:
#   run.sh gate            arms Y1 to Y5
#   run.sh <seconds> <seed> [target...]     search each target, from what is kept in the tree and in build/fuzzhost
set -u
H=tools/fuzz/host
B=build/fuzzhost
base() {
    case $1 in
    sfs)          echo sfs-0 sfs-1 sfs-empty ;;
    ext4)         echo ext4-0 ext4-1 ext4-2 ;;
    fat32)        echo fat32-0 ;;
    toy | pdrive) echo toy ;;                   # pdrive has no disk, but there is always an image
    part)         echo part-0 part-1 ;;
    elf)          echo elf-0 elf-1 elf-2 elf-3 elf-4 elf-5 elf-6 elf-7 ;;
    usb)          echo usb ;;
    aml)          echo aml-0 aml-2 ;;
    net)          echo net ;;
    esac
}
fz() {                                          # target, command, its words
    local t=$1 c=$2 b i=
    shift 2
    mkdir -p "$B/w-$t"
    for b in $(base "$t"); do i="$i -b $B/base/$b.img"; done
    "$B/fz_$t" "$c" $i -w "$B/w-$t" "$@"
}

if [ "${1:-}" = gate ]; then
    fz toy gate -s 1 overflow "its time" "not given"
    for t in sfs ext4 fat32 pdrive part elf usb aml net; do
        l=$(fz "$t" kept "$H/kept/$t.txt" 2>&1) && ok=1 || ok=0
        [ $ok = 1 ] || echo "$l"
        echo "[fuzz-host] Y5 $t ok=$ok $(echo "$l" | tail -1)"
    done
    exit 0                                      # smoke-fuzz-host looks for each arm's line
fi
s=$1 seed=$2
shift 2
rc=0
for t in ${*:-sfs ext4 fat32 pdrive part elf usb aml net}; do
    mkdir -p "$B/w-$t"
    [ -s "$B/w-$t/kept-$t.txt" ] || cp "$H/kept/$t.txt" "$B/w-$t/kept-$t.txt"
    fz "$t" run -s "$seed" "$s" || rc=1
done
exit $rc
