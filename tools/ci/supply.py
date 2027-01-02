#!/usr/bin/env python3
"""DDR-1274: no secret in the tree, and docs/COMPONENTS.md says what is borrowed.

    supply.py selftest   try every check on a small repository made here (P1 to P4)
    supply.py            check this repository (P5)

Every shape stands for a token that has one. Patterns do not match their own text, so no file is left out.
"""
import hashlib
import os
import re
import subprocess
import sys
import tempfile

A = "[A-Za-z0-9]"
SHAPES = {
    "GitHub token": r"\bgh[opsur]_" + A + r"{36}",
    "GitHub fine-grained token": r"\bgithub_pat_[A-Za-z0-9_]{40,}",
    "API key sk-": r"\bsk-(?:[A-Za-z0-9]+-){0,3}[A-Za-z0-9_]{32,}",
    "AWS key": r"\b(?:AKIA|ASIA)[0-9A-Z]{16}\b",
    "Google key": r"\bAIza[0-9A-Za-z_-]{35}",
    "Slack token": r"\bxox[abprs]-[0-9A-Za-z-]{20,}",
    "npm token": r"\bnpm_" + A + r"{36}",
    "private key": r"-----BEGIN (?:[A-Z]+ )*PRIVATE KEY(?: BLOCK)?-----",
}
SECRET = re.compile("|".join("(%s)" % p for p in SHAPES.values()).encode())
KEYFILE = re.compile(r"(?:^|/)(?:\.env(?:\..*)?|\.netrc|\.npmrc|\.pypirc|id_(?:rsa|dsa|ecdsa|ed25519)|credentials\.json"
                     r"|[^/]+\.(?:pem|key|p12|pfx|jks|keystore|ppk|kdbx))$")
MANIFEST = re.compile(r"(?:^|/)(?:package(?:-lock)?\.json|Cargo\.(?:toml|lock)|requirements[^/]*\.txt|pyproject\.toml"
                      r"|go\.(?:mod|sum)|Gemfile(?:\.lock)?|yarn\.lock|Dockerfile[^/]*)$")
LIST = "docs/COMPONENTS.md"
OURS = {"third_party/lwip-port", "third_party/musl-overlay"}


def git(root, *args):
    return subprocess.run(["git", "-C", root, *args], check=True, capture_output=True, text=True).stdout


def files(root):
    """Tracked files, and new ones that are not ignored: the next commit's as well as the last one's."""
    names = git(root, "ls-files", "-z") + git(root, "ls-files", "-z", "--others", "--exclude-standard")
    return sorted(n for n in set(names.split("\0")) if n and os.path.isfile(os.path.join(root, n)))


def read(root, name):
    with open(os.path.join(root, name), "rb") as f:
        return f.read()


def secrets(root):
    bad = []
    for n in files(root):
        if KEYFILE.search(n):
            bad.append("%s: a key file" % n)
        data = read(root, n)
        for m in SECRET.finditer(data):
            # the place only: a report must not publish the secret again
            bad.append("%s:%d: %s" % (n, data.count(b"\n", 0, m.start()) + 1, list(SHAPES)[m.lastindex - 1]))
    return bad


def components(root):
    """Every borrowed thing in the tree needs its own row in the list, with its own pin."""
    names = files(root)
    if LIST not in names:
        return ["%s is missing" % LIST]
    rows = [line for line in read(root, LIST).decode().splitlines() if line.startswith("|")]
    bad = []

    def need(what, *words):
        if not any(all("`%s`" % w in row for w in words) for row in rows):
            bad.append("%s: no row in %s with %s" % (what, LIST, " and ".join(words)))

    links = {}
    for line in git(root, "ls-files", "-s").splitlines():
        mode, sha, _, path = line.replace("\t", " ").split(" ", 3)
        if mode == "160000":
            links[path] = sha
            need(path, path, sha)
    tops = {"/".join(n.split("/")[:2]) for n in names if n.startswith("third_party/") and n.count("/") > 1}
    for path in sorted(tops - set(links) - OURS):
        need(path, path)
    for row in rows:
        m = re.search(r"`sha256:([0-9a-f]{64})` \| `([^`]+)`", row)
        if m and (m[2] not in names or hashlib.sha256(read(root, m[2])).hexdigest() != m[1]):
            bad.append("%s is not the file in %s" % (m[2], LIST))
    for n in names:
        if MANIFEST.search(n):
            need(n, n)
            if n.split("/")[-1].startswith("Dockerfile"):
                for image in re.findall(r"^FROM\s+(\S+)", read(root, n).decode(), re.M):
                    need(n, n, image)
        if n.startswith(".github/workflows/"):
            for action in sorted(set(re.findall(r"\buses:\s*([^\s#]+)", read(root, n).decode()))):
                if not action.startswith("./"):
                    need(n, action)
    return bad


def selftest():
    ok = True

    def arm(name, good, text):
        nonlocal ok
        ok = ok and good
        print("[supply] %s ok=%d %s" % (name, good, text))

    # put together here, so that this file holds no secret's shape
    x = "aB3" * 20
    examples = {
        "GitHub token": ["gh" + c + "_" + x[:36] for c in "opsur"],
        "GitHub fine-grained token": ["github" + "_pat_" + x[:50]],
        "API key sk-": ["sk" + "-" + x[:40], "sk" + "-ant-api03-" + x[:40]],
        "AWS key": ["AK" + "IA" + "Q7" * 8, "AS" + "IA" + "Q7" * 8],
        "Google key": ["AI" + "za" + x[:35]],
        "Slack token": ["xo" + "xb-" + "1234567890-" + x[:20]],
        "npm token": ["npm" + "_" + x[:36]],
        "private key": ["-----BEGIN " + k + "PRIVATE KEY" + e + "-----"
                        for k, e in (("", ""), ("RSA ", ""), ("OPENSSH ", ""), ("PGP ", " BLOCK"))],
    }
    with tempfile.TemporaryDirectory() as d:
        def put(name, text):
            os.makedirs(os.path.dirname(os.path.join(d, name)) or d, exist_ok=True)
            with open(os.path.join(d, name), "w") as f:
                f.write(text)

        def only(name, text):
            """The reports while the file `name` holds `text`; the old state comes back afterwards."""
            path = os.path.join(d, name)
            old = open(path).read() if os.path.exists(path) else None
            put(name, text)
            out = secrets(d) + components(d)
            if old is None:
                os.unlink(path)
            else:
                put(name, old)
            return out

        git(d, "init", "-q")
        pin, font = "1" * 40, "a font reader\n"
        put("plain.c", "int skeleton; /* sk-" + "short, ghp_" + " and a BEGIN without an end */\n")
        put(".gitignore", "out/\n")
        put("tools/font.h", font)
        put("Dockerfile", "FROM box:1\n")
        put("tool/package.json", "{}\n")
        put(".github/workflows/ci.yml", "steps:\n  - uses: a/b@v1\n  - uses: ./local\n")
        row = "| lib | `%s` | `third_party/lib` |\n" % pin
        row += "| font | `sha256:%s` | `tools/font.h` |\n" % hashlib.sha256(font.encode()).hexdigest()
        row += "| image | `box:1` | `Dockerfile` |\n| tool | none | `tool/package.json` |\n| action | `a/b@v1` | ci |\n"
        put(LIST, row)
        git(d, "add", "-A")
        git(d, "update-index", "--add", "--cacheinfo", "160000,%s,third_party/lib" % pin)
        clean = secrets(d) + components(d)

        missed = [k for k in SHAPES if k not in examples]
        for kind, texts in examples.items():
            for t in texts:
                if only("plain.c", "one\nkey = \"" + t + "\"\n") != ["plain.c:2: " + kind]:
                    missed.append(t[:8] + "...")
        arm("P1", not missed and not clean, "missed=%s clean=%s" % (missed or 0, clean or 0))

        token = examples["GitHub token"][0]
        arm("P2", only("new.txt", token) == ["new.txt:1: GitHub token"] and not only("out/log.txt", token),
            "new and ignored files")

        names = ["a/server.pem", "id_ed25519", ".env", "x/.npmrc", "store.p12"]
        missed = [n for n in names if only(n, "x\n") != [n + ": a key file"]]
        arm("P3", not missed and not only("keymap.c", "x\n"), "missed=%s" % (missed or 0))

        seen = {
            "directory": only("third_party/new/a.c", "x\n"),
            "copied file": only("tools/font.h", font + "changed\n"),
            "packages": only("other/package.json", "{}\n"),
            "action": only(".github/workflows/ci.yml", "  - uses: a/b@v2\n"),
            "image": only("Dockerfile", "FROM box:2\n"),
        }
        git(d, "update-index", "--cacheinfo", "160000,%s,third_party/lib" % ("2" * 40))
        seen["pin"] = components(d)
        missed = [k for k, v in seen.items() if len(v) != 1]
        arm("P4", not missed, "missed=%s" % (missed or 0))
    return ok


def main():
    if sys.argv[1:] == ["selftest"]:
        return 0 if selftest() else 1
    root = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
    bad = secrets(root) + components(root)
    for line in bad:
        print("[supply] " + line)
    print("[supply] P5 ok=%d files=%d shapes=%d reports=%d" % (not bad, len(files(root)), len(SHAPES), len(bad)))
    if any(": " in b and not b.startswith(LIST) for b in bad):
        print("[supply] a secret that was ever pushed is known: remove it here AND replace it where it was issued")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
