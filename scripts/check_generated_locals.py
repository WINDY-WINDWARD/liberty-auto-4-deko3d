#!/usr/bin/env python3
"""Sanity check for the non_argument_as_local generated code.

Every generated function that reads a non-argument register (r0, r2, r11, r12,
f0) before writing it must keep that register in ctx (share_registers); if it
uses a local it reads zero instead of the caller's value. This scans the
generated gta4_recomp.*.cpp files and exits non-zero if such a function is found.

Usage: check_generated_locals.py <generated dir>
"""
import glob
import os
import re
import sys

NONARG = ("r0", "r2", "r11", "r12", "f0")
TOK = re.compile(r"(?<![.\w])(" + "|".join(NONARG) + r")\b")
FN = re.compile(r"^DEFINE_REX_FUNC\((sub_[0-9A-F]+)\)")
CALL = re.compile(r"(?<![\w.>])(?:__imp__)?[A-Za-z_]\w*\(ctx, base\)|REX_CALL_INDIRECT_FUNC\s*\(|ppc_trap\(ctx, base,")


def check_function(name, lines):
    """Return the first register read before a local write, or None."""
    written = set()
    for line in lines:
        s = line.strip()
        if not s or s.startswith("//"):
            continue
        if re.match(r"^(?:PPCRegister|PPCXERRegister|PPCCRRegister|PPCVRegister|PPCContext|uint|int|static )", s):
            continue
        if s.startswith("REX_FUNC_PROLOGUE") or s.startswith("return;"):
            continue
        code = s.split("//")[0]
        if not code.strip():
            continue
        # Process statements in order, not treating a call as a local write.
        parts = CALL.split(code)
        for pi, part in enumerate(parts):
            if pi:
                # A call does not define a local non-argument register.
                continue
            for stmt in part.split(";"):
                st = stmt.strip().lstrip("{").strip()
                if not st:
                    continue
                m = re.match(r"^(" + "|".join(NONARG) + r")(?:\.\w+)?\s*(=|\+=|-=|\^=|\|=|&=|<<=|>>=|\+\+|--)", st)
                lhs = m.group(1) if m else None
                op = m.group(2) if m else None
                if lhs:
                    rhs = st[m.end(1):]
                    if op != "=":
                        if lhs not in written:
                            return lhs
                    for t in TOK.finditer(rhs):
                        if t.group(1) not in written:
                            return t.group(1)
                    written.add(lhs)
                else:
                    for t in TOK.finditer(st):
                        if t.group(1) not in written:
                            return t.group(1)
    return None


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    bad = []
    seen = 0
    for path in sorted(glob.glob(os.path.join(sys.argv[1], "gta4_recomp.*.cpp"))):
        cur = None
        body = []
        with open(path, encoding="utf-8", errors="ignore") as f:
            for line in f:
                m = FN.match(line)
                if m:
                    cur = m.group(1)
                    body = []
                    continue
                if cur is not None:
                    if line.startswith("}"):
                        seen += 1
                        reg = check_function(cur, body)
                        if reg:
                            bad.append((cur, reg))
                        cur = None
                    else:
                        body.append(line)
    if bad:
        print("check_generated_locals: %d function(s) read a non-argument local before writing it:" % len(bad))
        for name, reg in bad[:40]:
            print("  %s %s" % (name, reg))
        return 1
    print("check_generated_locals: %d functions checked, no local non-argument read before write" % seen)
    return 0


if __name__ == "__main__":
    sys.exit(main())
