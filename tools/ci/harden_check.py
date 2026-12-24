#!/usr/bin/env python3
"""DDR-1232 arms S, T and U, on the files.

usage: harden_check.py <kernel.elf> <liblwip.a> <libc.a> <program.o>...

S: the kernel and lwIP both contain stack canary checks. Counts the functions
that can call __stack_chk_fail, separately for lwIP (the names its archive
defines) and for the rest of the kernel.
T: every indirect call and jump follows a type check on the same register,
except jumps through a switch table in read-only data and the names in ALLOWED.
U: musl and each given program contain canary checks. Counts the references to
__stack_chk_fail, which the compiler makes, before the files are linked.
Each check also has one of the two forms that cfi_target() in kernel/harden.c
can read, so that the panic can name the target.

The minimums are what each step had when it merged, less 10%: a build that lost
a flag has 0.
"""
import re
import subprocess
import sys

MIN_KERNEL = 438
MIN_LWIP = 21
MIN_CALLS = 144
MIN_MUSL = 9
MIN_PROGRAMS = 22

# smep_probe_jmp jumps to a user address on purpose (DDR-1040).
ALLOWED = {'smep_probe_jmp'}


def run(*cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def checked(win, reg):
    """The three instructions in front of a call or jump through `reg`. Returns the
    distance from the compare to the ud2, or 0 if they are not a check."""
    if len(win) < 3:
        return 0
    (add_at, add), (_, je), (ud2_at, ud2) = win[-3:]
    m = re.match(r'addl\s+-0x4\((%\w+)\), %r1[01]d', add)
    ok = m and m.group(1) == reg and je.startswith('je') and ud2.startswith('ud2')
    return ud2_at - add_at if ok else 0


def refs(path):
    return run('llvm-readelf', '-rW', path).count(' __stack_chk_fail ')


def main(elf, lwip, libc, objs):
    syms = [l.split() for l in run('llvm-nm', '--defined-only', elf).splitlines()]
    addr = {s[2]: int(s[0], 16) for s in syms if len(s) == 3}
    ro = range(addr['__text_end'], addr['__rodata_end'])
    lw = {l.split()[-1] for l in run('llvm-nm', '--defined-only', lwip).splitlines()
          if len(l.split()) == 3 and l.split()[1] in 'tTwW'}
    if not lw:
        print('[harden] FAIL: no functions in ' + lwip)
        return 1

    def table(text):
        """An index into a table in read-only data."""
        m = re.search(r'(-?0x[0-9a-f]+)\(,%\w+,8\)', text)
        return bool(m) and int(m.group(1), 16) % (1 << 64) in ro

    fn, win = None, []
    canary = {'kernel': set(), 'lwip': set()}
    calls, tables, bad, form = 0, 0, [], []
    for l in run('llvm-objdump', '-d', '--no-show-raw-insn', elf).splitlines():
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:$', l)
        if m:
            fn, win = m.group(1), []
            continue
        m = re.match(r'^\s*([0-9a-f]+):\s+(\S.*)$', l)
        if not m:
            continue
        at, t = int(m.group(1), 16), m.group(2)
        m = re.match(r'callq?\s+0x([0-9a-f]+)', t)
        if m and int(m.group(1), 16) == addr['__stack_chk_fail']:
            canary['lwip' if fn in lw else 'kernel'].add(fn)
        m = re.match(r'(callq?|jmpq?)\s+\*(\S.*)$', t)
        if m:
            d = checked(win, m.group(2))
            if d:
                calls += 1
                if d not in (6, 10):
                    form.append('%s: %s' % (fn, ' '.join(t.split())))
            elif m.group(1).startswith('jmp') and (table(m.group(2)) or (win and table(win[-1][1]))):
                tables += 1
            elif fn not in ALLOWED:
                bad.append('%s: %s' % (fn, ' '.join(t.split())))
        win = win[-3:] + [(at, t)]

    k, n = len(canary['kernel']), len(canary['lwip'])
    s_ok = k >= MIN_KERNEL and n >= MIN_LWIP and k and n
    print('[harden] %s S functions with a canary: kernel=%d (at least %d) lwip=%d (at least %d)'
          % ('ok' if s_ok else 'FAIL', k, MIN_KERNEL, n, MIN_LWIP))
    t_ok = not bad and not form and calls >= MIN_CALLS and calls
    print('[harden] %s T indirect calls: checked=%d (at least %d) switch=%d unchecked=%d unread=%d'
          % ('ok' if t_ok else 'FAIL', calls, MIN_CALLS, tables, len(bad), len(form)))
    for b in bad[:10]:
        print('[harden]   without a check: ' + b)
    for b in form[:10]:
        print('[harden]   the panic cannot read: ' + b)
    c = refs(libc)
    per = {o.split('/')[-1][:-2]: refs(o) for o in objs}
    u_ok = c >= MIN_MUSL and sum(per.values()) >= MIN_PROGRAMS and all(per.values())
    print('[harden] %s U canary checks: musl=%d (at least %d) programs=%d (at least %d): %s'
          % ('ok' if u_ok else 'FAIL', c, MIN_MUSL, sum(per.values()), MIN_PROGRAMS,
             ' '.join('%s=%d' % e for e in per.items())))
    return 0 if s_ok and t_ok and u_ok else 1


if __name__ == '__main__':
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    sys.exit(main(*sys.argv[1:4], sys.argv[4:]))
