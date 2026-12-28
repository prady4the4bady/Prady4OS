#!/usr/bin/env python3
"""DDR-1257: smoke-qsim. Usage: qsimcheck.py host <qsim> | boot <image>

Writes circuits, computes here a second time what they give, and compares with what the
program prints: a host build of user/qsim.c, or /QSIM.ELF on the console of PRADYOS.

The state is a dictionary from basis states to amplitudes and a gate is a rule for one basis
state, so nothing is shared with the way qsim.c goes over its array.
"""
import cmath
import math
import os
import random
import re
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
import vmmcheck  # noqa: E402  (types on the console, reads the log)

WORK = "build/gatelogs/qsim"

R = math.sqrt(0.5)
E = cmath.exp
ONE = {
    "id": lambda t: ((1, 0), (0, 1)), "h": lambda t: ((R, R), (R, -R)), "x": lambda t: ((0, 1), (1, 0)),
    "y": lambda t: ((0, -1j), (1j, 0)), "z": lambda t: ((1, 0), (0, -1)), "s": lambda t: ((1, 0), (0, 1j)),
    "sdg": lambda t: ((1, 0), (0, -1j)), "t": lambda t: ((1, 0), (0, E(.25j * math.pi))),
    "tdg": lambda t: ((1, 0), (0, E(-.25j * math.pi))), "u1": lambda t: ((1, 0), (0, E(1j * t))),
    "rx": lambda t: ((math.cos(t / 2), -1j * math.sin(t / 2)), (-1j * math.sin(t / 2), math.cos(t / 2))),
    "ry": lambda t: ((math.cos(t / 2), -math.sin(t / 2)), (math.sin(t / 2), math.cos(t / 2))),
    "rz": lambda t: ((E(-.5j * t), 0), (0, E(.5j * t))),
}


def step(state, name, angle, q):
    new = {}
    for b, amp in state.items():
        if name in ONE:
            m, was = ONE[name](angle), b >> q[0] & 1
            to = [(b & ~(1 << q[0]) | v << q[0], m[v][was]) for v in (0, 1)]
        elif name == "cz":
            to = [(b, -1 if all(b >> k & 1 for k in q) else 1)]
        elif name in ("cx", "ccx"):
            to = [(b ^ 1 << q[-1] if all(b >> k & 1 for k in q[:-1]) else b, 1)]
        else:                                  # swap
            u, v = b >> q[0] & 1, b >> q[1] & 1
            to = [(b & ~(1 << q[0]) & ~(1 << q[1]) | v << q[0] | u << q[1], 1)]
        for k, f in to:
            new[k] = new.get(k, 0) + f * amp
    return {k: v for k, v in new.items() if abs(v) > 1e-15}


class Circuit:
    def __init__(self, n, bits=None):
        self.n, self.ops, self.bits = n, [], bits or list(range(n))        # bits[i]: where qubit i goes
        self.source = None

    def add(self, name, *q, angle=None):
        """angle: (text, value)"""
        self.ops.append((name, angle, q))
        return self

    def text(self):
        if self.source:
            return self.source
        out = ["OPENQASM 2.0;", 'include "qelib1.inc";', f"qreg q[{self.n}];", f"creg c[{self.n}];"]
        for name, a, q in self.ops:
            out.append(name + (f"({a[0]})" if a else "") + " " + ",".join(f"q[{k}]" for k in q) + ";")
        out += [f"measure q[{i}] -> c[{b}];" for i, b in enumerate(self.bits)]
        return "\n".join(out) + "\n"

    def lines(self):
        s = {0: 1}
        for name, a, q in self.ops:
            s = step(s, name, a and a[1], q)
        p = {}
        for b, amp in s.items():
            k = sum((b >> i & 1) << to for i, to in enumerate(self.bits))
            p[k] = p.get(k, 0) + abs(amp) ** 2
        return p


def circuits():
    pi = math.pi
    out = {"BELL": Circuit(2).add("h", 0).add("cx", 0, 1)}
    g = out["GHZ"] = Circuit(16).add("h", 0)
    for i in range(15):
        g.add("cx", i, i + 1)
    # Grover's search for 101 among 8, two rounds: 0.945 in theory.
    g = out["GROVER"] = Circuit(3)
    for q in range(3):
        g.add("h", q)
    for _ in range(2):
        g.add("x", 1).add("h", 2).add("ccx", 0, 1, 2).add("h", 2).add("x", 1)
        for name in ("h", "x"):
            for q in range(3):
                g.add(name, q)
        g.add("h", 2).add("ccx", 0, 1, 2).add("h", 2)
        for name in ("x", "h"):
            for q in range(3):
                g.add(name, q)
    # All gates, all kinds of angles, bits in another order.
    rnd = random.Random(1257)
    g = out["ALL"] = Circuit(4, [2, 0, 3, 1])
    angles = [("pi/3", pi / 3), ("-pi/5", -pi / 5), ("0.7", .7), ("2*pi/7", 2 * pi / 7), ("-3.25", -3.25), ("9*pi/2", 4.5 * pi)]
    names = list(ONE) + ["cx", "cz", "swap", "ccx"]
    for i in range(120):
        name = names[i % len(names)]
        n = {"ccx": 3}.get(name, 1 if name in ONE else 2)
        g.add(name, *rnd.sample(range(4), n), angle=rnd.choice(angles) if name in ("rx", "ry", "rz", "u1") else None)
    # Statements for a whole register, and no more than 16 of the 32 results are printed.
    g = out["WHOLE"] = Circuit(5)
    for name, a in (("h", None), ("t", None), ("rx", ("pi/7", pi / 7))):
        for q in range(5):
            g.add(name, q, angle=a)
    g.source = ("OPENQASM 2.0;\n// all five\nqreg q[5]; creg c[5];\nh q;\nbarrier q;\nt q; rx(pi/7) q;\n"
                "measure q -> c;\n")
    return out


BAD = {                                        # text -> the line and the reason
    "BIG": ("OPENQASM 2.0;\nqreg q[17];\n", 2, "a register may have 1 to 16"),
    "GATE": ("OPENQASM 2.0;\nqreg q[1];\ncreg c[1];\n\nu9 q[0];\n", 5, "this gate is not known"),
    "INDEX": ("OPENQASM 2.0;\nqreg q[2];\nh q[2];\n", 3, "the index is too large"),
    "LATE": ("OPENQASM 2.0;\nqreg q[1];\ncreg c[1];\nmeasure q -> c;\nh q[0];\n", 5, "a gate after the measurement"),
    "SAME": ("OPENQASM 2.0;\nqreg q[2];\ncx q[1],q[1];\n", 3, "the same qubit twice"),
    "ZERO": ("OPENQASM 2.0;\nqreg q[1];\nrx(pi/0) q[0];\n", 3, "a division by 0"),
    "NONE": ("OPENQASM 2.0;\nqreg q[1];\nh q[0];\n", 4, "nothing is measured"),
}


def result(c):
    p = sorted(c.lines().items(), key=lambda kv: (-round(kv[1], 9), kv[0]))
    out = [f"qsim: sim, qubits {c.n}, gates {len(c.ops)}, simulated on this processor"]
    for k, v in p[:16]:
        n = int(v * 1e5 + .5)
        if n:
            out.append(f"qsim: {k:0{c.n}b} {n // 100000}.{n % 100000:05d}")
    return out


def judge(run):
    """run(arguments) gives the lines that begin with "qsim: " and the exit code."""
    bad = []

    def arm(name, ok, why):
        print(f"[qsim] {name} {'ok' if ok else 'FAIL'}: {why}", flush=True)
        if not ok:
            bad.append(name)

    wrong = {n: got for n, c in circuits().items() if (got := run(f"{n}.QC")) != (result(c), 0)}
    arm("Q1", not wrong, wrong or f"{len(circuits())} circuits as the second implementation has them")
    wrong = {n: got for n, (_, line, why) in BAD.items() if (got := run(f"{n}.QC")) != ([f"qsim: line {line}: {why}"], 1)}
    arm("Q2", not wrong, wrong or f"{len(BAD)} faulty files refused")
    got = run("BELL.QC", dev="hw")
    arm("Q3", got == (["qsim: hw: there is no quantum processor, and no driver for one"], 1), got)
    lines, code = run("GROVER.QC", shots=1000)
    want = result(circuits()["GROVER"])
    hits, sane = 0, code == 0 and len(lines) == len(want) and lines[:1] == want[:1]
    for a, b in zip(lines[1:], want[1:]):
        m = re.fullmatch(re.escape(b) + r" (\d+) of 1000", a)
        p = float(b.split()[2])
        sane = sane and m and abs(int(m[1]) - 1000 * p) <= 5 * math.sqrt(1000 * p * (1 - p))
        hits += int(m[1]) if m else 0
    arm("Q4", sane and hits == 1000, lines[1:3])
    print("[qsim] " + ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


def files():
    for name, c in circuits().items():
        yield f"{name}.QC", c.text()
    for name, (text, _, _) in BAD.items():
        yield f"{name}.QC", text


def host(prog):
    for name, text in files():
        with open(f"{WORK}/{name}", "w") as f:
            f.write(text)

    def run(name, dev=None, shots=None):
        r = subprocess.run([prog] + (["-d", dev] if dev else []) + [f"{WORK}/{name}"] + ([str(shots)] if shots else []),
                           capture_output=True, text=True)
        sys.stderr.write(r.stderr)
        return r.stdout.split("\n")[:-1], r.returncode
    return judge(run)


def boot(image):
    vmmcheck.LOG, vmmcheck.FAT, vmmcheck.WORK = "build/smoke-qsim-serial.log", "build/qsim-fat.img", WORK
    shutil.copyfile("build/fat.img", vmmcheck.FAT)
    for name, text in files():
        vmmcheck.made(name, text.encode())
    vm = vmmcheck.Machine(image, "NEXUS KERNEL OK\nqsim-is-over", TIMEOUT_S="240")

    def run(name, dev=None, shots=None):
        start = vm.at
        vm.line("run /QSIM.ELF " + (f"-d {dev} " if dev else "") + f"/{name}" + (f" {shots}" if shots else ""))
        code = vm.status(name.split(".")[0])
        # The shell does not echo: the first line stands behind its prompt.
        return re.findall(r"(?m)^(?:prism> )*(qsim: .*)$", vm.text()[start:vm.at]), code
    rc = 1
    try:
        if vm.wait("PRISM_READY", 120):
            rc = judge(run)
        vm.line("echo qsim-is-over")
    except vmmcheck.Ended:
        print("[qsim] FAIL: the boot ended early")
        rc = 1
    return 1 if vm.close() or rc else 0


if __name__ == "__main__":
    os.makedirs(WORK, exist_ok=True)
    sys.exit(host(sys.argv[2]) if sys.argv[1] == "host" else boot(sys.argv[2]))
