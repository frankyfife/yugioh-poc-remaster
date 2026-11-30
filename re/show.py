"""Prints decompiled functions from an ExportAll dump.

    python show.py <game> <addr> [<addr> ...]      decompiled C
    python show.py <game> --callees <addr>         functions it calls (with sizes)
    python show.py <game> --callers <addr>         functions calling it
    python show.py <game> --grep <regex>           functions (in .text) matching
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TEXT_END = 0x5DA000


def load(game):
    src = open(os.path.join(HERE, "out", game, "decomp.c"), encoding="utf-8").read()
    funcs = {}
    for m in re.finditer(r"(?ms)^// ==== FUNC (\w+) (\S+) size=(\d+)\n(.*?)(?=^// ==== FUNC |\Z)", src):
        funcs[m.group(1)] = (m.group(2), int(m.group(3)), m.group(4))
    return funcs


def norm(a):
    return a.lower().replace("0x", "").replace("fun_", "").zfill(8)


def containing(funcs, a):
    """Entry of the function containing address `a` (nearest start below)."""
    a = norm(a)
    if a in funcs:
        return a
    starts = [k for k in funcs if k <= a]
    return max(starts) if starts else a


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    game, args = sys.argv[1], sys.argv[2:]
    funcs = load(game)
    if args[0] == "--callees":
        body = funcs[norm(args[1])][2]
        for c in sorted(set(re.findall(r"FUN_([0-9a-f]{8})", body))):
            if c in funcs:
                print(c, funcs[c][1], body.count("FUN_" + c))
    elif args[0] == "--callers":
        t = "FUN_" + containing(funcs, args[1])
        for a, (n, s, b) in sorted(funcs.items()):
            if t in b and n != t:
                print(a, s, b.count(t))
    elif args[0] == "--grep":
        rx = re.compile(args[1])
        for a, (n, s, b) in sorted(funcs.items()):
            if int(a, 16) < TEXT_END and rx.search(b):
                print(a, s)
    else:
        for a in args:
            n, s, b = funcs[containing(funcs, a)]
            print(f"// {a} {n} size={s}")
            print(b)


if __name__ == "__main__":
    main()
