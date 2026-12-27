#!/usr/bin/env python3
"""Generate the syscall reference table in docs/architecture/syscalls.md.

The single source of truth is `src/include/syscall.h`: every `SYS_*` there
must carry a number and a trailing `//` line describing its register
arguments and return value. The implementation file is derived from the
`case SYS_*:` sites in `src/sys/syscall*.c`.

Generated output lives between the BEGIN/END markers in the doc. Prose stays
hand-written outside them. `scripts/syscall_doc_test.py` regenerates and
diffs, so a syscall added without re-running this fails `make check`.
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADER = os.path.join(ROOT, "src", "include", "syscall.h")
DOC = os.path.join(ROOT, "docs", "architecture", "syscalls.md")
BEGIN = "<!-- BEGIN GENERATED: syscall table (scripts/gen_syscall_doc.py) -->"
END = "<!-- END GENERATED -->"

# Dispatch group in syscall.c: bare `case SYS_X:` that just forwards to a
# sub-handler. The real implementation is the file with `case SYS_X: {`.
def parse_defs():
    src = open(HEADER, encoding="utf-8").read()
    rows = []
    for m in re.finditer(r"^#define\s+(SYS_\w+)\s+(\d+)\s*//(.*)$", src, re.M):
        name, num, desc = m.group(1), int(m.group(2)), m.group(3).strip()
        if not desc:
            sys.exit(f"{name} has no // description in syscall.h")
        rows.append((num, name, desc))
    nums = [r[0] for r in rows]
    if len(nums) != len(set(nums)):
        sys.exit("duplicate syscall numbers in syscall.h")
    if sorted(nums) != list(range(1, len(nums) + 1)):
        sys.exit(f"syscall numbers are not contiguous 1..{len(nums)}")
    return sorted(rows)


def parse_impls():
    """SYS_* -> implementation file, preferring a real block over the
    forwarding group in syscall.c."""
    block, bare = {}, {}
    for path in sorted(glob.glob(os.path.join(ROOT, "src", "sys", "syscall*.c"))):
        fname = os.path.basename(path)
        src = open(path, encoding="utf-8").read()
        for m in re.finditer(r"case\s+(SYS_\w+)\s*:\s*(\{?)", src):
            name, brace = m.group(1), m.group(2)
            if brace:
                block.setdefault(name, fname)
            else:
                bare.setdefault(name, fname)
    impl = dict(bare)
    impl.update(block)
    return impl


def cell(text):
    # A `|` in an argument list would split the table cell. None of the
    # descriptions is a regex, so escaping is safe and readable.
    return text.replace("|", "\\|").strip()


def table():
    impl = parse_impls()
    out = [
        BEGIN,
        "",
        f"{len(parse_defs())} syscalls, generated from `src/include/syscall.h`.",
        "The **Implementation** column is derived from the `case SYS_*:` sites in",
        "`src/sys/syscall*.c`; an empty cell means the handler lives in a file this",
        "script could not attribute.",
        "",
        "| ID | Syscall | Implementation | Arguments -> return |",
        "|---|---|---|---|",
    ]
    for num, name, desc in parse_defs():
        out.append(f"| {num} | `{name}` | `{impl.get(name, '?')}` | {cell(desc)} |")
    out += ["", END]
    return "\n".join(out)


def main():
    doc = open(DOC, encoding="utf-8").read()
    if BEGIN not in doc or END not in doc:
        sys.exit(f"markers missing in {DOC}")
    head, rest = doc.split(BEGIN, 1)
    _, tail = rest.split(END, 1)
    open(DOC, "w", encoding="utf-8").write(head + table() + tail)
    print(f"wrote {len(parse_defs())} syscalls into {os.path.relpath(DOC, ROOT)}")


if __name__ == "__main__":
    main()
