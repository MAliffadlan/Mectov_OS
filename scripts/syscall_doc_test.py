#!/usr/bin/env python3
"""Gate: the generated syscall table must match syscall.h.

Delegates the rendering to gen_syscall_doc.py so there is exactly one
implementation of the format. Exits nonzero and prints a diff when the
committed doc is stale.
"""
import difflib
import io
import os
import sys
import contextlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gen_syscall_doc as gen


def main():
    doc = open(gen.DOC, encoding="utf-8").read()
    if gen.BEGIN not in doc or gen.END not in doc:
        print(f"[FAIL] markers missing in {gen.DOC}")
        return 1
    head, rest = doc.split(gen.BEGIN, 1)
    committed, tail = rest.split(gen.END, 1)
    expected = gen.table().split(gen.BEGIN, 1)[1].split(gen.END, 1)[0]
    if committed == expected:
        print(f"[OK] syscall table current ({len(gen.parse_defs())} syscalls)")
        return 0
    print("[FAIL] syscall table is stale — run: python3 scripts/gen_syscall_doc.py")
    diff = difflib.unified_diff(
        committed.splitlines(), expected.splitlines(),
        "docs/architecture/syscalls.md", "syscall.h", lineterm="", n=2)
    print("\n".join(list(diff)[:80]))
    return 1


if __name__ == "__main__":
    sys.exit(main())
