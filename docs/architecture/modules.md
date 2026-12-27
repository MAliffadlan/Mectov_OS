# Loadable Kernel Modules (v38.175)

Mectov OS can load code into the kernel **after** the kernel was linked. A
module is an ordinary ELF32 relocatable object (`gcc -m32 -c` output); `insmod`
resolves its undefined symbols against the kernel's own export table and calls
its `mod_init()`. v1 is the mechanism only — no driver ships as a module yet.

---

## The format

A module is an **ELF32 `ET_REL`** object. The extension is `.o`, not `.ko`:
there is no vermagic, no parameters, no signing, and no dependency list, so
calling it `.ko` would claim more than this release implements.

| Property | Value |
|---|---|
| Class / data | `ELFCLASS32`, `ELFDATA2LSB` |
| Type / machine | `ET_REL`, `EM_386` |
| Max file size | `MODULE_FILE_MAX` = 64 KB |
| Max sections | 64 (`MAX_SHDRS`) |
| Relocations | `R_386_32` (S + A) and `R_386_PC32` (S + A − P) only |
| Symbols a module must define | `mod_init` (required), `mod_exit` (optional) |
| Module name | file basename minus extension, ≤ 31 chars |

A module that references any other relocation type — which is what any
`-fPIC` build produces — is refused as `unsupported relocation`. The type is
checked **before** the symbol is resolved: a GOT-based object's first
relocation record usually names `_GLOBAL_OFFSET_TABLE_`, and "unknown symbol"
would be a worse report than "unsupported relocation".

## The loader (`src/sys/module.c`)

`module_load(path)`:

1. Read the file into a 64 KB staging buffer (`vfs_read_file`).
2. Check the ELF header (`EI_MAG`, class, data, `ET_REL`, `EM_386`).
3. **Bounds-check every table** against the file's real size — section
   header table, every section's `sh_offset`/`sh_size`, symbol and relocation
   counts, every `st_name` offset. The file lives in the user-writable VFS and
   this parser runs in Ring 0, so a crafted object is a trust-boundary input,
   not a bug report waiting to happen. Any violation is `malformed ELF tables`.
4. Sum the `SHF_ALLOC` sections into one size, `kmalloc` one block, copy the
   sections in (`SHT_NOBITS` becomes zeros).
5. Apply relocations, resolving undefined symbols through the export table.
6. Find `mod_init`/`mod_exit` in the symbol table, call `mod_init()`.
   A non-zero return frees the block and reports `init returned <n>`.
7. Register `{name, base, size, init, exit}` in the module list.

`module_unload(name)` calls `mod_exit()` if present, unlinks the slot and frees
the block. Loading a duplicate name, unloading an unknown name, a missing file,
and an over-size file are each refused by name.

Module code runs from the kernel heap, which is identity-mapped and executable
(all kernel mappings are; NX is applied only to user data pages). The staging
image is freed before `mod_init()` runs; only the section block is retained.

## The export table

Symbols are exported at their definition site:

```c
#include "../include/module.h"
EXPORT_SYMBOL(kmalloc);
```

`EXPORT_SYMBOL()` places `{name, addr}` in the `.ksyms` section, which
`linker.ld` bounds with `__ksym_start`/`__ksym_end`. The table is generated
from the source that defines each symbol, so a rename breaks the build instead
of leaving a stale hand-written list behind (the same failure mode the
generated syscall table gate exists to prevent).

Currently exported:

| Symbol | Kind | File |
|---|---|---|
| `write_serial_string` | function | `src/drivers/serial.c` |
| `kmalloc`, `kfree` | function | `src/sys/mem.c` |
| `paging_nx_enabled` | function | `src/sys/mem.c` |
| `__stack_chk_guard` | **data** (`STT_OBJECT`) | `src/sys/stack_chk.c` |
| `__stack_chk_fail` | function | `src/sys/stack_chk.c` |

The data export matters: `__stack_chk_guard` is a variable, and resolving it
proves the loader handles `STT_OBJECT` symbols, not just functions. The
shipping fixture (`modules/hello/hello.c`) is compiled with
`-fstack-protector-strong -mstack-protector-guard=global` so it *cannot load*
unless both are resolved. (Plain `-fstack-protector-strong` on i386 GCC uses
`%gs:0x14` — a TLS-relative guard this kernel does not set up for modules.)

To add an export: put `EXPORT_SYMBOL(name);` next to the definition and rebuild.
No list to update, no registration step.

## Building a module

```sh
make mods        # builds build/mods/: hello.o plus the refusal fixtures
                 # (badsym, badrel, noinit, initfail, notelf.txt, and the
                 # crafted hugebss/badreloc/truncelf from gen_bad_modules.py)
```

The fixtures under `modules/` are compiled with the kernel's own flags
(`-m32 -std=gnu99 -ffreestanding -O2 -march=i686 -fno-pie -fno-pic`), plus:

- `hello.o` adds `-fstack-protector-strong -mstack-protector-guard=global`
  (the canary export path — see above);
- `badrel.o` adds `-fPIC` on purpose (emits GOT relocations the loader refuses).

All nine are embedded in the kernel image with `objcopy -I binary` and seeded
to `/mods/` at boot. A module written for a host with the same `gcc -m32`
works the same way: `gcc -m32 -c -O2 -ffreestanding -fno-pie -fno-pic mod.c`
and copy the `.o` to `/mods/`.

```c
// mod.c
extern void write_serial_string(const char* s);
int mod_init(void) { write_serial_string("[MOD] example: init\n"); return 0; }
int mod_exit(void) { write_serial_string("[MOD] example: exit\n"); return 0; }
```

```
msh> insmod /mods/hello.o
insmod: loaded /mods/hello.o
msh> lsmod
1 module(s)
msh> rmmod hello
rmmod: unloaded hello
```

The serial log carries the machine-readable evidence:

```
[MOD] hello: init
[MOD] hello loaded base=0x0180CE58 size=348
[MOD] listing: 1 module(s)
[MOD]   hello base=0x0180CE58 size=348
[MOD] hello: exit
[MOD] hello unloaded
[MOD] <name> refused: <reason>
```

## Refusal classes

| Reason | Trigger |
|---|---|
| `not an ELF32 relocatable` | bad magic, wrong class/data, not `ET_REL`, not `EM_386` |
| `malformed ELF tables` | any table/offset/count outside the file |
| `unsupported relocation` | any relocation type other than `R_386_32`/`R_386_PC32` |
| `unknown symbol <sym>` | an undefined symbol the kernel does not export |
| `no mod_init` | the object defines no `mod_init` |
| `init returned <n>` | `mod_init()` returned non-zero |
| `already loaded` | a module with that name is resident |
| `missing file` | the path does not exist / cannot be read |
| `too large` | file ≥ 64 KB, or no heap for the section block |
| `too many modules` | all `MAX_MODULES` slots are resident or claimed |
| `no such module` | `rmmod` of a name that is not loaded (or is mid-operation) |
| `invalid name` | empty basename or a name longer than 31 characters |

Every refusal leaves the module list unchanged.

## Limits (stated, not implied)

- **No module parameters, vermagic, signing, dependencies, or autoload.**
  `modprobe` does not exist; `insmod` takes a direct path.
- **No device registration from a module.** `device_register()` and the
  `net_backend_t` vtable exist but are not exported yet — a module cannot
  make hardware appear in this release. That is the next release.
- **No per-module W^X.** Module code is executable because the kernel heap is;
  the kernel has no NX split of its own mappings yet.
- **Unload is shell-context only.** Nothing increments a refcount in v1; a
  `rmmod` from the shell is assumed not to race module code. A refcount API
  exists in the plan's non-goals, not in the code.
- **No float/SSE.** `MOD_CFLAGS` carries the kernel's `-msoft-float
  -mno-80387 -mno-sse -mno-mmx`, so `make mods` cannot produce x87/SSE code;
  a hand-built object that does emit it is NOT rejected by the loader — it
  would run on the shared FPU image (the scheduler saves it per task, so the
  state is not corrupted, but a module using SSE in Ring 0 is outside the
  v1 contract). The loader does not scan instructions.

## The gate

`scripts/kmod_test.py` (suite `kmod`, CI `boot-core`) boots the ISO, logs in,
opens the Terminal and types each command, parsing the `[MOD]` serial lines —
not the shell's text, because `print()` in a Ring 3 session redirects to the
terminal's IPC queue (`src/drivers/vga.c`) and never reaches the serial log.

A host pre-step runs `readelf` on `build/mods/hello.o` and asserts the UND
canary exports and the two-relocation-type limit, so the fixture cannot
silently stop exercising the data-export path.

To replay by hand: boot `./run.sh`, log in, open the Terminal, and run the
commands above against `/mods/` (or copy your own `.o` there with the
`debugfs`/VFS injection tools the other suites use).
