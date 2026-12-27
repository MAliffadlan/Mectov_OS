CC = gcc
AS = nasm
LD = ld

CFLAGS = -m32 -std=gnu99 -ffreestanding -O2 -Wall -Wextra -g -msoft-float -mno-80387 -mno-sse -mno-mmx -march=i686 -fno-pie -fno-pic -fstack-protector-strong -mstack-protector-guard=global -MMD -MP
# -march=i686: this GCC's -m32 default is already i686 (Ubuntu builds with
# --with-arch-32=i686), but pin it so a toolchain whose default is plain
# i386 (cmov-less, no scheduling for P6) can't silently downgrade the
# kernel. Requires CMOV — every CPU this OS boots on (PAE+NX era, qemu32)
# has it.
# -fno-pie -fno-pic: the kernel is linked at fixed 1M by linker.ld and
# never relocated, yet GCC's default-PIE distro builds add -fPIE even to
# -c compiles, forcing every global access through the GOT via
# __x86.get_pc_thunk stubs (myos.bin carried a .got/.got.plt). Explicitly
# disabling PIC drops all that indirection.
# -MMD -MP: emit per-object .d dependency files so a header change (e.g.
# MAX_WINDOWS in wm.h) rebuilds every object that includes it. Without this,
# touching a header left stale .o files and the change silently never
# reached the binary.
# -msoft-float: the kernel core never emits x87/SSE instructions of its
# own — all float math in src/ + kernel.c goes through soft-float libgcc
# calls. Ring 3 apps and DOOM (which runs inside the shell's task) DO use
# the real FPU; since v38.41 the scheduler eagerly swaps the full
# x87+MMX+SSE image on every context switch (fxsave/fxrstor in fpu.c +
# schedule()), so multiple FPU users can be preempted against each other
# safely.
# -g keeps DWARF debug info in myos.bin so GDB can resolve kernel symbols
# (break kernel_main, bt, list, etc.) when debugging via the in-kernel stub.
LDFLAGS = -m elf_i386 -T linker.ld -z noexecstack
ASFLAGS = -f elf32

# DOOM compile flags: redirect standard headers to our mini libc
# v38.29: windowed DOOM — DG_ScreenBuffer is a 2x upscale of the 320x200
# internal screen (640x400) and gets scaled into a WM window by the
# compositor. (Was 1024x768 when DOOM owned the whole framebuffer.)
DOOM_CFLAGS = -m32 -std=gnu99 -ffreestanding -O2 -MMD -MP \
              -isystem doom/include_override -Idoom \
              -fno-builtin -march=i686 -fno-pie -fno-pic \
              -DDOOMGENERIC_RESX=640 -DDOOMGENERIC_RESY=400 \
              -DFEATURE_SOUND \
              -w

SRC_DIR = src
OBJ_DIR = obj

# List of source files
SRCS = $(wildcard $(SRC_DIR)/drivers/*.c) \
       $(wildcard $(SRC_DIR)/sys/*.c) \
       $(wildcard $(SRC_DIR)/sys/shell/*.c) \
       $(wildcard $(SRC_DIR)/sys/shell/builtins/*/*.c) \
       $(wildcard $(SRC_DIR)/sys/shell/job/*.c) \
       $(wildcard $(SRC_DIR)/sys/shell/script/*.c) \
       $(wildcard $(SRC_DIR)/apps/*.c) \
       $(wildcard $(SRC_DIR)/gui/*.c) \
       kernel.c

# Quake III (v38.98): the engine core built into the kernel behind
# MECTOV_Q3=1 (default off). Stub headers under third_party/q3mectov/stubs
# alias every libc name to q3_* implementations (q3_kernel.c), so the engine
# objects reference nothing from utils.c/doom_libc.
#
# v38.105: the sources are the OFFICIAL id Software Quake III Arena release
# (third_party/q3a — id-Software/Quake-III-Arena, see its UPSTREAM.md), not an
# engine fork. vm.c + vm_interpreted.c are id's own QVM loader and portable
# bytecode interpreter, so the kernel can execute qagame.qvm — real Quake III
# Arena game bytecode built from that same source by id's own lcc + q3asm
# (scripts/build_qvm.sh).
Q3_ENABLED := $(shell [ "$(MECTOV_Q3)" = "1" ] && echo 1 || echo 0)
ifeq ($(Q3_ENABLED),1)
CFLAGS += -DMECTOV_Q3=1
endif
# v38.99: flipping MECTOV_Q3 changes CFLAGS, which make's dependency check
# cannot see — cmd_q3.o built in one mode was reused as-is in the other and
# the Q3 ISO once shipped the "engine not compiled in" stub. Stamp the mode;
# on mismatch wipe the object tree so every variant starts clean.
Q3_STAMP := $(OBJ_DIR)/.q3mode
ifneq ($(shell cat $(Q3_STAMP) 2>/dev/null),$(Q3_ENABLED))
$(shell mkdir -p $(OBJ_DIR); rm -rf $(OBJ_DIR)/*; echo "$(Q3_ENABLED)" > "$(Q3_STAMP)")
endif
Q3_DIR = third_party/q3a/code
Q3_OUR = third_party/q3mectov
# q_shared.c/q_math.c live in code/game in the official layout (id moved them
# out of qcommon after this release), and the official build has no md5.c /
# ioapi.c / net_ip.c — those are fork additions.
# cm_patch.c is compiled through $(Q3_OUR)/cm_patch_stack.c rather than directly
# (v38.109): that port file redefines MAC_STATIC to `static` before including it,
# which is what keeps CM_GeneratePatchCollide's 333 KB of grids off a 64 KB
# kernel stack. See the header of that file for the measurement and reasoning.
Q3_SRCS = $(Q3_DIR)/game/q_math.c $(Q3_DIR)/game/q_shared.c \
          $(Q3_DIR)/qcommon/common.c $(Q3_DIR)/qcommon/cvar.c $(Q3_DIR)/qcommon/cmd.c \
          $(Q3_DIR)/qcommon/files.c $(Q3_DIR)/qcommon/msg.c \
          $(Q3_DIR)/qcommon/huffman.c $(Q3_DIR)/qcommon/md4.c \
          $(Q3_DIR)/qcommon/net_chan.c $(Q3_DIR)/qcommon/unzip.c \
          $(Q3_DIR)/qcommon/vm.c $(Q3_DIR)/qcommon/vm_interpreted.c \
          $(Q3_DIR)/qcommon/cm_load.c $(Q3_DIR)/qcommon/cm_trace.c \
          $(Q3_DIR)/qcommon/cm_test.c $(Q3_OUR)/cm_patch_stack.c \
          $(Q3_DIR)/qcommon/cm_polylib.c \
          $(Q3_DIR)/null/null_input.c $(Q3_DIR)/null/null_snddma.c \
          $(Q3_OUR)/q3_kernel.c $(Q3_OUR)/q3_printf.c \
          $(Q3_OUR)/q3_platform.c $(Q3_OUR)/q3_client.c \
$(Q3_OUR)/q3_map.c $(Q3_OUR)/q3_vm.c \
            $(Q3_OUR)/q3_uivm.c $(Q3_OUR)/q3_uiwin.c \
            $(Q3_OUR)/q3bsp.c
# v38.142: q3sound.c (the SB16 mixer bridge) is gone — the game runs silent.
# The kernel SB16 driver itself stays (DOOM, shell beeps, music player).
# null/null_client.c is deliberately NOT built any more (v38.103): q3_client.c
# replaces the upstream null client with the Mectov client layer — CL_Init,
# CL_Frame, CL_KeyEvent/CL_CharEvent/CL_MouseEvent, the bind commands and the
# key-name tables all live there, wired to TinyGL and the WM input paths.
# TinyGL (v38.102, Q3 phase 2): software OpenGL 1.1 rasterizer rendering the
# gears scene into a WM window. Vendored from jserv/tinygl (MIT); core only —
# ztext/glDrawText dropped, allocator shim routes gl_malloc to kmalloc.
TGL_DIR = third_party/tinygl
TGL_SRCS = $(TGL_DIR)/src/api.c $(TGL_DIR)/src/arrays.c $(TGL_DIR)/src/clear.c \
           $(TGL_DIR)/src/clip.c $(TGL_DIR)/src/get.c $(TGL_DIR)/src/image_util.c \
           $(TGL_DIR)/src/init.c $(TGL_DIR)/src/light.c $(TGL_DIR)/src/list.c \
           $(TGL_DIR)/src/matrix.c \
           $(TGL_DIR)/src/misc.c \
           $(TGL_DIR)/src/msghandling.c $(TGL_DIR)/src/ztext.c \
           $(TGL_DIR)/src/select.c $(TGL_DIR)/src/specbuf.c $(TGL_DIR)/src/texture.c \
           $(TGL_DIR)/src/vertex.c $(TGL_DIR)/src/zbuffer.c $(TGL_DIR)/src/zline.c \
           $(TGL_DIR)/src/zmath.c $(TGL_DIR)/src/zpostprocess.c $(TGL_DIR)/src/zraster.c \
           $(TGL_DIR)/src/ztriangle.c \
           $(TGL_DIR)/kernel_shim.c $(TGL_DIR)/q3gl_window.c \
           $(TGL_DIR)/q3cl_render.c $(TGL_DIR)/q3world_render.c \
           $(TGL_DIR)/q3viewmodel.c $(TGL_DIR)/q3hud.c $(TGL_DIR)/q3jpeg.c \
           $(TGL_DIR)/q3tga.c $(TGL_DIR)/q3ui2d.c \
           $(TGL_DIR)/q3sky.c
ifeq ($(Q3_ENABLED),1)
Q3_OBJS = $(patsubst $(Q3_DIR)/%,$(OBJ_DIR)/q3/%,$(Q3_SRCS:.c=.o))
Q3_OBJS := $(patsubst $(Q3_OUR)/%,$(OBJ_DIR)/q3plat/%,$(Q3_OBJS))
TGL_OBJS = $(patsubst $(TGL_DIR)/%,$(OBJ_DIR)/tgl/%,$(TGL_SRCS:.c=.o))
else
Q3_OBJS =
TGL_OBJS =
endif
# -DSTANDALONE: no CD-key write / no client-only branches (we ship no id
#   game data); -DDEDICATED would also work but keeps the client light off.
# id's engine core and DOOM each ship a zone allocator, and id's common.c
# exports Z_Malloc/Z_Free/Z_FreeTags/Z_CheckHeap/Z_ClearZone plus the mainzone
# global (its own build never linked DOOM, so the clash could not happen there).
# obj/doom is not ours to rewrite and third_party/q3a must stay verbatim, so the
# rename is done in the preprocessor — a build-level alias, not an edit.
Q3_ZONE_RENAME = -Dmainzone=Q3Z_mainzone -DZ_Malloc=Q3Z_Malloc \
                 -DZ_Free=Q3Z_Free -DZ_FreeTags=Q3Z_FreeTags \
                 -DZ_CheckHeap=Q3Z_CheckHeap -DZ_ClearZone=Q3Z_ClearZone

# -DC_ONLY selects id's portable C implementations. One of them is
#   BoxOnPlaneSide in game/q_math.c, whose ONLY definition on Linux/i386 sits
#   behind `#if !((__linux__||__FreeBSD__) && __i386__ && !C_ONLY)` — upstream
#   expected that combination to come from an assembly object the kernel does
#   not build, so without this the collision tree has nothing to call (v38.107
#   hit exactly that as `undefined reference to BoxOnPlaneSide` the moment
#   cm_test.c joined the link). C_ONLY appears in only three places in the whole
#   tree: that guard, the branch inside it, and a PowerPC path we never take.
Q3_CFLAGS = -m32 -std=gnu99 -ffreestanding -O1 -MMD -MP \
              -I$(Q3_OUR)/stubs -I$(Q3_DIR)/qcommon -I$(Q3_DIR)/game \
              -I$(Q3_DIR)/null \
              -fno-builtin -fno-pie -fno-pic -march=i686 \
              -DMECTOV_Q3=1 -DSTANDALONE -DC_ONLY $(Q3_ZONE_RENAME) -w
# Window upscale for `q3arena`, DOOM-style (v38.113): the 3D pass stays at
# 320x240, the blit repeats pixels. 1 = 1:1 (CI parity), 2 = 640x480 window.
Q3ARENA_SCALE ?= 1
Q3_CFLAGS += -DQ3ARENA_SCALE=$(Q3ARENA_SCALE)
# The scale is a -D flag make cannot see, and `quake.sh` builds with 2 while
# the suites build with 1: track the last-built scale in a stamp and drop the
# two flag consumers' objects at parse time whenever it moved, or an ISO
# claimed as scale-1 keeps the previous build's scale-2 objects (the
# 642x502-vs-322x262 suite failure this rule was written after).
Q3_SCALE_STAMP := obj/.q3arena_scale
ifneq ($(shell cat $(Q3_SCALE_STAMP) 2>/dev/null),$(Q3ARENA_SCALE))
$(shell mkdir -p obj && echo $(Q3ARENA_SCALE) > $(Q3_SCALE_STAMP))
$(shell rm -f obj/q3plat/q3_vm.o obj/tgl/q3cl_render.o)
endif

# v38.107 (Q3 phase 7): id's OWN collision model — cm_load.c, cm_trace.c,
# cm_test.c, cm_patch.c, cm_polylib.c — is compiled into the kernel above.
# Until now the port answered G_TRACE from a hand-written world (a floor plane
# at z=0); CM_LoadMap + CM_BoxTrace replace it with the real .bsp, which is what
# makes id's own entity string, brush tracing and player collision available to
# the official game module. They are host-side (not VM) code and need nothing
# from the QVM loader, which is why they could stay unbuilt until a .bsp existed
# to load.

# DOOM source files (all .c in doom/ directory)
DOOM_SRCS = $(wildcard doom/*.c)
DOOM_OBJS = $(DOOM_SRCS:doom/%.c=$(OBJ_DIR)/doom/%.o)

OBJS = $(OBJ_DIR)/src/sys/interrupt_entry.o \
       $(OBJ_DIR)/src/sys/smp_trampoline.o \
       $(SRCS:%.c=$(OBJ_DIR)/%.o) \
       $(OBJ_DIR)/boot.o \
       $(OBJ_DIR)/gcalc_mct.o \
       $(OBJ_DIR)/mod_hello_o.o \
       $(OBJ_DIR)/mod_badsym_o.o \
       $(OBJ_DIR)/mod_badrel_o.o \
       $(OBJ_DIR)/mod_notelf_txt.o \
       $(OBJ_DIR)/mod_noinit_o.o \
       $(OBJ_DIR)/mod_initfail_o.o \
       $(OBJ_DIR)/mod_hugebss_o.o \
       $(OBJ_DIR)/mod_badreloc_o.o \
       $(OBJ_DIR)/mod_truncelf_o.o \
       $(OBJ_DIR)/hello_mct.o \
       $(OBJ_DIR)/keyshow_mct.o \
       $(OBJ_DIR)/clock_mct.o \
       $(OBJ_DIR)/snake_mct.o \
       $(OBJ_DIR)/sysinfo_mct.o \
       $(OBJ_DIR)/pci_mct.o \
       $(OBJ_DIR)/explorer_mct.o \
       $(OBJ_DIR)/browser_mct.o \
       $(OBJ_DIR)/fetch_mct.o \
       $(OBJ_DIR)/paint_mct.o \
       $(OBJ_DIR)/terminal_mct.o \
       $(OBJ_DIR)/taskmgr_mct.o \
       $(OBJ_DIR)/notepad_mct.o \
       $(OBJ_DIR)/flappy_mct.o \
       $(OBJ_DIR)/forkdemo_mct.o \
       $(OBJ_DIR)/procfsdemo_mct.o \
       $(OBJ_DIR)/procsysdemo_mct.o \
       $(OBJ_DIR)/tmpfsdemo_mct.o \
       $(OBJ_DIR)/fputest_mct.o \
       $(OBJ_DIR)/hardening_test_mct.o \
       $(OBJ_DIR)/tlsselftest_mct.o \
$(OBJ_DIR)/nxtest_mct.o \
        $(OBJ_DIR)/mmapnx_mct.o \
        $(OBJ_DIR)/fbmap_mct.o \
       $(OBJ_DIR)/execdemo_mct.o \
       $(OBJ_DIR)/execchild_mct.o \
       $(OBJ_DIR)/tcpserver_mct.o \
       $(OBJ_DIR)/shmdemo_mct.o \
       $(OBJ_DIR)/mmapdemo_mct.o \
       $(OBJ_DIR)/mmapfiledemo_mct.o \
       $(OBJ_DIR)/syncfiledemo_mct.o \
       $(OBJ_DIR)/lseekfiledemo_mct.o \
       $(OBJ_DIR)/pollselectdemo_mct.o \
       $(OBJ_DIR)/pty_test_mct.o \
       $(OBJ_DIR)/spk_test_mct.o \
       $(OBJ_DIR)/fat32demo_mct.o \
       $(OBJ_DIR)/wfiledemo_mct.o \
       $(OBJ_DIR)/rtc_stress_mct.o \
       $(OBJ_DIR)/rusthello_mct.o \
       $(OBJ_DIR)/demandtest_mct.o \
       $(OBJ_DIR)/segvtest_mct.o \
       $(OBJ_DIR)/looper_mct.o \
       $(OBJ_DIR)/crashme_mct.o \
       $(OBJ_DIR)/winman_mct.o \
       $(OBJ_DIR)/pipegen_mct.o \
       $(OBJ_DIR)/piperead_mct.o \
       $(OBJ_DIR)/sigdemo_mct.o \
       $(OBJ_DIR)/smpstress_mct.o \
       $(OBJ_DIR)/bgread_mct.o \
       $(OBJ_DIR)/fuzz_mct.o \
       $(OBJ_DIR)/iobench_mct.o \
       $(OBJ_DIR)/permtest_mct.o \
       $(OBJ_DIR)/threaddemo_mct.o \
       $(OBJ_DIR)/conddemo_mct.o \
       $(OBJ_DIR)/rlimittest_mct.o \
       $(OBJ_DIR)/bigread_mct.o \
       $(OBJ_DIR)/libc_mct.o \
       $(OBJ_DIR)/calc_mct.o \
       $(OBJ_DIR)/volume_mct.o \
       $(OBJ_DIR)/mplayer_mct.o \
       $(OBJ_DIR)/elfdemo_elf.o \
       $(OBJ_DIR)/syncdemo_elf.o \
       $(OBJ_DIR)/udptest_elf.o \
       $(DOOM_OBJS) \
       $(Q3_OBJS) \
       $(TGL_OBJS)

# --- Build targets ---
# Bare `make` builds the 32-bit kernel — this is the one line, and it is what
# it was before the 64-bit port was tried (5087531). The ISO is a separate
# target; ./run.sh and ./quake.sh build it themselves.
#   make                myos.bin            (the default)
#   make iso            mectov.iso          (32-bit ISO)
#   make check          32-bit battery (scripts/check.py, ~25 min)
#   make check-quick    fast subset (12 suites)
.DEFAULT_GOAL := all32
all: all32
# ---- Loadable kernel modules (v38.175) ----
# Built with the kernel's own flags. hello.o keeps the global-guard stack
# protector on purpose: it makes __stack_chk_guard/__stack_chk_fail undefined
# symbols, which is how the gate proves the loader resolves STT_OBJECT
# exports. badrel.o is built -fPIC on purpose to carry unsupported
# relocations. See src/include/module.h and docs/architecture/modules.md.
# -msoft-float/-mno-*: same FPU policy as the kernel core (no x87/SSE of its
# own); docs/architecture/modules.md's "no float/SSE" limit relies on this.
MOD_FLOAT_FLAGS = -msoft-float -mno-80387 -mno-sse -mno-mmx
MOD_CFLAGS = -m32 -std=gnu99 -ffreestanding -O2 -march=i686 -fno-pie -fno-pic \
             $(MOD_FLOAT_FLAGS) -MMD -MP
build/mods:
	mkdir -p $@
build/mods/hello.o: modules/hello/hello.c | build/mods
	$(CC) $(MOD_CFLAGS) -fstack-protector-strong -mstack-protector-guard=global -c $< -o $@
build/mods/badsym.o: modules/badsym/bad.c | build/mods
	$(CC) $(MOD_CFLAGS) -c $< -o $@
build/mods/badrel.o: modules/badrel/bad.c | build/mods
	$(CC) $(MOD_CFLAGS) -fPIC -c $< -o $@
build/mods/notelf.txt: modules/notelf/notelf.txt | build/mods
	cp $< $@
build/mods/noinit.o: modules/noinit/none.c | build/mods
	$(CC) $(MOD_CFLAGS) -c $< -o $@
build/mods/initfail.o: modules/initfail/fail.c | build/mods
	$(CC) $(MOD_CFLAGS) -c $< -o $@
# Crafted objects for the loader's bounds checks (v38.175 fix pass).
build/mods/hugebss.o build/mods/badreloc.o build/mods/truncelf.o: build/mods/hello.o scripts/gen_bad_modules.py | build/mods
	python3 scripts/gen_bad_modules.py build/mods/hello.o build/mods
mods: build/mods/hello.o build/mods/badsym.o build/mods/badrel.o build/mods/notelf.txt \
      build/mods/noinit.o build/mods/initfail.o \
      build/mods/hugebss.o build/mods/badreloc.o build/mods/truncelf.o

all32: $(OBJ_DIR) myos.bin

.PHONY: obj-dirs
# obj/ itself is not phony (it is a real directory), but its rule must run
# every time: once obj/ exists make would otherwise consider it up-to-date
# and skip creating newly added subdirectories.
$(OBJ_DIR): obj-dirs
obj-dirs:
	@mkdir -p $(sort $(dir $(OBJS)))

$(OBJ_DIR)/boot.o: boot.asm | $(OBJ_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(OBJ_DIR)/src/sys/interrupt_entry.o: src/sys/interrupt_entry.asm | $(OBJ_DIR)
	$(AS) $(ASFLAGS) $< -o $@

$(OBJ_DIR)/src/sys/smp_trampoline.bin: src/sys/smp_trampoline.asm | $(OBJ_DIR)
	nasm -f bin $< -o $@

$(OBJ_DIR)/src/sys/smp_trampoline.o: $(OBJ_DIR)/src/sys/smp_trampoline.bin
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/gcalc_mct.o: gcalc.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/hello_mct.o: hello.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/keyshow_mct.o: keyshow.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

MCT_LIBC_H = apps/lib/libc.h

gcalc.mct: apps/gcalc.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/gcalc.c gcalc.mct

hello.mct: apps/hello.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/hello.c hello.mct

keyshow.mct: apps/keyshow.c
	python3 scripts/build_mct.py apps/keyshow.c keyshow.mct

clock.mct: apps/clock.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/clock.c clock.mct

snake.mct: apps/snake.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/snake.c snake.mct

sysinfo.mct: apps/sysinfo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/sysinfo.c sysinfo.mct

explorer.mct: apps/explorer.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/explorer.c explorer.mct

pci.mct: apps/pci.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/pci.c pci.mct

# The TLS library's own sources (v38.162/163). Defined here, above every rule
# that lists them: make expands a rule's prerequisites when it READS the rule,
# so a variable defined further down the file is still empty at that point.
# That is not a stylistic preference -- defining these next to the
# tlsselftest.mct rule below silently left browser.mct with no dependency on
# tls13.c, so editing the engine rebuilt the self-test and shipped the browser
# in the ISO unchanged.
TLS_LIB_SRCS = apps/lib/tls/tls_hash.c apps/lib/tls/tls_cipher.c \
               apps/lib/tls/tls_pubkey.c apps/lib/tls/asn1_x509.c \
               apps/lib/tls/tls13.c
TLS_LIB_HDRS = apps/lib/tls/tls.h apps/lib/tls/test_vectors.h

# browser.mct links the TLS library (v38.163): it is the first app whose URL bar
# accepts https://.
browser.mct: apps/browser.c $(MCT_LIBC_H) $(TLS_LIB_SRCS) $(TLS_LIB_HDRS)
	python3 scripts/build_mct.py apps/browser.c $(TLS_LIB_SRCS) browser.mct

fetch.mct: apps/fetch.c $(MCT_LIBC_H) $(TLS_LIB_SRCS) $(TLS_LIB_HDRS)
	python3 scripts/build_mct.py apps/fetch.c $(TLS_LIB_SRCS) fetch.mct

paint.mct: apps/paint.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/paint.c paint.mct

# v38.107: apps/terminal.c prints the release string from src/include/version.h,
# so that header is a prerequisite here even though it is not a source file of
# this target. scripts/build_mct.py emits no dependency files, which means make
# cannot see a changed header on its own — and the failure is silent: after
# OS_VERSION moved into version.h, the Terminal still shipped "v38.106" while
# the kernel reported v38.107, which is the exact class of stale-number bug
# this release set out to remove. Any app that starts printing the version needs
# this prerequisite too.
terminal.mct: apps/terminal.c $(MCT_LIBC_H) src/include/version.h
	python3 scripts/build_mct.py apps/terminal.c terminal.mct

taskmgr.mct: apps/taskmgr.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/taskmgr.c taskmgr.mct

notepad.mct: apps/notepad.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/notepad.c notepad.mct

flappy.mct: apps/flappy.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/flappy.c flappy.mct

libc.mct: apps/lib/libc.c $(MCT_LIBC_H)
	python3 scripts/build_lib.py apps/lib/libc.c libc.mct

calc.mct: apps/calc.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/calc.c calc.mct

volume.mct: apps/volume.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/volume.c volume.mct

mplayer.mct: apps/mplayer.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/mplayer.c mplayer.mct

pty_test.mct: apps/pty_test.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/pty_test.c pty_test.mct

spk_test.mct: apps/spk_test.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/spk_test.c spk_test.mct

terminal_pty.mct: apps/terminal_pty.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/terminal_pty.c terminal_pty.mct

forkdemo.mct: apps/forkdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/forkdemo.c forkdemo.mct

procfsdemo.mct: apps/procfsdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/procfsdemo.c procfsdemo.mct

procsysdemo.mct: apps/procsysdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/procsysdemo.c procsysdemo.mct

tmpfsdemo.mct: apps/tmpfsdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/tmpfsdemo.c tmpfsdemo.mct

fputest.mct: apps/fputest.c $(MCT_LIBC_H)
	MCT_CFLAGS_EXTRA="-msse -msse2" python3 scripts/build_mct.py apps/fputest.c fputest.mct

hardening_test.mct: apps/hardening_test.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/hardening_test.c hardening_test.mct

# TLS engine self-test (v38.162). It links the library sources directly instead
# of a prebuilt libc, so the guest checks the same object code the browser will
# use at runtime. Generated fixtures + the trust store are checked in, so this
# rule needs no network and no openssl at build time. (TLS_LIB_SRCS/HDRS are
# defined above the browser.mct rule -- see the note there on why.)
tlsselftest.mct: apps/tlsselftest.c $(TLS_LIB_SRCS) $(TLS_LIB_HDRS) src/include/version.h
	python3 scripts/build_mct.py apps/tlsselftest.c $(TLS_LIB_SRCS) tlsselftest.mct

nxtest.mct: apps/nxtest.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/nxtest.c nxtest.mct

mmapnx.mct: apps/mmapnx.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/mmapnx.c mmapnx.mct

fbmap.mct: apps/fbmap.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/fbmap.c fbmap.mct

execdemo.mct: apps/execdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/execdemo.c execdemo.mct

execchild.mct: apps/execchild.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/execchild.c execchild.mct

shmdemo.mct: apps/shmdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/shmdemo.c shmdemo.mct

mmapdemo.mct: apps/mmapdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/mmapdemo.c mmapdemo.mct

mmapfiledemo.mct: apps/mmapfiledemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/mmapfiledemo.c mmapfiledemo.mct

syncfiledemo.mct: apps/syncfiledemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/syncfiledemo.c syncfiledemo.mct

lseekfiledemo.mct: apps/lseekfiledemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/lseekfiledemo.c lseekfiledemo.mct

pollselectdemo.mct: apps/pollselectdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/pollselectdemo.c pollselectdemo.mct

fat32demo.mct: apps/fat32demo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/fat32demo.c fat32demo.mct

# v38.159: reports the write syscalls' own return values — see scripts/wfail_test.py.
wfiledemo.mct: apps/wfiledemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/wfiledemo.c wfiledemo.mct

# v38.165: concurrent CMOS read-consistency detector — see scripts/rtc_test.py.
# Four threads call SYS_GET_TIME on four cores; a driver that does not
# serialize the 0x70/0x71 index/value pair hands back a time assembled from
# registers another CPU selected, and the app prints torn= with examples.
rtc_stress.mct: apps/rtc_stress.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/rtc_stress.c rtc_stress.mct

# Rust Ring 3 app: freestanding no_std, built via rustc (build_rust_mct.py
# finds rustc in ~/.cargo/bin when it is not on PATH).
rusthello.mct: apps/rusthello.rs scripts/build_rust_mct.py
	python3 scripts/build_rust_mct.py apps/rusthello.rs rusthello.mct

demandtest.mct: apps/demandtest.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/demandtest.c demandtest.mct

segvtest.mct: apps/segvtest.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/segvtest.c segvtest.mct

looper.mct: apps/looper.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/looper.c looper.mct

crashme.mct: apps/crashme.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/crashme.c crashme.mct

winman.mct: apps/winman.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/winman.c winman.mct

pipegen.mct: apps/pipegen.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/pipegen.c pipegen.mct

piperead.mct: apps/piperead.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/piperead.c piperead.mct

sigdemo.mct: apps/sigdemo.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/sigdemo.c sigdemo.mct

smpstress.mct: apps/smpstress.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/smpstress.c smpstress.mct

bgread.mct: apps/bgread.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/bgread.c bgread.mct

fuzz.mct: apps/fuzz.c
	python3 scripts/build_mct.py apps/fuzz.c fuzz.mct

iobench.mct: apps/iobench.c
	python3 scripts/build_mct.py apps/iobench.c iobench.mct

permtest.mct: apps/permtest.c
	python3 scripts/build_mct.py apps/permtest.c permtest.mct

threaddemo.mct: apps/threaddemo.c
	python3 scripts/build_mct.py apps/threaddemo.c threaddemo.mct

conddemo.mct: apps/conddemo.c
	python3 scripts/build_mct.py apps/conddemo.c conddemo.mct

rlimittest.mct: apps/rlimittest.c
	python3 scripts/build_mct.py apps/rlimittest.c rlimittest.mct

bigread.mct: apps/bigread.c
	python3 scripts/build_mct.py apps/bigread.c bigread.mct

tcpserver.mct: apps/tcpserver.c $(MCT_LIBC_H)
	python3 scripts/build_mct.py apps/tcpserver.c tcpserver.mct

$(OBJ_DIR)/clock_mct.o: clock.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/snake_mct.o: snake.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/sysinfo_mct.o: sysinfo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/pci_mct.o: pci.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/explorer_mct.o: explorer.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/browser_mct.o: browser.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

# fetch.mct (v38.169): the TLS 1.3 https client, embedded like browser.mct so
# `run fetch.mct https://host` works from the shell on a fresh install.
$(OBJ_DIR)/fetch_mct.o: fetch.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/paint_mct.o: paint.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/terminal_mct.o: terminal.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

$(OBJ_DIR)/taskmgr_mct.o: taskmgr.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 taskmgr.mct $(OBJ_DIR)/taskmgr_mct.o

$(OBJ_DIR)/notepad_mct.o: notepad.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 notepad.mct $(OBJ_DIR)/notepad_mct.o

$(OBJ_DIR)/flappy_mct.o: flappy.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 flappy.mct $(OBJ_DIR)/flappy_mct.o

$(OBJ_DIR)/libc_mct.o: libc.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 libc.mct $(OBJ_DIR)/libc_mct.o

$(OBJ_DIR)/calc_mct.o: calc.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 calc.mct $(OBJ_DIR)/calc_mct.o

$(OBJ_DIR)/volume_mct.o: volume.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 volume.mct $(OBJ_DIR)/volume_mct.o

$(OBJ_DIR)/mplayer_mct.o: mplayer.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 mplayer.mct $(OBJ_DIR)/mplayer_mct.o

$(OBJ_DIR)/forkdemo_mct.o: forkdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 forkdemo.mct $(OBJ_DIR)/forkdemo_mct.o

$(OBJ_DIR)/procfsdemo_mct.o: procfsdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 procfsdemo.mct $(OBJ_DIR)/procfsdemo_mct.o

$(OBJ_DIR)/procsysdemo_mct.o: procsysdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 procsysdemo.mct $(OBJ_DIR)/procsysdemo_mct.o

$(OBJ_DIR)/tmpfsdemo_mct.o: tmpfsdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 tmpfsdemo.mct $(OBJ_DIR)/tmpfsdemo_mct.o

$(OBJ_DIR)/fputest_mct.o: fputest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 fputest.mct $(OBJ_DIR)/fputest_mct.o

$(OBJ_DIR)/hardening_test_mct.o: hardening_test.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 hardening_test.mct $(OBJ_DIR)/hardening_test_mct.o

$(OBJ_DIR)/tlsselftest_mct.o: tlsselftest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 tlsselftest.mct $(OBJ_DIR)/tlsselftest_mct.o

$(OBJ_DIR)/nxtest_mct.o: nxtest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 nxtest.mct $(OBJ_DIR)/nxtest_mct.o

$(OBJ_DIR)/mmapnx_mct.o: mmapnx.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 mmapnx.mct $(OBJ_DIR)/mmapnx_mct.o

$(OBJ_DIR)/fbmap_mct.o: fbmap.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 fbmap.mct $(OBJ_DIR)/fbmap_mct.o

$(OBJ_DIR)/execdemo_mct.o: execdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 execdemo.mct $(OBJ_DIR)/execdemo_mct.o

$(OBJ_DIR)/execchild_mct.o: execchild.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 execchild.mct $(OBJ_DIR)/execchild_mct.o

$(OBJ_DIR)/tcpserver_mct.o: tcpserver.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 tcpserver.mct $(OBJ_DIR)/tcpserver_mct.o

$(OBJ_DIR)/shmdemo_mct.o: shmdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 shmdemo.mct $(OBJ_DIR)/shmdemo_mct.o

$(OBJ_DIR)/mmapdemo_mct.o: mmapdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 mmapdemo.mct $(OBJ_DIR)/mmapdemo_mct.o

$(OBJ_DIR)/mmapfiledemo_mct.o: mmapfiledemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 mmapfiledemo.mct $(OBJ_DIR)/mmapfiledemo_mct.o

$(OBJ_DIR)/syncfiledemo_mct.o: syncfiledemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 syncfiledemo.mct $(OBJ_DIR)/syncfiledemo_mct.o

$(OBJ_DIR)/lseekfiledemo_mct.o: lseekfiledemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 lseekfiledemo.mct $(OBJ_DIR)/lseekfiledemo_mct.o

$(OBJ_DIR)/pollselectdemo_mct.o: pollselectdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 pollselectdemo.mct $(OBJ_DIR)/pollselectdemo_mct.o

$(OBJ_DIR)/pty_test_mct.o: pty_test.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 pty_test.mct $(OBJ_DIR)/pty_test_mct.o

$(OBJ_DIR)/spk_test_mct.o: spk_test.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 spk_test.mct $(OBJ_DIR)/spk_test_mct.o

$(OBJ_DIR)/fat32demo_mct.o: fat32demo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 fat32demo.mct $(OBJ_DIR)/fat32demo_mct.o

$(OBJ_DIR)/wfiledemo_mct.o: wfiledemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 wfiledemo.mct $(OBJ_DIR)/wfiledemo_mct.o

$(OBJ_DIR)/rtc_stress_mct.o: rtc_stress.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 rtc_stress.mct $(OBJ_DIR)/rtc_stress_mct.o

$(OBJ_DIR)/rusthello_mct.o: rusthello.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 rusthello.mct $(OBJ_DIR)/rusthello_mct.o

$(OBJ_DIR)/demandtest_mct.o: demandtest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 demandtest.mct $(OBJ_DIR)/demandtest_mct.o

$(OBJ_DIR)/segvtest_mct.o: segvtest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 segvtest.mct $(OBJ_DIR)/segvtest_mct.o

$(OBJ_DIR)/fuzz_mct.o: fuzz.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 fuzz.mct $(OBJ_DIR)/fuzz_mct.o

$(OBJ_DIR)/iobench_mct.o: iobench.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 iobench.mct $(OBJ_DIR)/iobench_mct.o

$(OBJ_DIR)/permtest_mct.o: permtest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 permtest.mct $(OBJ_DIR)/permtest_mct.o

$(OBJ_DIR)/threaddemo_mct.o: threaddemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 threaddemo.mct $(OBJ_DIR)/threaddemo_mct.o

$(OBJ_DIR)/conddemo_mct.o: conddemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 conddemo.mct $(OBJ_DIR)/conddemo_mct.o

$(OBJ_DIR)/rlimittest_mct.o: rlimittest.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 rlimittest.mct $(OBJ_DIR)/rlimittest_mct.o

$(OBJ_DIR)/bigread_mct.o: bigread.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 bigread.mct $(OBJ_DIR)/bigread_mct.o

$(OBJ_DIR)/looper_mct.o: looper.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 looper.mct $(OBJ_DIR)/looper_mct.o

$(OBJ_DIR)/crashme_mct.o: crashme.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 crashme.mct $(OBJ_DIR)/crashme_mct.o

$(OBJ_DIR)/winman_mct.o: winman.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 winman.mct $(OBJ_DIR)/winman_mct.o

$(OBJ_DIR)/pipegen_mct.o: pipegen.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 pipegen.mct $(OBJ_DIR)/pipegen_mct.o

$(OBJ_DIR)/piperead_mct.o: piperead.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 piperead.mct $(OBJ_DIR)/piperead_mct.o

$(OBJ_DIR)/sigdemo_mct.o: sigdemo.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 sigdemo.mct $(OBJ_DIR)/sigdemo_mct.o

$(OBJ_DIR)/smpstress_mct.o: smpstress.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 smpstress.mct $(OBJ_DIR)/smpstress_mct.o

$(OBJ_DIR)/bgread_mct.o: bgread.mct | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 bgread.mct $(OBJ_DIR)/bgread_mct.o

# (System-blob objects removed in v38.81: doom1.wad / wallpaper.bin /
# music.wav now live on /ext2, loaded on demand — see scripts/seed_ext2.sh
# and src/sys/assets.c. The wallpaper.bin rule below stays: it is the seed
# source for fresh images.)

# ELF demo app: built as a real ELF32 binary (v38.63: ET_DYN PIE at offset
# 0 — the kernel loader applies an ASLR bias) and embedded for VFS injection.
# Depends on the builder script too, so a toolchain change (e.g. ET_EXEC ->
# PIE) forces the app binaries to rebuild.
elfdemo.elf: apps/elfdemo.c scripts/build_elf.py
	python3 scripts/build_elf.py apps/elfdemo.c elfdemo.elf

$(OBJ_DIR)/elfdemo_elf.o: elfdemo.elf | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 elfdemo.elf $(OBJ_DIR)/elfdemo_elf.o

# Sync demo (semaphore + futex test, built as ELF PIE)
syncdemo.elf: apps/syncdemo.c scripts/build_elf.py
	python3 scripts/build_elf.py apps/syncdemo.c syncdemo.elf

$(OBJ_DIR)/syncdemo_elf.o: syncdemo.elf | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 syncdemo.elf $(OBJ_DIR)/syncdemo_elf.o

# UDP test app (validates the UDP syscall API, ELF PIE)
udptest.elf: apps/udptest.c scripts/build_elf.py
	python3 scripts/build_elf.py apps/udptest.c udptest.elf

$(OBJ_DIR)/udptest_elf.o: udptest.elf | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 udptest.elf $(OBJ_DIR)/udptest_elf.o

$(OBJ_DIR)/wallpaper.bin: assets/wallpaper.png
	python3 scripts/build_wallpaper.py assets/wallpaper.png $@

# Q3 source compilation rule (objects only enter the link when MECTOV_Q3=1).
# The Makefile is a prerequisite on purpose: Q3_CFLAGS is not something make's
# dependency tracking can see, so an edited flag would otherwise silently reuse
# objects built with the old one (the v38.99 class of bug).
$(OBJ_DIR)/q3/%.o: $(Q3_DIR)/%.c Makefile | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(Q3_CFLAGS) -c $< -o $@

$(OBJ_DIR)/q3plat/%.o: $(Q3_OUR)/%.c Makefile | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(Q3_CFLAGS) -c $< -o $@

# cm_patch_stack.c #includes the vendored cm_patch.c, which make cannot see
# through, so that dependency is spelled out (v38.109).
$(OBJ_DIR)/q3plat/cm_patch_stack.o: $(Q3_DIR)/qcommon/cm_patch.c

# TinyGL (v38.102): compiled like the Q3 tree — libc names resolve through
# the q3 stub headers (-I$(Q3_OUR)/stubs) to kmalloc-backed shims, plus the
# TinyGL include dirs. TGL_FEATURE_* stay at their defaults (32-bit render).
# v38.116 tried -O2 here for the whole TinyGL tree and MEASURED IT SLOWER —
# the same q3dm1 view, the same build otherwise, gl_ms 17.4 -> 27.1. The GL
# phase is a per-pixel loop (zbuffer/ztriangle) and -O2's unrolling/bloat loses
# more to the i686 register file and the instruction cache than it gains. -O1
# stays, now for a measured reason instead of an inherited one; numbers in
# README.md's v38.116 history row.
TGL_CFLAGS = -m32 -std=gnu99 -ffreestanding -O1 -MMD -MP \
              -I$(Q3_OUR)/stubs -I$(TGL_DIR)/include -I$(TGL_DIR)/src \
              -I$(Q3_OUR) \
              -fno-builtin -fno-pie -fno-pic -march=i686 \
              -DMECTOV_Q3=1 -DNO_DEBUG_OUTPUT -w
# memory.c is EXCLUDED from TGL_SRCS: it defines gl_malloc/gl_free over the
# host malloc, and kernel_shim.c provides those symbols over kmalloc instead.

$(OBJ_DIR)/tgl/src/%.o: $(TGL_DIR)/src/%.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

$(OBJ_DIR)/tgl/kernel_shim.o: $(TGL_DIR)/kernel_shim.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

$(OBJ_DIR)/tgl/q3gl_window.o: $(TGL_DIR)/q3gl_window.c | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -Isrc/include -c $< -o $@

# q3cl_render.c (v38.103): TinyGL backend for the Q3 client's first-person
# arena. Same include shape as q3gl_window.c — it includes only <TGL/gl.h>,
# zbuffer.h and its own header, which the client TU shares.
$(OBJ_DIR)/tgl/q3cl_render.o: $(TGL_DIR)/q3cl_render.c $(TGL_DIR)/q3cl_render.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3world_render.c (v38.108): the .bsp world renderer — textured surfaces from
# the game module's own level (third_party/q3mectov/q3bsp.h is its data
# interface, which is why TGL_CFLAGS carries -I$(Q3_OUR)).
$(OBJ_DIR)/tgl/q3world_render.o: $(TGL_DIR)/q3world_render.c $(TGL_DIR)/q3world_render.h $(Q3_OUR)/q3bsp.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3viewmodel.c (v38.124): id's own weapon view model — a .md3 loader plus the
# pass that draws it, textured through q3world_render's image path (hence both
# headers in the prerequisites).
$(OBJ_DIR)/tgl/q3viewmodel.o: $(TGL_DIR)/q3viewmodel.c $(TGL_DIR)/q3viewmodel.h $(TGL_DIR)/q3world_render.h $(Q3_OUR)/q3bsp.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3hud.c (v38.127): id's own status bar, composited into the finished ZBuffer
# out of the game's own gfx/2d and icons/ pictures (the rasterizer cannot blend
# a 32-bit RGBA picture — its only blend mode is additive), so it needs the
# frame buffer's pixel format and the engine's file reader, and nothing else.
$(OBJ_DIR)/tgl/q3hud.o: $(TGL_DIR)/q3hud.c $(TGL_DIR)/q3hud.h $(Q3_OUR)/q3bsp.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3jpeg.c (v38.111): baseline JPEG decoder for the world texture path — the
# same freestanding rules as the renderer (no libc, fixed point, no 64-bit
# divide), so it compiles under TGL_CFLAGS too.
$(OBJ_DIR)/tgl/q3jpeg.o: $(TGL_DIR)/q3jpeg.c $(TGL_DIR)/q3jpeg.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3sky.c (v38.128): id's own sky — the clip that picks the box sides, the
# camera-centred cloud box and its layers' tcMod animation. Its data interface
# is q3bsp.h's shader stages (hence -I$(Q3_OUR), like q3world_render.c) and its
# GL half is TinyGL's own header.
$(OBJ_DIR)/tgl/q3sky.o: $(TGL_DIR)/q3sky.c $(TGL_DIR)/q3sky.h $(Q3_OUR)/q3bsp.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3tga.c (v38.150): the Targa decoder, shared by the world texture path and
# the 2D UI path. Same freestanding rules as q3jpeg.c.
$(OBJ_DIR)/tgl/q3tga.o: $(TGL_DIR)/q3tga.c $(TGL_DIR)/q3tga.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# q3ui2d.c (v38.150): the 640x480 software 2D surface the official UI draws
# into. It reads pictures through the engine's own FS (q3bsp.h's reader, hence
# -I$(Q3_OUR) like q3world_render.c) and decodes them with q3jpeg/q3tga.
$(OBJ_DIR)/tgl/q3ui2d.o: $(TGL_DIR)/q3ui2d.c $(TGL_DIR)/q3ui2d.h $(TGL_DIR)/q3jpeg.h $(TGL_DIR)/q3tga.h | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	$(CC) $(TGL_CFLAGS) -c $< -o $@

# DOOM source compilation rule
$(OBJ_DIR)/doom/%.o: doom/%.c | $(OBJ_DIR)
	$(CC) $(DOOM_CFLAGS) -c $< -o $@

# Kernel source compilation rule
$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# Auto-dependencies: include the .d files -MMD -MP emitted alongside each
# object so header changes trigger rebuilds (see CFLAGS comment).
-include $(OBJS:.o=.d)

# Module fixtures are embedded like the .mct apps so the boot seeds them to
# /mods without host-side image surgery (v38.175).
$(OBJ_DIR)/mod_hello_o.o: build/mods/hello.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_badsym_o.o: build/mods/badsym.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_badrel_o.o: build/mods/badrel.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_notelf_txt.o: build/mods/notelf.txt | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_noinit_o.o: build/mods/noinit.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_initfail_o.o: build/mods/initfail.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_hugebss_o.o: build/mods/hugebss.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_badreloc_o.o: build/mods/badreloc.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_truncelf_o.o: build/mods/truncelf.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@

myos.bin: $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) -o myos.bin
	# Debloated shipping binary (v38.81): debug info lives in
	# myos.bin.debug (for gdb + the COM2 stub symbols); the multiboot
	# image GRUB loads stays lean. GDB: `gdb myos.bin.debug`.
	objcopy --only-keep-debug myos.bin myos.bin.debug
	objcopy --strip-debug myos.bin

clean:
	rm -rf $(OBJ_DIR) myos.bin myos.bin.debug

# Full clean (run.sh calls this before its rebuild).
clean_all: clean
	rm -f *.mct *.elf

# --- Local test battery (CI parity with .github/workflows/build-boot-test.yml) ---
# `make check` builds kernel + ISO, recreates fresh disk/ext2/fat32 images
# (same as CI), runs every suite in CI order and prints a concise table.
#   make check                full battery (~25 min TCG)
#   make check-quick          fast high-signal subset (~6-8 min)
#   make check CHECK_ARGS=--keep-images   keep current disk images
#   make check CHECK_ARGS=--only=boot     single suite
#   make check CHECK_ARGS=--kvm          include fork/fputest KVM regressions
#                                        (opt-in: some hosts' KVM stalls the qemu32
#                                        machine at AP wake even with /dev/kvm)
ifeq ($(Q3_ENABLED),1)
# v38.105: the Q3 ISO ships real Quake III Arena bytecode, so building it
# implies building qagame.qvm from third_party/q3a with id's own lcc + q3asm.
# v38.150 adds q3ui.qvm next to it — id's classic 1.32 UI module, the official
# main menu (scripts/build_qvm_ui.sh).
QVM_PREREQ = qvm qvm-ui
endif

iso: myos.bin $(QVM_PREREQ)
	@mkdir -p iso/boot/grub
	cp myos.bin iso/boot/
	@printf 'set timeout=0\nset default=0\nmenuentry "Mectov OS" {\n    multiboot /boot/myos.bin\n    boot\n}\n' > iso/boot/grub/grub.cfg
	grub-mkrescue -o mectov.iso iso

check: iso
	python3 scripts/check.py $(CHECK_ARGS)

check-quick: iso
	python3 scripts/check.py --quick $(CHECK_ARGS)

# ioquake3 engine-core suite (v38.99): builds the MECTOV_Q3=1 kernel/ISO
# variant and runs only the q3 regression against it.
check-q3:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3 $(CHECK_ARGS)

# TinyGL gears window (v38.102, Q3 phase 2): same MECTOV_Q3=1 ISO, visual
# test only. `make check-q3tgl` runs both Q3-phase suites.
check-q3tgl:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3gl $(CHECK_ARGS)

# Q3 client loop (v38.103, Q3 phase 3): the same MECTOV_Q3=1 ISO again, this
# time driving the engine's CL_Init/CL_Frame with WM keyboard + captured mouse
# input. `make check-q3play` runs all three Q3-phase suites.
check-q3play:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3play $(CHECK_ARGS)

# Official QVM (v38.105, Q3 phase 5): builds qagame.qvm out of id's own source
# with id's own lcc + q3asm. Standalone — build_qvm.sh is safe to call directly
# and is a no-op when the bytecode is already newer than its inputs.
qvm:
	@bash scripts/build_qvm.sh

# v38.150: id's CLASSIC Quake III Arena 1.32 UI module -> build/vm/q3ui.qvm,
# the official main menu as bytecode, built by id's own lcc + q3asm exactly
# like the game module. Standalone and a no-op when it is already current.
qvm-ui:
	@bash scripts/build_qvm_ui.sh

# The phase-5 suite: the same MECTOV_Q3=1 ISO, running the official game
# module as Quake VM bytecode through id's own interpreter.
check-q3vm:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3vm $(CHECK_ARGS)

# The module's own level, drawn (v38.108, Q3 phase 8): the same session as
# check-q3vm plus the TinyGL window, the map's textures and pixel assertions on
# the rendered frame.
check-q3arena:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3arena $(CHECK_ARGS)

# The retail-map path (v38.111, Q3 phase 9): the suite itself builds a
# synthetic pak0 (build_q3pak.py), stages it through the REAL q3a_data.py
# (shader scripts decide which images exist), seeds a volume from the staged
# tree, and runs `q3arena mectovtest` on the MECTOV_Q3=1 ISO.
check-q3retail:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3retail $(CHECK_ARGS)

# q3dm1, the retail map from the demo's pak0 (v38.132). Not part of `make
# check`: it needs pak0.pk3, which is id Software's data and is not in the
# repo, so the suite skips itself when the map is not staged. Stage it first
# with scripts/q3a_data.py (the README's "Game data" section has the path).
check-q3cull:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3cull $(CHECK_ARGS)

# PVS culling (v38.112, Q3 phase 10): the renderer locates the camera in the
# map's own tree and draws what the map's visibility lump says that leaf can
# see. The suite runs it on mectovvis.bsp — the second map build_test_bsp.py
# writes, two leaves and a real two-cluster PVS — rather than on the arena,
# whose empty visibility lump means "draw everything".
check-q3vis:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3vis $(CHECK_ARGS)

# Exclusive fullscreen present + a pinned pose (v38.119, Q3 phase 11): the game
# takes the present path away from the compositor (`q3arena <map> fullscreen`)
# and can be pinned to an exact camera pose (`@x,y,z,yaw[,pitch]`). The present
# path cannot be seen in the renderer's own pixels, so the suite reads QEMU
# screendumps: the desktop must be GONE while fullscreen owns the screen, and
# back after ESC — which must return to the window rather than quit.
check-q3heavy:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3heavy $(CHECK_ARGS)

# Jump + fire (v38.122, Q3 phase 12): the driver fills cmd.upmove and
# cmd.buttons, so id's own PM_CheckJump and PM_Weapon/FireWeapon chains run
# for real. The suite schedules the actions on a frame grid (`jump=4 fire=3`)
# and asserts the module's own playerState: velocity.z at JUMP_VELOCITY while
# airborne, a landing, and machinegun ammo below its spawn value.
check-q3jump: # DEV-NOTE: no --keep-images by default; pass CHECK_ARGS=--keep-images
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3jump $(CHECK_ARGS)

# The weapon view model (v38.124, Q3 phase 13): the first-person gun is id's
# own .md3 geometry — body, barrel and muzzle flash, textured with the images
# its surfaces name, the flash placed by the tag chain the model carries. The
# suite builds a synthetic model in that format (build_q3pak.py) and stages it
# through the REAL `q3a_data.py --with-viewmodel`, so the loader is provable
# with none of id's data on the machine (CI) and identically on one that has
# the demo pak.
check-q3viewmodel:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3viewmodel $(CHECK_ARGS)

# The status bar (v38.127, Q3 phase 14): the ammo/health/armor fields and the
# FFA score boxes are id's own pictures out of gfx/2d and icons/, composited
# into the 320x240 frame from the module's own playerState. The suite builds a
# synthetic picture set (build_q3pak.py) whose every number field encodes its
# digit in a colour, stages it through the REAL q3a_data.py --with-hud, and
# then DECODES the numbers back off a screendump — so "the HUD shows 100" is a
# pixel assertion about the game's own state, in a no-pak0 CI, and the same
# run with `nohud` proves the frame histogram never saw it.
check-q3hud:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3hud $(CHECK_ARGS)

# The sky (v38.128, Q3 phase 23): the level's sky surfaces choose the sides of
# a camera-centred cloud box, and the shader's own layers (an opaque base plus
# an ADDITIVE one) fill it at `skyparms`' height with their `tcMod`s running.
# The suite builds a second fixture map whose ceiling is that sky, pins the
# camera, and compares two screendumps a minute apart: the world band has to be
# pixel-identical (the level is a function of the pose) while the sky band
# moves (the tcMods read the game clock) — and a `nosky` boot is the control
# where nothing in either band changes.
check-q3sky:
	MECTOV_Q3=1 $(MAKE) iso
	python3 scripts/check.py --keep-images --only q3sky $(CHECK_ARGS)

# The sounds (v38.129, Q3 phase 24) target is GONE with the feature: v38.142
# retired the sound bridge (the game runs silent) and q3snd_test.py with it.
# The target stayed behind and pointed at a script that no longer exists, so
# `make check-q3snd` could only fail at "can't open file" — checked and
# removed in v38.158 rather than left as a trap.
check-virtiogpu:
	$(MAKE) iso
	python3 scripts/check.py --keep-images --only virtiogpu $(CHECK_ARGS)

# Medium write-failure propagation (v38.159, audit report F1). Control mode
# proves a healthy medium still works end to end; inject mode wraps the FAT32
# image in QEMU's blkdebug filter (every write_aio -> EIO) and requires the
# guest to report the refusal instead of reporting success. Two boots; the
# fixture is created/seeded on demand (scripts/wfail_test.py).
check-wfail: iso
	python3 scripts/wfail_test.py --mode control
	python3 scripts/wfail_test.py --mode inject

.PHONY: all all32 clean clean_all check check-quick iso qvm check-wfail \
        check-q3 check-q3tgl check-q3play check-q3vm check-q3arena check-q3retail \
        check-q3vis check-q3heavy check-q3jump check-q3viewmodel check-q3hud \
        check-q3sky check-q3cull check-virtiogpu
