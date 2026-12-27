#!/usr/bin/env python3
"""
scripts/fork_test.py — functional test for the fork/waitpid/signal process model.

Boots mectov.iso in QEMU, logs in, double-clicks the Terminal desktop icon
(which starts at a known position since the OS cursor begins at 400,300 and
mouse_move is relative), types `run /apps/forkdemo.mct`, and verifies from the
serial log that:

  1. a child task was forked            ("fork: child")
  2. the child exited with status 42    ("SYS_EXIT code=2A")
  3. the OS stayed alive afterwards

The QEMU configuration (CPU model / RAM / SMP count) is parameterizable for
CI's config matrix — fork + SMP scheduling is prime combo-only-bug territory.
Defaults match the historical single-config run.

Usage:
    python3 scripts/fork_test.py [--timeout 240] [--cpu qemu32,+nx]
                                 [--mem-mb 128] [--smp 4]
"""
import argparse
import os
import socket
import subprocess
import sys
import time

import terminal_launch  # corner-reset + screendump-verified icon double-click

SERIAL_LOG = "/tmp/mectov_fork_serial.log"
MON_SOCK = "/tmp/mectov_fork_monitor.sock"

# The Windows-style lock screen eats the first keypress to dismiss it, so a
# leading space is sent before the password keys.
LOGIN_KEYS = ["spc", "m", "e", "c", "t", "o", "v", "1", "2", "3", "ret"]
# `run /apps/forkdemo.mct` + Enter, as scancode names understood by sendkey
RUN_KEYS = ["r", "u", "n", "spc", "slash", "a", "p", "p", "s",
            "slash", "f", "o", "r", "k", "d", "e", "m", "o", "dot", "m", "c", "t", "ret"]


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

def count_in_log(needle):
    return read_log().count(needle)

def dump_serial_context(reason):
    """On failure, print the lines that separate the failure shapes: the loader
    never starting (keystrokes lost), the app starting and dying (SYS_EXIT /
    OOM), the fork landing but the child never exiting, and scheduler
    diagnostics. Without this the CI log is just "[FAIL] fork() never
    happened" and every shape costs another blind CI cycle."""
    log = read_log()
    keep = [ln for ln in log.splitlines()
            if any(n in ln for n in ("fork", "[LOADER]", "SYS_EXIT", "[TASK]",
                                     "[WATCH]", "[PANIC]", "WATCHDOG", "OOM",
                                     "no memory", "kmalloc failed"))]
    starts = log.count("[LOADER] start")
    exits = log.count("SYS_EXIT code=")
    forked = log.count("fork: child")
    print(f"[diagnose] {reason}")
    print(f"[diagnose] app starts: {starts} ('[LOADER] start'), "
          f"SYS_EXIT lines: {exits}, 'fork: child' lines: {forked}, "
          f"panics: {log.count('[PANIC]')}")
    print(f"--- serial context ({len(keep)} lines, {len(log.splitlines())} total) ---")
    for line in keep[-40:]:
        print(line[:200])
    tail = log.splitlines()[-15:]
    print(f"--- serial tail ({len(tail)} lines) ---")
    for line in tail:
        print(line[:200])


def mon_cmd(cmd):
    try:
        s = socket.socket(socket.AF_UNIX)
        s.connect(MON_SOCK)
        s.sendall((cmd + "\n").encode())
        time.sleep(0.15)
        s.close()
    except OSError as e:
        print(f"[!] monitor cmd '{cmd}' failed: {e}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--iso", default="mectov.iso")
    ap.add_argument("--disk", default="disk.img")
    ap.add_argument("--ext2", default="ext2.img")
    ap.add_argument("--cpu", default="qemu32,+nx",
                    help="QEMU -cpu model (config matrix: qemu32 / Nehalem)")
    ap.add_argument("--mem-mb", type=int, default=128,
                    help="guest RAM in MB (config matrix: 64 / 256)")
    ap.add_argument("--smp", type=int, default=4,
                    help="guest CPU count (config matrix: 1 / 2 / 4)")
    ap.add_argument("--kvm", action="store_true",
                    help="run with -enable-kvm (real timing, mandatory SMP "
                         "regression: the keyboard single-consumer race only "
                         "reproduces under KVM 4-core, not TCG)")
    args = ap.parse_args()

    for p in (SERIAL_LOG, MON_SOCK):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    qemu_cmd = [
        "qemu-system-i386",
        "-cpu", args.cpu,
        "-vga", "std",
        "-cdrom", args.iso,
        "-m", str(args.mem_mb),
        "-smp", str(args.smp),
        "-display", "none",
        "-serial", f"file:{SERIAL_LOG}",
        "-net", "none",
        "-drive", f"file={args.disk},format=raw,index=0,media=disk",
        "-drive", f"file={args.ext2},format=raw,index=1,media=disk",
        "-monitor", f"unix:{MON_SOCK},server,nowait",
    ]
    if args.kvm:
        qemu_cmd.insert(1, "-enable-kvm")
    qemu = subprocess.Popen(qemu_cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    try:
        if not wait_for_in_file(SERIAL_LOG, "[K] login", args.timeout):
            print("[FAIL] kernel never reached login screen")
            # Diagnostics: dump the serial tail so a QEMU startup failure
            # (e.g. KVM unavailable) vs. a mid-boot hang is distinguishable.
            try:
                with open(SERIAL_LOG, "r", errors="replace") as f:
                    tail = f.read().splitlines()[-25:]
                print(f"--- serial log tail ({len(tail)} lines) ---")
                for line in tail:
                    print(line[:130])
            except OSError:
                print("(serial log missing or empty — QEMU likely failed to start)")
            return 1
        print("[OK] booted to login screen")

        for k in LOGIN_KEYS:
            mon_cmd("sendkey " + k)
            time.sleep(0.15)

        if not wait_for_in_file(SERIAL_LOG, "BOOTED KERNEL LOOP", 90):
            print("[FAIL] login did not complete")
            return 1
        print("[OK] logged in, desktop running")

        # Let the desktop finish its first frame so icons are initialised and
        # the main loop is stable, then double-click the Terminal desktop icon
        # (corner-reset + screendump-verified cursor + click burst; see
        # scripts/terminal_launch.py).
        time.sleep(1.5)
        if not terminal_launch.launch_terminal(
                mon_cmd, SERIAL_LOG, "/tmp/mectov_fork_cursor.ppm"):
            print("[FAIL] the Terminal never became ready — see the [launch] report above")
            return 1
        print("[OK] terminal launched")
        # Wait for the terminal's IPC queue (keyboard routing is live only then),
        # like a real user would wait for the window to appear.
        if not wait_for_in_file(SERIAL_LOG, "ipc_create key=0x0000DEAD", 30):
            print("[FAIL] terminal never became ready")
            return 1
        time.sleep(1.0)

        # Click inside the terminal window (60,40,600x400 -> center ~(360,240))
        # so keyboard focus lands on it, like a real user would.
        mon_cmd("mouse_move 300 176")
        time.sleep(0.1)
        mon_cmd("mouse_button 1"); time.sleep(0.1); mon_cmd("mouse_button 0")
        time.sleep(0.5)

        ok_run = False
        for _ in range(3):
            # Clear any half-typed garbage first, then type fresh.
            for _ in range(24):
                mon_cmd("sendkey backspace")
            for k in RUN_KEYS:
                mon_cmd("sendkey " + k)
                time.sleep(0.12)
            mon_cmd("sendkey ret")
            if wait_for_in_file(SERIAL_LOG, "fork: child", 25):
                ok_run = True
                break
            time.sleep(1.0)
        if not ok_run:
            # The dump below carries the discriminator issue #5 needs: app
            # starts (0 means the typed command never ran — keystrokes lost),
            # then SYS_EXIT lines (app died on the way in) vs a live app that
            # simply never forked (scheduler not picking the child).
            print("[FAIL] fork() never happened")
            dump_serial_context("fork_test run phase")
            return 1
        print("[OK] fork() created a child task")

        if not wait_for_in_file(SERIAL_LOG, "SYS_EXIT code=0x0000002A", 30):
            print("[FAIL] child did not exit with status 42")
            dump_serial_context("child exit phase")
            return 1
        print("[OK] child exited with status 42 (0x2A)")

        # waitpid should have reaped it; let the desktop spin to catch crashes
        time.sleep(5)
        if qemu.poll() is not None:
            print(f"[FAIL] QEMU exited early with code {qemu.returncode}")
            return 1
        print("[OK] OS stayed alive after fork/waitpid/signal")
        return 0
    finally:
        qemu.kill()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass


if __name__ == "__main__":
    sys.exit(main())
