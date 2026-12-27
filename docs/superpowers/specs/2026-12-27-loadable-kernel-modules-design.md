# Loadable Kernel Modules (v1) — Design

Date: 2026-12-27
Status: proposed
Target release: v38.175

## Intent

Mectov OS boots every driver from a single statically linked image. Linux's
kernel is not interesting because it loads `.ko` files for its own sake; it is
interesting because a driver can be built, shipped and loaded **after** the
kernel was linked, resolved against the kernel's own symbol table at load time.
This release builds that mechanism.

v1 is deliberately the mechanism only. No driver moves out of the kernel, no
device registration happens from a module, no parameters, no autoload. Success
is: a developer compiles `modules/hello/hello.c` on the host with the kernel's
own flags, the resulting ELF32 relocatable object is seeded into the VFS as
`/mods/hello.o`, and `insmod /mods/hello.o` from the shell relocates it into
the kernel heap, calls its `mod_init()`, prints through the kernel's own
`write_serial_string`, and `rmmod hello` reverses it — while a malformed
module is refused with a named reason (six refusal classes, below) and the OS
stays alive.

## Goals

1. `insmod <path>`, `rmmod <name>`, `lsmod` shell builtins.
2. Module format: **ELF32 relocatable** (`gcc -m32 -c` output, `.o`), the same
   object format Linux's `insmod` consumed before `.ko` packaging. The
   extension is `.o` because there is no vermagic, no params, no module
   signing — naming it `.ko` would claim more than the release delivers.
3. Symbol resolution against an **export table generated from the kernel
   source**, not a hand-written list. Export sites sit next to the definition
   (`EXPORT_SYMBOL(fn)`), so a rename breaks the build instead of drifting
   (the `syscall_doc` gate exists for exactly this failure mode in the syscall
   table).
4. Relocation types: `R_386_32` and `R_386_PC32`. Any other type is refused by
   name.
5. A module is one contiguous `kmalloc` block; `rmmod` frees it whole.
6. A gate (`scripts/kmod_test.py`, suite `kmod`) that boots QEMU, drives the
   shell, and proves load/lsmod/unload **and** six refusals: unknown symbol,
   unsupported relocation, duplicate name, non-ELF file, malformed/truncated
   ELF tables, missing file. Every refusal must leave `lsmod` unchanged and
   the guest alive. (Six, not four: the builder check found the non-ELF case
   had no fixture, and that a trusting parser in Ring 0 over a user-writable
   VFS is a trust boundary — see "Validation" below.)

## Non-goals (v1)

- Moving SB16 / RTL8139 / any existing driver into a module.
- Device or net-backend registration from a module (`device_register()` is
  already exported-shaped, but the load-order and probe story deserves its own
  release).
- Module parameters, vermagic, dependency lists, autoload, `modprobe`.
- Per-module W^X. Module code lives in the kernel heap, which is identity
  mapped and executable (all kernel mappings are; NX is applied only to user
  data pages via `paging_nx_enabled()`). Splitting kernel NX is separate work.
- Safe unload while another core executes module text. v1 shell semantics:
  `rmmod` is called from one task; a refcount API exists but starts at 0 and
  nothing increments it yet. Stated limit, not implied safety.
- Float/SSE in modules. The kernel is built `-msoft-float -mno-80387 -mno-sse
  -mno-mmx`; libgcc soft-float helpers would appear as undefined symbols and
  are (correctly) refused by the loader until someone links them in.

## Anti-goals

- A module format that only this test can produce. The build path must be the
  documented one (`make mods` uses the kernel's CFLAGS), not a bespoke encoder.
- A loader that "succeeds" on a module whose relocations it skipped.
- Hiding a failed load. Every refusal returns non-zero, names the reason on
  serial, and leaves the module list unchanged.

## Constraints (verified against the tree)

| Fact | Where |
|---|---|
| Kernel links at fixed 1 MB, `-fno-pie -fno-pic` | `linker.ld`, `Makefile:5` |
| Kernel heap at `KERNEL_HEAP_BASE` (0x01800000), identity mapped, executable | `src/include/mem.h`, `src/sys/mem.c` |
| `kmalloc`/`kfree` exist, 4-byte alignment, magic+canary checked | `src/sys/mem.c:363,429` |
| Kernel stack protector is `-fstack-protector-strong` with a **global** guard | `Makefile:5`, `src/sys/stack_chk.c` |
| Initcall + device registry exist (unused by v1, kept compatible) | `src/include/initcall.h`, `src/include/device.h` |
| Embedded files are seeded to the VFS at boot via `vfs_update_file_if_needed` | `src/sys/vfs.c:600-660` |
| Shell builtins are one dispatch chain + one `cmd_list[]` for completion | `src/sys/shell/shell_core.c:258,690` |
| Builtin sources are picked up by Makefile wildcard | `Makefile` `SRCS` |
| `check.py` recreates `disk.img` per battery; suites get `--timeout` | `scripts/check.py:336` |
| CMake-free build: plain Makefile; version string single-sourced | `src/include/version.h` |

## Design

### 1. Module source and build

```
modules/hello/hello.c        # prints "[MOD] hello: init", kmalloc/kfree probe,
                             # stack-canary shape (see below)
modules/badsym/bad.c         # calls an undefined symbol, must be refused
modules/badrel/bad.c         # built -fPIC; emits GOT-based relocations
modules/notelf/notelf.txt    # plain text; must be refused before parsing
```

- `hello.c` compiles with the kernel CFLAGS verbatim
  (`-m32 -std=gnu99 -ffreestanding -O2 -march=i686 -fno-pie -fno-pic
  -fstack-protector-strong -mstack-protector-guard=global`). The global guard
  model is what makes `__stack_chk_guard` an undefined symbol (plain i386
  `-fstack-protector-strong` uses `%gs:0x14` instead, which this kernel does
  not set up for modules). A plain `char buf[8]` at `-O2` emits **no** canary
  reference — verified — so `hello.c` uses an opaque shape (volatile bound,
  `noinline`) like `stack_chk_self_test()` in `src/sys/stack_chk.c`. That the
  loader must resolve `__stack_chk_guard` (an `STT_OBJECT` export) and
  `__stack_chk_fail` for `hello.o` to load at all is the proof the data export
  path works; the gate additionally runs host `readelf` to assert both are
  `UND` in the fixture, so the fixture cannot silently stop exercising it.
- `badrel` is built `-fPIC` on purpose. Which GOT relocation a GCC emits
  varies by version (13.3 emits `R_386_GOTPC`/`GOTOFF`/`PLT32`/`GOT32X`, no
  `R_386_GOT32`), so the fixture is a GOT-using source, not a pinned type.
- `make mods` compiles all fixtures into `build/mods/` (`hello.o`, `badsym.o`,
  `badrel.o`, `notelf.txt`).
- Every fixture is embedded in the kernel image with the existing
  `objcopy -I binary` pattern (`Makefile:296`) and seeded at boot under
  `/mods/`, so the gate needs no host-side image surgery and a user can
  replay every gate case by hand. All are a few KB; `VFS_DISK_SECTORS`
  headroom is not a concern.

### 2. Export table

New macros in `src/include/module.h`:

```c
typedef struct { const char* name; unsigned int addr; } ksym_t;
#define EXPORT_SYMBOL(sym) \
    static const ksym_t __ksym_##sym \
        __attribute__((used, section(".ksyms"))) = { #sym, (unsigned int)&sym };
```

`linker.ld` gains `__ksym_start` / `__ksym_end` around `KEEP(*(.ksyms))` in
`.data`. `src/sys/module.c` walks that range; lookup is a linear scan (the v1
table is small — a hash is not worth it yet).

Initial exports, placed **next to each definition**:

| Symbol | File | Why |
|---|---|---|
| `write_serial_string` | `src/drivers/serial.c` | module diagnostics |
| `kmalloc`, `kfree` | `src/sys/mem.c` | module-owned memory |
| `__stack_chk_guard`, `__stack_chk_fail` | `src/sys/stack_chk.c` | canary works when the module keeps `-fstack-protector-strong` |
| `paging_nx_enabled` | `src/sys/mem.c` | lets future module mappings ask the same question the kernel does |

`__stack_chk_guard` is a data symbol on purpose: it forces the loader to
handle `STT_OBJECT` exports, not just functions.

### 3. Loader (`src/sys/module.c`)

`int module_load(const char* path)`:

1. **Read and bound.** `vfs_read_file(path, buf, MODULE_FILE_MAX)` into a
   `kmalloc` staging buffer (`MODULE_FILE_MAX` is a new constant in
   `src/include/module.h`, 64 KB — the largest plausible v1 module, and far
   below the 4 MB VFS). A missing file or an oversize one is refused before
   any parsing.
2. **Validate the headers.** `EI_MAG0..3 == 0x7F 'E' 'L' 'F'`,
   `EI_CLASS == ELFCLASS32`, `EI_DATA == ELFDATA2LSB`, `e_type == ET_REL`,
   `e_machine == EM_386`. Every rejection names which check failed.
3. **Bounds-check every table before trusting it** — this is a trust
   boundary: the file lives in a user-writable VFS and the parser runs in
   Ring 0. Checked, each against the staging buffer's real size:
   `e_shentsize == sizeof(Elf32_Shdr)`, `e_shoff + e_shnum * e_shentsize`
   inside the file, every `sh_offset + sh_size` inside the file (or
   `SHT_NOBITS`), `sh_link`/`sh_info` indices in range, each relocation
   section's size a multiple of `sizeof(Elf32_Rel)` and its `sh_info` an
   alloc-section index, every `st_name` inside the string table. A crafted
   or truncated `.o` is a named refusal class, gated by its own fixture.
4. Sum `SHF_ALLOC` sections' sizes with 4-byte alignment into one block size;
   `kmalloc` once; record each section's base in a small local array.
   `SHT_NOBITS` contributes zeros. The 64 KB staging buffer is freed after
   the copy.
5. Copy section contents from the file image.
6. For each `SHT_REL` section targeting an alloc section, loop its
   `Elf32_Rel` records. **Check the relocation type first** (`R_386_32` and
   `R_386_PC32` only), so a GOT-based fixture is refused as "unsupported
   relocation" even when its first record also names an undefined symbol
   (`_GLOBAL_OFFSET_TABLE_`) — the type check must not be masked by a symbol
   lookup. Then resolve the symbol:
   - `st_shndx == SHN_UNDEF` → export-table lookup; miss is a refusal that
     prints the name.
   - `SHN_ABS` → `st_value`.
   - otherwise section base + `st_value` (covers `STT_SECTION`).
   Apply `S + A` / `S + A - P`.
7. Locate `mod_init` in the module's symbol table. Missing → refusal.
   Call it; a non-zero return unloads (free + list unchanged) and reports the
   code.
8. Register `{name, base, size, init, exit}` in the module list under
   `module_lock` (lock discipline follows `docs/kernel-locking.md`; the plan
   picks irqsave vs plain and says why).

`module_unload(name)`: reject unknown; call `mod_exit` if present; unlink;
`kfree`. Refuse if a future refcount is non-zero (field exists, always 0 in
v1, documented).

`module_list_print()` backs `lsmod`: `name size base` one line each, plus a
count line the gate can parse deterministically.

Name = basename of the path with `.o` stripped (Linux takes the module's own
name; v1 has no name string in the object, so the file is the name).

**Where the gate's evidence comes from.** Shell `print()` does not reach the
serial log — in a Ring 3 terminal session it redirects to the terminal's IPC
queue (`src/drivers/vga.c:809`), which is why `mount_test.py` parses lines
`vfs_mount.c` writes with `write_serial_string`. The same rule applies here:
`module.c` emits the machine-readable lines the gate parses —

```
[MOD] <name> loaded base=0x........ size=N
[MOD] <name> refused: <reason>
[MOD] <name> unloaded
[MOD] listing: <n> module(s)
```

— via `write_serial_string`, while the shell builtins keep printing their
human text to the GUI. No dual-write guesswork, no OCR.

### 4. Shell

- `src/sys/shell/builtins/module_ops/cmd_insmod_arg.c`,
  `cmd_rmmod_arg.c`, `cmd_lsmod.c` (picked up by the existing wildcard).
- Dispatch chain additions in `shell_core.c` next to `mount`/`umount`;
  prototypes in `shell_internal.h`; `insmod`, `rmmod`, `lsmod` in `cmd_list[]`
  for tab completion.
- **`apps/terminal.c` carries its own `builtins[]` name list** (line ~94) for
  the Ring 3 terminal's completion — the terminal is what the user and the
  gate actually type into, so the three names go there too (terminal.mct is
  rebuilt and reseeded by the normal `make`/`run.sh` path).
- GUI messages: `insmod: <name> loaded` / `insmod: <name>: <reason>`,
  `lsmod` rows + `rmmod: <name> unloaded` / `rmmod: no module named <name>`.
  The gate does **not** parse these; it parses the `[MOD]` lines `module.c`
  writes to serial (above).

### 5. Gate (`scripts/kmod_test.py`, suite `kmod`)

One boot, login, Terminal (reuse `terminal_launch.py`), commands typed in,
and the **serial log** (the `[MOD]` lines) is the evidence, per the rule
above.

A host pre-step also runs `readelf -r -s build/mods/hello.o` and asserts
`__stack_chk_guard` and `__stack_chk_fail` are `UND` with `R_386_32`/`R_386_PC32`
relocations and that the file carries **no** other relocation type — so the
canary fixture cannot silently stop exercising the data-export path, and the
"only two relocation types" claim is checked against the real fixture.

| Step | Expected serial evidence |
|---|---|
| `insmod /mods/hello.o` | `[MOD] hello: init` then `[MOD] hello loaded base=... size=N` |
| `lsmod` | `[MOD] listing: 1 module(s)` and a `hello` row |
| `rmmod hello` | `[MOD] hello: exit` then `[MOD] hello unloaded` |
| `insmod /mods/hello.o` again, then `rmmod hello` first | second load refused `already loaded`; count back to 0 after |
| `insmod /mods/badsym.o` | `refused:` names the missing symbol; listing still 0 |
| `insmod /mods/badrel.o` | `refused: unsupported relocation`; listing still 0 |
| `insmod /mods/notelf.txt` | `refused:` names the bad magic/class check; listing still 0 |
| `insmod /mods/nosuch.o` | `refused:` names the missing file; listing still 0 |
| final `lsmod` + panic scan | `listing: 0 module(s)`, no `[PANIC]`, no `[WATCHDOG]` |

Every `refused:` line must be followed by the listing count the gate asserts,
so a refusal that half-loaded (freed the block but left a list row, or vice
versa) fails. Exit 0 only if every row passed. Registered in `check.py`
SUITES after `boot` (timeout 300) and CI `boot-core` gets one step, mirroring
`spk_test.py`'s placement.

### 6. Docs and release bookkeeping

- `docs/architecture/modules.md`: loader walk-through, export rules, format
  limits (v1 relocation set, no float, unload safety), how to build a module.
- `docs/README.md` architecture map row.
- README version row `v38.175` (numbers from the gate run), `OS_VERSION`
  bump, `src/include/version.h` block explaining the release.

## What is left to the builder

- Exact section-placement loop internals (one base array on the stack is
  enough; no allocator inside the loader beyond the single module block and
  the bounded staging buffer).
- Lock choice for `module_lock` following `docs/kernel-locking.md` discipline
  (irqsave if anything in IRQ ever reads the list; otherwise a plain spinlock
  is defensible — the plan picks one and says why).
- Error text beyond the `[MOD]` lines and refusal classes named here.
- The exact `MODULE_FILE_MAX` value (spec says 64 KB; the plan may justify a
  different number).

## Calls made during the builder check (recorded, not hidden)

The builder check ran against a replica of the tree and found six gaps; each
was settled here:

1. **Gate evidence path** — shell `print()` never reaches serial (Ring 3
   terminal redirects to IPC); the gate parses `module.c`'s `write_serial_string`
   lines instead. Same precedent as `mount_test.py`/`vfs_mount.c`.
2. **ELF validation depth** — bounds-checking every table is in scope (VFS is
   user-writable, parser runs Ring 0), with its own refusal class. The gate
   includes the non-ELF fixture that Goal #6 previously named but no fixture
   backed.
3. **`badrel` fixture** — GCC 13.3 emits GOT-based relocations but not
   `R_386_GOT32`; the loader checks relocation type before symbol resolution,
   and the gate matches the refusal class, not a toolchain-specific type name.
4. **Missing fixture** — `notelf.txt` added; gate table and Goal #6 agree.
5. **Canary fixture** — plain `char buf[8]` at `-O2` emits no guard reference;
   `hello.c` uses the opaque `stack_chk_self_test()` shape and
   `-mstack-protector-guard=global`, and the gate runs host `readelf` to keep
   it honest. The proof of the data export is that `hello.o` cannot load
   without resolving `__stack_chk_guard`.
6. **Terminal completion** — `apps/terminal.c` has its own builtin-name list;
   the three names go there too.

## Verification

`make check CHECK_ARGS="--only kmod"` locally; CI `boot-core` step; plus the
existing battery is re-run at the end (the release touches `linker.ld`,
`Makefile`, `vfs.c` seeding, `shell_core.c`, which every suite exercises).
