#!/usr/bin/env python3
"""tools/ci/swapent_check.py -- DDR-1190 A1.11: smoke-swapent's kill check.

TAMPER, REPLAY and C2 must each be ended by an integrity failure on their OWN
page. Each role prints `PRADYOS_SWAP_<ROLE> armed` just before the touch that
must kill it, and the kernel prints `[swap] integrity FAIL pid=<pid> slot=<n>`
when it refuses that page. So after the first armed line there must be FAIL
lines naming three distinct pids. A kill for any other reason (a plain fault,
OOM) leaves no FAIL line, and the count falls short. SURVIVED and HANDLER lines
are refused by the gate's FORBIDDEN_SENTINEL, not here.
"""
import re
import sys


def main(path):
    with open(path, 'rb') as f:
        text = f.read().decode('utf-8', 'replace')
    armed = [m.start() for m in
             re.finditer(r'PRADYOS_SWAP_(TAMPER|REPLAY|C2) armed', text)]
    if len(armed) != 3:
        print(f'[swapent] FAIL: {len(armed)} armed lines, want 3 (TAMPER REPLAY C2)')
        return 1
    first = min(armed)
    pids = {int(m.group(1)) for m in
            re.finditer(r'\[swap\] integrity FAIL pid=(\d+) slot=\d+', text)
            if m.start() > first}
    if len(pids) < 3:
        print(f'[swapent] FAIL: integrity FAIL lines name {len(pids)} distinct '
              f'pids after the first armed line, want 3: {sorted(pids)}')
        return 1
    print(f'[swapent] kills: integrity FAIL for pids {sorted(pids)}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
