#!/usr/bin/env python3
"""DDR-1232 arm S: the kernel and lwIP both contain stack canary checks.

usage: harden_check.py <kernel.elf> <liblwip.a>

Counts the functions that can call __stack_chk_fail, separately for lwIP
(the names its archive defines) and for the rest of the kernel. The minimum is
what the step had when it merged, less 10%: a build that lost the flag has 0.
"""
import re
import subprocess
import sys

MIN_KERNEL = 438
MIN_LWIP = 21


def run(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def main(elf, lwip):
    names = {l.split()[-1] for l in run('llvm-nm', '--defined-only', lwip).splitlines()
             if len(l.split()) == 3 and l.split()[1] in 'tTwW'}
    if not names:
        print('[harden] FAIL: no functions in ' + lwip)
        return 1
    fn, have = None, {'kernel': set(), 'lwip': set()}
    for l in run('llvm-objdump', '-d', '--no-show-raw-insn', elf).splitlines():
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:$', l)
        if m:
            fn = m.group(1)
        elif '<__stack_chk_fail>' in l and 'call' in l:
            have['lwip' if fn in names else 'kernel'].add(fn)
    k, n = len(have['kernel']), len(have['lwip'])
    ok = k >= MIN_KERNEL and n >= MIN_LWIP and k and n
    print('[harden] %s S functions with a canary: kernel=%d (at least %d) lwip=%d (at least %d)'
          % ('ok' if ok else 'FAIL', k, MIN_KERNEL, n, MIN_LWIP))
    return 0 if ok else 1


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
