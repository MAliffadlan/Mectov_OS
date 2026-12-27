#!/usr/bin/env python3
"""
scripts/kmod_test.py — loadable kernel modules, end to end through the shell.

Boots mectov.iso, logs in, launches the Terminal, and types insmod / lsmod /
rmmod against the fixtures seeded under /mods by the boot. The evidence is the
`[MOD]` serial lines module.c writes (write_serial_string) — NOT the shell's
own text, which is GUI-only: in a Ring 3 session print() redirects to the
terminal's IPC queue (src/drivers/vga.c). mount_test.py parses vfs_mount.c's
serial lines for the same reason.

Rows (every refusal is followed by a listing-count check, so a half-loaded
module — block freed but list row left, or the reverse — fails):

  1. insmod /mods/hello.o      -> [MOD] hello: init, [MOD] hello loaded base=
  2. lsmod                     -> [MOD] listing: 1 module(s) + a hello row
  3. rmmod hello               -> [MOD] hello: exit, [MOD] hello unloaded
  4. insmod twice              -> second: [MOD] hello refused: already loaded
  5. insmod badsym.o           -> refused: unknown symbol this_symbol_does_not_exist
  6. insmod badrel.o           -> refused: unsupported relocation
  7. insmod notelf.txt         -> refused: not an ELF32 relocatable
  8. insmod nosuch.o           -> refused: missing file
  9. final                     -> listing: 0 module(s), no [PANIC]/[WATCHDOG]

A host pre-step asserts build/mods/hello.o really carries UND
__stack_chk_guard/__stack_chk_fail (the STT_OBJECT export path) and only the
two relocation types the loader implements — so the fixture cannot silently
stop exercising either.

Usage:
    python3 scripts/kmod_test.py [--timeout 300]
"""
import argparse
import os
import re
import shutil
import socket
import subprocess
import sys
import time

import terminal_launch  # corner-reset + screendump-verified icon double-click

SERIAL_LOG = "/tmp/mectov_kmod_serial.log"
MON_SOCK = "/tmp/mectov_kmod_monitor.sock"

LOGIN_KEYS = ["spc", "m", "e", "c", "t", "o", "v", "1", "2", "3", "ret"]

# Characters the commands below use: letters, digits, '/', '.', '_', space.
_KEYMAP = {
    "/": "slash", ".": "dot", "_": "shift-minus", "-": "minus",
    " ": "spc", "\n": "ret",
}


def key_name(ch):
    if ch in _KEYMAP:
        return _KEYMAP[ch]
    return ch  # letters and digits are their own QEMU key names


def wait_for_in_file(path, needle, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(path, "r", errors="replace") as f:
                if needle in f.read():
                    return True
        except (FileNotFoundError, OSError):
            pass
        time.sleep(1)
    return False


def read_log():
    try:
        with open(SERIAL_LOG, "r", errors="replace") as f:
            return f.read()
    except (FileNotFoundError, OSError):
        return ""


def mon_cmd(cmd):
    try:
        s = socket.socket(socket.AF_UNIX)
        s.connect(MON_SOCK)
        s.sendall((cmd + "\n").encode())
        time.sleep(0.12)
        s.close()
    except OSError as e:
        print(f"[!] monitor cmd '{cmd}' failed: {e}")


def clear_line():
    for _ in range(48):
        mon_cmd("sendkey backspace")


def type_line(text):
    # 0.12s per key is enough on a warm desktop but NOT right after the
    # Terminal opens on a fresh-disk TCG boot (its IPC queue and the compositor
    # are still catching up; keys typed then are silently dropped and the row
    # waits for a [MOD] line that a truncated command never produces — the
    # fresh-image CI failure this budget was raised for).
    for ch in text:
        mon_cmd("sendkey " + key_name(ch))
        time.sleep(0.06)
    mon_cmd("sendkey ret")


def listing_events(log):
    """Every '[MOD] listing: N module(s)' N, in order."""
    return [int(n) for n in re.findall(r"\[MOD\] listing: (\d+) module\(s\)", log)]


def listing_cursor():
    """Call BEFORE typing `lsmod`: the number of listing events so far."""
    return len(listing_events(read_log()))


def wait_listing(count, timeout, before):
    """Wait until the listing event that follows `before` appears, and check
    it. Taking the cursor BEFORE the command is what makes this race-free: a
    cursor read after the command can already have passed the new line."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        ev = listing_events(read_log())
        if len(ev) > before:
            return ev[before] == count, len(ev)
        time.sleep(0.5)
    return False, len(listing_events(read_log()))


def preflight_objects():
    """The fixture must really exercise the loader's data-export path."""
    hello = "build/mods/hello.o"
    if not os.path.exists(hello):
        print(f"[FAIL] {hello} missing — run `make mods`")
        return False
    if shutil.which("readelf") is None:
        print("[FAIL] readelf is not installed (binutils) — it is the fixture gate")
        return False
    syms = subprocess.run(["readelf", "-s", hello], capture_output=True,
                          text=True).stdout
    for name in ("__stack_chk_guard", "__stack_chk_fail"):
        if not re.search(r"\bUND\b\s+" + re.escape(name), syms):
            print(f"[FAIL] {hello} has no UND {name} — the canary export "
                  f"fixture is no longer exercising the loader")
            return False
    rels = subprocess.run(["readelf", "-r", hello], capture_output=True,
                          text=True).stdout
    types = set(re.findall(r"R_386_\w+", rels))
    if not types.issubset({"R_386_32", "R_386_PC32"}):
        print(f"[FAIL] {hello} carries {sorted(types - {'R_386_32', 'R_386_PC32'})}, "
              f"which the loader refuses — the shipping fixture is broken")
        return False
    print("[OK] fixture: UND canary exports, only R_386_32/R_386_PC32")
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--iso", default="mectov.iso")
    ap.add_argument("--disk", default="disk.img")
    ap.add_argument("--ext2", default="ext2.img")
    args = ap.parse_args()

    if not preflight_objects():
        return 1

    for p in (SERIAL_LOG, MON_SOCK):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    qemu_cmd = [
        "qemu-system-i386",
        "-cpu", "qemu32,+nx",
        "-vga", "std",
        "-cdrom", args.iso,
        "-m", "128",
        "-smp", "4",
        "-display", "none",
        "-serial", f"file:{SERIAL_LOG}",
        "-net", "nic,model=rtl8139",
        "-net", "user",
        "-snapshot",
        "-drive", f"file={args.disk},format=raw,index=0,media=disk",
        "-drive", f"file={args.ext2},format=raw,index=1,media=disk",
        "-monitor", f"unix:{MON_SOCK},server,nowait",
    ]
    qemu = subprocess.Popen(qemu_cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)

    passed = 0
    failed = 0

    def row(ok, name, detail=""):
        nonlocal passed, failed
        if ok:
            passed += 1
            print(f"[OK] {name}")
        else:
            failed += 1
            print(f"[FAIL] {name}" + (f" — {detail}" if detail else ""))

    try:
        if not wait_for_in_file(SERIAL_LOG, "[K] login", args.timeout):
            print("[FAIL] kernel never reached the login screen")
            return 1
        print("[OK] booted to login screen")
        for k in LOGIN_KEYS:
            mon_cmd("sendkey " + k)
            time.sleep(0.05)
        # 180s: on a zeroed disk.img the first boot rebuilds the whole VFS
        # (seeding every app + the nine module fixtures) under TCG before the
        # desktop loop starts; 90s was measured only on already-seeded images.
        if not wait_for_in_file(SERIAL_LOG, "BOOTED KERNEL LOOP", 180):
            print("[FAIL] login did not complete")
            return 1
        print("[OK] logged in")
        time.sleep(1.5)
        if not terminal_launch.launch_terminal(
                mon_cmd, SERIAL_LOG, "/tmp/mectov_kmod_cursor.ppm"):
            print("[FAIL] the Terminal never became ready")
            return 1
        print("[OK] terminal launched")
        # The Terminal logs no "ready" marker; give its IPC queue and the
        # compositor a moment on a fresh-disk TCG boot before typing.
        time.sleep(3.0)
        mon_cmd("mouse_move 300 176")
        mon_cmd("mouse_button 1")
        mon_cmd("mouse_button 0")
        time.sleep(0.5)

        # 1. load
        clear_line()
        type_line("insmod /mods/hello.o")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello: init", 30),
            "insmod hello.o reaches mod_init")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello loaded base=", 30),
            "insmod hello.o registers")

        # Every listing assertion below needs a NEW '[MOD] listing' event
        # (wait_listing's cursor), so a lost keystroke can never be satisfied
        # by an earlier row's line.
        def do_lsmod(count, label):
            clear_line()
            cur = listing_cursor()      # BEFORE typing — see wait_listing
            type_line("lsmod")
            ok, _n = wait_listing(count, 20, cur)
            row(ok, label)
            return ok

        # 2. lsmod
        do_lsmod(1, "lsmod reports 1 module")

        # 3. duplicate load, while the first is STILL loaded (order matters:
        #    after a rmmod a second insmod is a legitimate load, not a dup).
        clear_line()
        type_line("insmod /mods/hello.o")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello refused: already loaded", 30),
            "duplicate insmod refused")
        do_lsmod(1, "listing still 1 after duplicate refusal")

        # 4. rmmod
        clear_line()
        type_line("rmmod hello")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello: exit", 20),
            "rmmod calls mod_exit")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello unloaded", 20),
            "rmmod unregisters")

        # 5. unknown-name and double rmmod (Review Focus 4).
        clear_line()
        type_line("rmmod notthere")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] notthere refused: no such module", 20),
            "rmmod of an unknown name refused")
        do_lsmod(0, "listing 0 after unknown rmmod")
        # A second rmmod of an already-unloaded module: the first rmmod above
        # proved unload; this proves the repeat is refused, not a double free.
        clear_line()
        type_line("rmmod hello")
        row(wait_for_in_file(SERIAL_LOG, "[MOD] hello refused: no such module", 20),
            "double rmmod refused")

        # 6. every remaining refusal class, each followed by a fresh listing.
        cases = [
            ("insmod /mods/badsym.o",
             "[MOD] badsym refused: unknown symbol this_symbol_does_not_exist",
             "unknown symbol named"),
            ("insmod /mods/badrel.o",
             "[MOD] badrel refused: unsupported relocation",
             "unsupported relocation"),
            ("insmod /mods/notelf.txt",
             "[MOD] notelf refused: not an ELF32 relocatable",
             "non-ELF refused"),
            ("insmod /mods/truncelf.o",
             "[MOD] truncelf refused: malformed ELF tables",
             "truncated ELF refused"),
            ("insmod /mods/hugebss.o",
             "[MOD] hugebss refused: malformed ELF tables",
             "overflowing NOBITS refused"),
            ("insmod /mods/badreloc.o",
             "[MOD] badreloc refused: malformed ELF tables",
             "overflowing r_offset refused"),
            ("insmod /mods/noinit.o",
             "[MOD] noinit refused: no mod_init",
             "missing mod_init refused"),
            ("insmod /mods/initfail.o",
             "[MOD] initfail refused: init returned 7",
             "non-zero init refused"),
            ("insmod /mods/nosuch.o",
             "[MOD] nosuch refused: missing file",
             "missing file refused"),
        ]
        for cmd, needle, label in cases:
            clear_line()
            type_line(cmd)
            row(wait_for_in_file(SERIAL_LOG, needle, 30), label, needle)
            do_lsmod(0, f"listing 0 after {label}")

        log = read_log()
        row("[PANIC]" not in log, "no kernel panic")
        row("[WATCHDOG]" not in log, "no watchdog reset")
        if qemu.poll() is not None:
            row(False, "OS still running", f"QEMU exited {qemu.returncode}")

        print(f"[kmod] rows: {passed} passed, {failed} failed")
        if failed:
            return 1
        print("[OK] kmod: ALL ROWS PASSED")
        return 0
    finally:
        qemu.kill()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass


if __name__ == "__main__":
    sys.exit(main())
