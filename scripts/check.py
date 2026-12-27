#!/usr/bin/env python3
"""make check: run the full Mectov CI test battery locally.

Mirrors .github/workflows/build-boot-test.yml step-for-step (same suites,
same order, same --timeout values, same fresh disk images), so a green
`make check` locally is the same signal as a green CI run — without the
23-minute GitHub round trip.

Usage:
    python3 scripts/check.py              run every suite (CI parity)
    python3 scripts/check.py --quick      fast, high-signal subset
    python3 scripts/check.py --only boot  run one suite
    python3 scripts/check.py --list       print the suite manifest
    python3 scripts/check.py --keep-images   don't recreate disk/ext2/fat32
    python3 scripts/check.py --kvm           also run the fork/fputest KVM
                                             regressions (default: off — some
                                             hosts' KVM cannot run the qemu32
                                             machine even with /dev/kvm
                                             present; CI runs them)

Each suite's full output lands in .check/<name>.log; a concise table and a
summary are printed at the end (also saved to .check/summary.txt). Exit
code is 0 only when every suite passed.
"""
import argparse
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG_DIR = os.path.join(ROOT, ".check")
ISO = os.path.join(ROOT, "mectov.iso")

# (name, test script, CI --timeout in seconds). Order matters: it mirrors
# the CI workflow, and several suites share the workspace disk.img, so the
# sequence is part of the contract.
SUITES = [
    ("ptr_trunc",        "ptr_trunc_audit.py",         30),
    # The syscall ABI had a 16-of-132 table in docs/architecture/syscalls.md
    # while the numbering lived only in syscall.h. The table is now generated;
    # this gate fails when a new syscall is added without regenerating it, so
    # the doc cannot drift from the header again.
    ("syscall_doc",      "syscall_doc_test.py",          30),
    ("boot",             "boot_test.py",              240),
    # Loadable kernel modules (v38.175): insmod/lsmod/rmmod through the shell,
    # plus every refusal class a user-writable /mods makes reachable. The gate
    # parses [MOD] serial lines, not shell text (print() is GUI-only).
    ("kmod",             "kmod_test.py",              300),
    # Audit H6: a crafted native node table with a parent cycle made the
    # ancestor walk spin forever at boot. This suite patches a COPY of
    # disk.img (home<->user) and requires the normal boot/login path to
    # survive; the pre-fix binary hangs before the login screen.
    ("vfs_cycle",        "vfs_cycle_test.py",         240),
    ("login",            "login_redesign_test.py",    300),
    ("lock",             "lock_test.py",              480),
    ("autolock",         "autolock_test.py",          480),
    ("hardening",        "hardening_test.py",         480),
    ("fbmap",            "fbmap_test.py",             480),
    ("taskbar_hover",    "taskbar_hover_test.py",     300),
    ("startmenu_search", "startmenu_search_test.py",  300),
    ("explorer",         "explorer_test.py",           300),
    ("paint",            "paint_test.py",             300),
    ("icons",            "icon_render_test.py",        300),
    ("font",             "font_render_test.py",        300),
    ("tmpfs",            "tmpfs_test.py",              300),
    ("browser",          "browser_test.py",            300),
    ("browser_web",      "browser_web_test.py",        300),
    # HTTPS in the Mini Browser (v38.163). The positive handshake path is
    # covered by tls_host below, so this one is about the WIRING and the
    # refusal: the server sees a real ClientHello, and the browser must reject
    # the untrusted chain and render nothing, while the plain-HTTP control pages
    # still frame both Content-Length and chunked replies correctly.
    ("browser_https",    "browser_https_test.py",     300),
    ("fork",             "fork_test.py",              240),
    ("procfs",           "procfs_test.py",            240),
    ("jobcontrol",       "jobcontrol_test.py",        240),
    # Audit H9: a UID-1000 child must not be able to join the foreground
    # process group (the SYS_FB_MAP authorization key) or map the scanout.
    # apps/bgread.mct performs both attempts and also keeps the SIGTTIN
    # control, so a refusal that broke background-group semantics fails too.
    ("setpgid",          "setpgid_test.py",           240),
    ("fputest",          "fputest.py",                240),
    ("nxtest",           "nxtest.py",                 240),
    # The feature-probe path: NX really active, and the SMEP state definite and
    # consistent with what CPUID reports. SMEP itself cannot be exercised under
    # QEMU's i386 models (none advertise it), so this gates the probe, not the
    # bit. Cheap: no login, no app launch — it reads the paging banner.
    ("cpuid",            "cpuid_test.py",             180),
    # KVM regressions (opt-in via --kvm): CI runs them when /dev/kvm exists,
    # but a local /dev/kvm is not enough — some hosts' KVM cannot run the
    # qemu32 machine and the guest stalls for the full timeout (this box
    # does). Default off; fork-kvm is the mandatory SMP keyboard regression.
    ("fork_kvm",         "fork_test.py",              240, ["--kvm"], "kvm"),
    ("fputest_kvm",      "fputest.py",                240, ["--kvm"], "kvm"),
    ("fat32",            "fat32_test.py",             240),
    ("mount",            "mount_test.py",             240),
    ("ahci",             "ahci_test.py",              360),
    ("usb",              "usb_test.py",               360),
    # The CMOS RTC (v38.165) is TWO gates, because its two defects need two
    # different kinds of evidence. The guest one proves the 0x70/0x71 index/
    # value pair is serialized: four threads calling SYS_GET_TIME on four cores
    # produced 32k-37k torn stamps per 48k samples before the lock (an hour of
    # 40, a month of 26, a year of 1530) and zero after. The host one proves
    # the decode rules and the update-straddle retry deterministically, with no
    # QEMU at all: it compiles the shipped driver against a fake CMOS chip that
    # can present binary mode, 12-hour mode and an update landing mid-burst.
    ("rtc",              "rtc_test.py",               300),
    ("rtc_decode",       "rtc_decode_test.py",         60),
    # The PC-speaker tone (SYS_PLAY_SOUND) is also TWO gates. The guest one
    # (spk) proves the syscall WIRING: it used to be a branch that set eax=0
    # and nothing else, so only a Ring 3 caller can tell that the arguments
    # now reach the driver and its verdict comes back. The host one
    # (spk_deadline) proves what Ring 3 cannot see — that the frequency really
    # reaches the PIT, and that the non-blocking note ends at its deadline
    # across the 32-bit ms wrap, which needs the clock moved by hand. It also
    # reproduces an IRQ between a replacement pitch and its deadline, and
    # checks that legacy blocking notes cancel the previous deadline.
    ("spk",              "spk_test.py",               300),
    ("spk_deadline",     "spk_deadline_test.py",       60),
    # ioquake3 engine-core port (v38.99). Needs the MECTOV_Q3=1 ISO variant,
    # so it never runs in the default battery — invoke via `make check-q3`
    # (or --only q3 after building that ISO); CI has a dedicated job.
    ("q3",               "q3_test.py",                300, [], "q3"),
    # TinyGL software-GL gears window (v38.102, Q3 phase 2). Same MECTOV_Q3=1
    # ISO requirement as q3 — the renderer compiles only in that variant.
    ("q3gl",             "q3gl_test.py",              420, [], "q3"),
    # ioquake3 CLIENT loop + TinyGL + WM input (v38.103, Q3 phase 3). Same
    # MECTOV_Q3=1 ISO: the client layer (CL_Init/CL_Frame) renders the arena
    # into a WM window and takes keyboard + captured mouse input.
    ("q3play",           "q3play_test.py",            480, [], "q3"),
    # Official id Software QVM (v38.105, Q3 phase 5): real Quake III Arena
    # game bytecode — built from third_party/q3a by id's own lcc + q3asm —
    # executed by id's own QVM interpreter. Same MECTOV_Q3=1 ISO.
    ("q3vm",             "q3vm_test.py",              480, [], "q3"),
    # The module's own level, drawn (v38.108, Q3 phase 8): the same official
    # qagame bytecode in id's own QVM, but with the .bsp the module is standing
    # in rendered through TinyGL — its textures decoded from the game data on
    # the volume — and the window's input fed back in as the usercmd id's Pmove
    # consumes. Same MECTOV_Q3=1 ISO.
    ("q3arena",          "q3arena_test.py",           600, [], "q3"),
    # The map's own visibility data, culling (v38.112, Q3 phase 10):
    # build_test_bsp.py writes a SECOND map beside the arena (mectovvis.bsp)
    # whose tree has two leaves and whose visibility lump says the spawn's
    # cluster sees only its own half, so the suite can watch the marked count
    # change as the player walks across the split. Same MECTOV_Q3=1 ISO.
    ("q3vis",            "q3vis_test.py",             600, [], "q3"),
    # The retail-map path (v38.111, Q3 phase 9): a SYNTHETIC pak0 built by
    # build_q3pak.py is staged through the real q3a_data.py (shader scripts
    # decide which images exist — the JPEG a definition names is staged, the
    # .tga it never references is not), seeded onto a fresh volume, and the
    # suite runs `q3arena mectovtest` on it. Same MECTOV_Q3=1 ISO.
    ("q3retail",         "q3retail_test.py",          600, [], "q3"),
    # q3dm1 — the RETAIL map from the demo's pak0 (v38.132). Every other Q3
    # suite plays a GENERATED fixture, which is exactly why a failure that ate
    # 1927 of 1930 visible faces and froze every counter went unnoticed. This
    # one pins nothing and lets the demo walk: it asserts the map renders, the
    # camera moves, the view changes, and the walk steers off a wall instead of
    # pressing into one. Skips itself when q3dm1 is not staged, since pak0 is
    # id's data and is not in the repo. `make check-q3cull` to run it.
    ("q3cull",           "q3cull_test.py",            600, [], "q3"),
    # Exclusive fullscreen present + a pinned camera pose (v38.119, Q3 phase
    # 11): `q3arena <map> fullscreen @x,y,z,yaw[,pitch]` on the generated
    # arena. The present path is invisible to the renderer's own histogram, so
    # this suite reads a QEMU screendump to prove the desktop is gone while
    # fullscreen owns the screen, and takes the same dump again after ESC to
    # prove the window came back — then asserts the pin is exact, because a
    # camera that is "pinned" but still moves would invalidate every
    # measurement taken with it. Same MECTOV_Q3=1 ISO.
    ("q3heavy",          "q3heavy_test.py",           600, [], "q3"),
    # Jump + fire through id's own playerState (v38.122): the driver now fills
    # cmd.upmove and cmd.buttons, and scheduled `jump=n fire=n` actions make
    # the assertions host-speed independent. The suite reads the `play` line —
    # weapon/ammo/health/ground straight out of the module's ps — and asserts
    # velocity.z>100 with ground=ENTITYNUM_NONE (PM_CheckJump fired), a
    # landing, and ammo_mg below the spawn 100 (PM_Weapon's fire chain).
    ("q3jump",           "q3jump_test.py",            600, [], "q3"),
    # The weapon view model (v38.124, Q3 phase 13): the first-person gun is
    # id's own .md3 geometry — body, barrel and muzzle flash, textured with the
    # images the surfaces name through the tag chain the model carries. The
    # demo pak0 that ships the real machinegun is not redistributable, so this
    # suite builds a synthetic model in id's format (build_q3pak.py), stages it
    # through the REAL q3a_data.py --with-viewmodel, and asserts the loader's
    # parsed geometry, the triangles the draw pass submitted, the texture size
    # and the muzzle the tags produce. Same MECTOV_Q3=1 ISO.
    ("q3viewmodel",      "q3viewmodel_test.py",        600, [], "q3"),
    # id's own status bar (v38.127, Q3 phase 14): ammo/health/armor fields and
    # the FFA score boxes, composited into the frame out of the game's own
    # gfx/2d + icons pictures and the module's own playerState. The suite's
    # synthetic picture set encodes each digit in a colour, so the numbers can
    # be read back off a screendump; a second boot with `nohud` shows the bar is
    # what put them there and that the frame histogram never saw it. Same
    # MECTOV_Q3=1 ISO.
    ("q3hud",            "q3hud_test.py",              600, [], "q3"),
    # id's own sky (v38.128, Q3 phase 23): the level's `surfaceparm sky`
    # surfaces are clipped into the six sides of a camera-centred box that the
    # shader's own layers fill at `skyparms`' height, animating on the game
    # clock through their `tcMod scroll`/`scale`. The suite's fixture is a
    # second generated map whose CEILING is a cloud-layer sky (an opaque base
    # plus an ADDITIVE layer), so a screendump's sky band can be compared
    # against its world band: with the camera pinned the world band must be
    # identical between two dumps minutes apart while the sky band changes, and
    # a second boot with `nosky` is the control where neither does. Same
    # MECTOV_Q3=1 ISO.
    ("q3sky",           "q3sky_test.py",              600, [], "q3"),
    # v38.142: the sound bridge is gone (game runs silent) — q3snd_test.py
    # retired with it.
    # VirtIO-GPU (v38.115): the kernel's first MODERN virtio-pci driver — the
    # device has no legacy interface, so the suite asserts the capability walk,
    # the 64-bit feature negotiation and the control queue, then the 2D data
    # path byte for byte through a screendump of THE DEVICE's own scanout, and
    # finally that `gpustat` reads the same live state. Needs a GPU device on its
    # own QEMU command line (which the suite builds), so like the q3 rows it only
    # runs when asked for by name: `make check-virtiogpu`.
    ("virtiogpu",        "virtiogpu_test.py",         360, [], "gpu"),
    ("virtio",           "virtio_test.py",            360),
    ("socktest",         "socktest.py",               300),
    # ICMP under a raw-frame injector (audit C6): a UDP-tunnel netdev replaces
    # slirp so the test can inject malformed/off-gateway echoes slirp cannot
    # produce. No login needed — the DHCP static fallback readies the stack.
    ("icmp",             "icmp_test.py",              240),
    ("poweroff",         "poweroff_test.py",          240),
    ("pollselect",       "pollselect_test.py",        240),
    ("fuzz",             "fuzz_test.py",              300),
    ("iocache",          "iocache_test.py",           300),
    ("app_smoke",        "app_smoke_test.py",         360),
    ("doom",             "doom_test.py",              480),
    ("mmapfile",         "mmapfile_test.py",          240),
    ("syncfile",         "syncfile_test.py",           300),
    ("rusthello",        "rusthello_test.py",         240),
    ("lseekfile",        "lseekfile_test.py",         240),
    ("panic",            "panic_test.py",             240),
    ("canary",           "canary_test.py",            240),
    ("watchdog",         "watchdog_test.py",          240),
    ("watchdog_bsp",     "watchdog_bsp_test.py",      240),
    ("tlb_sd",           "tlb_sd_test.py",            240),
    ("perm",             "perm_test.py",              360),
    ("thread",           "thread_test.py",            360),
    # cond (v38.160): runs on the default 4 vCPUs here and in CI (the MCTOV_SMP=1
    # pin is gone now that audit F0 is closed). The harness' --repeat runs N demo
    # rounds per boot for stress, any failed round fails, and a "[WATCH]
    # parked-frame" line (a task resumed into dead code) fails the suite outright.
    # Deep verification is local: cond_test.py --repeat 60 (90 rounds green on
    # this tree vs. 5 stalls in ~100 pre-fix rounds — see the v38.160 README row).
    ("cond",             "cond_test.py",              480),
    ("rlimit",           "rlimit_test.py",            360),
    ("ulimit",           "ulimit_test.py",            360),
    # v38.166: `wc` used to count only the first 2047 bytes (vfs_read_file
    # clamps to max_size) while printing a clean-looking row, and held a
    # stack-use-after-scope pointer to its read buffer. The suite checks a
    # small file, a 55169-byte file, and the missing-file path.
    ("wc",               "wc_test.py",                360),
    ("bigread",          "bigread_test.py",           420),
    ("aslr",             "aslr_test.py",              300),
    # TLS 1.3 engine (v38.162): boots, opens the Terminal and runs
    # `run /apps/tlsselftest.mct`, which needs no network at all — every input
    # is a committed fixture, and the suite asserts the guest's own tally
    # ("checks N, failures 0") rather than just an exit status. Offline on
    # purpose: the interesting failure in a TLS stack is "accepted the wrong
    # thing", and that cannot be tested against a live server that changes
    # under you.
    ("tls",              "tls_selftest.py",            360),
    # Host-side integration for the same engine (v38.163). No guest and no ISO:
    # it compiles the shipped engine for the host and drives a real TLS 1.3
    # server behind a throwaway trust anchor, then compares every secret the
    # engine derived against the server's own keylog. It is the only suite that
    # can see a wrong key schedule -- a broken handshake still LOOKS fine from
    # the outside right up to the moment the peer refuses to decrypt -- and it
    # runs in seconds. Needs gcc -m32 and python3-cryptography, exactly as
    # scripts/tls_selftest_host.sh does.
    ("tls_host",         "tls_handshake_test.py",      120),
]

# Fast, high-signal subset for local iteration (~6-8 min TCG).
# cpuid is in here because it is the cheapest suite in the battery (no login,
# no app launch — it reads the paging banner) and it gates the feature-probe
# path that nxtest's NX half depends on. nxtest itself stays out of the fast
# tier: it needs the Terminal, so it costs minutes rather than seconds.
QUICK = {"boot", "fork", "procfs", "jobcontrol", "fputest", "fuzz", "syscall_doc",
         "iocache", "app_smoke", "doom", "thread", "cond", "usb", "cpuid", "icmp",
         "rtc", "rtc_decode", "spk_deadline", "canary"}

# debugfs is not needed to build the images, but scripts/doom_test.py's seed
# pre-flight requires it (v38.161, audit F6) — list it here so a host without
# e2fsprogs fails the preflight instead of losing the check that names the
# suite's own #1 confounder.
TOOLS = ["qemu-system-i386", "mkfs.fat", "mkfs.ext2", "mcopy", "mmd", "debugfs"]


def suite_entries(args):
    """Expand the manifest into (name, script, timeout, extra, need) rows."""
    want = QUICK if args.quick else None
    out = []
    for row in SUITES:
        name, script, timeout = row[0], row[1], row[2]
        extra, need = (row[3], row[4]) if len(row) > 3 else ([], "")
        if want is not None and name not in want:
            continue
        if args.only and name not in args.only:
            continue
        if need == "kvm" and not args.kvm:
            continue  # KVM regressions are opt-in (host KVM may stall)
        if need == "kvm" and not kvm_available():
            print("[check] --kvm requested but /dev/kvm is unavailable "
                  "— skipping %s" % name)
            continue
        if need in ("q3", "gpu") and not (args.only and name in args.only):
            continue  # needs a dedicated ISO variant / QEMU device (see Makefile)
        out.append((name, script, timeout, extra, need))
    return out


def kvm_available():
    """Opening is the only honest probe (v38.161, audit F7). The other four
    gates (kbd/heap/cons/gui) were migrated in a969f84 after CI showed that
    /dev/kvm can exist — even look readable — and still fail to open, which
    killed QEMU at startup and reported the symptom as a kernel failure. This
    was the last exists()+access() copy; leaving it invited the next person to
    copy *this* one."""
    try:
        os.close(os.open("/dev/kvm", os.O_RDWR))
        return True
    except OSError:
        return False


def preflight():
    missing = [t for t in TOOLS if shutil.which(t) is None]
    if missing:
        print("[check] missing host tools: " + ", ".join(missing))
        print("[check] install them (see .github/workflows/build-boot-test.yml)")
        sys.exit(2)
    if not os.path.exists(ISO):
        print("[check] %s not found — run `make check` (builds kernel + ISO first)." % ISO)
        sys.exit(2)


def recreate_images():
    """Fresh disk/ext2/fat32 images — CI parity (the workflow recreates them
    on every run). Pass --keep-images to skip; without it, whatever VFS state
    was saved into these images is reset to a clean boot."""
    print("[check] recreating disk.img / ext2.img / fat32.img (fresh, CI parity)")
    print("[check]   (use `make check CHECK_ARGS=--keep-images` to keep current images)")
    os.chdir(ROOT)
    subprocess.run(["dd", "if=/dev/zero", "of=disk.img", "bs=512",
                    "count=4096", "status=none"], check=True)
    # v38.107: the volume is sized from the staged Q3 payload. The generated
    # test arena is ~14 KB, so CI (and every run without retail game data) gets
    # the same 16 MB image as before and the ext2-q3.img artifact stays small;
    # an install where scripts/q3a_data.py staged a retail map's assets gets
    # 512 MB with 4 KB blocks (the kernel's ext2 driver walks 32 block groups,
    # and 4 KB blocks put 512 MB at four of them).
    q3data = os.path.join(ROOT, "build", "q3data")
    payload_kb = 0
    for dirpath, _dirnames, filenames in os.walk(q3data):
        for fn in filenames:
            try:
                payload_kb += os.path.getsize(os.path.join(dirpath, fn)) // 1024 + 1
            except OSError:
                pass
    if payload_kb > 8192:
        print("[check] staged Q3 game data: %d KB -> 512 MB ext2 volume" % payload_kb)
        subprocess.run(["dd", "if=/dev/zero", "of=ext2.img", "bs=1M",
                        "count=0", "seek=512", "status=none"], check=True)
        subprocess.run(["mkfs.ext2", "-F", "-b", "4096", "-m", "0",
                        "ext2.img"], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    else:
        subprocess.run(["dd", "if=/dev/zero", "of=ext2.img", "bs=1M",
                        "count=16", "status=none"], check=True)
        subprocess.run(["mkfs.ext2", "-F", "ext2.img"], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # System blobs for the debloated kernel (v38.81): doom1.wad /
    # wallpaper.bin / music.wav live on /ext2, loaded on demand.
    subprocess.run(["bash", "scripts/seed_ext2.sh", "ext2.img"], check=True)
    subprocess.run(["dd", "if=/dev/zero", "of=fat32.img", "bs=1M",
                    "count=16", "status=none"], check=True)
    subprocess.run(["mkfs.fat", "-F", "32", "-S", "512", "fat32.img"],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def run_suite(entry, index, total, verbose):
    name, script, timeout, extra, _ = entry
    log_path = os.path.join(LOG_DIR, name + ".log")
    # ptr_trunc_audit.py doesn't take --timeout (it's static analysis, not a QEMU test)
    if script == "ptr_trunc_audit.py":
        cmd = [sys.executable, os.path.join("scripts", script)] + extra
    else:
        cmd = [sys.executable, os.path.join("scripts", script),
               "--timeout", str(timeout)] + extra
    print("[check] [%2d/%2d] %-16s ..." % (index, total, name), end="", flush=True)
    t0 = time.time()
    with open(log_path, "wb") as logf:
        proc = subprocess.Popen(cmd, cwd=ROOT, stdout=logf,
                                stderr=subprocess.STDOUT)
        # The script already bounds itself with --timeout; this outer cap is
        # a safety net for a wedged QEMU/python (CI timeout + 5 min grace).
        try:
            proc.wait(timeout=timeout + 300)
            status = "PASS" if proc.returncode == 0 else "FAIL"
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            status = "TIMEOUT"
    wall = time.time() - t0
    if verbose:
        with open(log_path, "rb") as f:
            sys.stdout.buffer.write(b"\n" + f.read() + b"\n")
    print(" %-7s (%4ds)" % (status, int(wall)))
    if status != "PASS":
        tail = tail_lines(log_path, 30)
        print("--- tail of .check/%s.log ---" % name)
        print(tail)
    return (name, status, int(wall))


def tail_lines(path, n):
    with open(path, "rb") as f:
        data = f.read().decode("utf-8", "replace")
    lines = data.splitlines()
    return "\n".join(lines[-n:])


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--quick", action="store_true",
                    help="fast high-signal subset instead of the full battery")
    ap.add_argument("--only", action="append", metavar="NAME",
                    help="run only the named suite(s); repeatable")
    ap.add_argument("--list", action="store_true",
                    help="print the suite manifest and exit")
    ap.add_argument("--keep-images", action="store_true",
                    help="do not recreate disk.img/ext2.img/fat32.img")
    ap.add_argument("--kvm", action="store_true",
                    help="include the fork/fputest KVM regressions "
                         "(requires a KVM that can run the qemu32 machine)")
    ap.add_argument("--verbose", action="store_true",
                    help="stream each suite's full output to the console")
    args = ap.parse_args()

    if args.list:
        # `--list --quick` shows the fast subset the same way, so the counts
        # quoted in docs can be read off the tool instead of hand-maintained
        # (they had gone stale: docs/README.md said 66 suites / 12 quick).
        rows = [r for r in SUITES if not args.quick or r[0] in QUICK]
        for row in rows:
            name, script, timeout = row[0], row[1], row[2]
            need = row[4] if len(row) > 3 else ""
            tag = " [needs --kvm]" if need == "kvm" else ""
            print("%-16s %s --timeout %d%s" % (name, script, timeout, tag))
        print("# %d suites%s" % (len(rows), " (quick)" if args.quick else ""))
        return 0

    os.makedirs(LOG_DIR, exist_ok=True)
    preflight()
    if not args.keep_images:
        recreate_images()

    entries = suite_entries(args)
    if not entries:
        print("[check] nothing to run (--only matched no suite)")
        return 1
    print("[check] %d suite(s) in %s" % (len(entries), ROOT))
    if not args.kvm:
        print("[check] KVM regressions skipped by default — add --kvm to "
              "include them (fork_kvm/fputest_kvm)")
    elif not kvm_available():
        print("[check] --kvm requested but /dev/kvm unavailable")
    total_t0 = time.time()
    results = []
    for i, entry in enumerate(entries, 1):
        results.append(run_suite(entry, i, len(entries), args.verbose))
    total_wall = int(time.time() - total_t0)

    # ---- concise report ----
    lines = []
    lines.append("%-16s %-8s %8s" % ("SUITE", "STATUS", "TIME"))
    lines.append("-" * 36)
    for name, status, wall in results:
        lines.append("%-16s %-8s %6ds" % (name, status, wall))
    passed = sum(1 for _, s, _ in results if s == "PASS")
    failed = sum(1 for _, s, _ in results if s != "PASS")
    lines.append("-" * 36)
    lines.append("TOTAL   %d passed, %d failed  (%dm %02ds)" %
                 (passed, failed, total_wall // 60, total_wall % 60))
    if not args.kvm:
        lines.append("(KVM regressions not run — pass --kvm to include them)")
    report = "\n".join(lines)
    print()
    print(report)
    with open(os.path.join(LOG_DIR, "summary.txt"), "w") as f:
        f.write(report + "\n")
    print("\n[check] logs in .check/, report in .check/summary.txt")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
