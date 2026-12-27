# Loadable Kernel Modules (v1) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `insmod`/`rmmod`/`lsmod` load ELF32 relocatable modules into the kernel heap, resolve their symbols against a source-generated kernel export table, and refuse malformed modules by name.

**Architecture:** Modules are `gcc -m32 -c` objects with the kernel's own CFLAGS. The loader (`src/sys/module.c`) validates every table against the file size, copies `SHF_ALLOC` sections into one `kmalloc` block, applies `R_386_32`/`R_386_PC32`, resolves undefined symbols through a `.ksyms` linker section fed by `EXPORT_SYMBOL()`, and calls `mod_init`. Shell builtins wrap it; the gate parses `[MOD]` serial lines because shell `print()` never reaches the serial log.

**Tech Stack:** C99 freestanding i386, NASM-free (no asm changes), GNU ld linker script, Python 3 QEMU harness (QEMU monitor `sendkey`), objcopy binary embedding.

**Spec:** `docs/superpowers/specs/2026-12-27-loadable-kernel-modules-design.md`

## Global Constraints

- Kernel CFLAGS verbatim for module builds: `-m32 -std=gnu99 -ffreestanding -O2 -march=i686 -fno-pie -fno-pic`; `hello.o` adds `-fstack-protector-strong -mstack-protector-guard=global`; `badrel.o` adds `-fPIC` (on purpose). Modules link with nothing.
- Only `R_386_32` and `R_386_PC32` are supported; the type is checked **before** symbol resolution.
- `MODULE_FILE_MAX` = 65536. `MAX_MODULES` = 8. Module name = file basename minus its extension, max 31 chars + NUL.
- Gate evidence is the serial log only. `module.c` writes it with `write_serial_string` (precedent: `src/sys/vfs_mount.c` → `scripts/mount_test.py`). Shell `print()` output is GUI-only and is NOT gate evidence.
- Gate-parsed lines (exact shapes, one `\n` each):
  - `[MOD] <name> loaded base=0x........ size=<dec>`
  - `[MOD] <name> refused: <reason>` — reasons: `already loaded`, `unknown symbol <sym>`, `unsupported relocation`, `not an ELF32 relocatable`, `malformed ELF tables`, `missing file`, `too large`, `no mod_init`, `init returned <n>`
  - `[MOD] <name> unloaded`
  - `[MOD] listing: <n> module(s)` followed by `<n>` rows `[MOD]   <name> base=0x........ size=<dec>`
- No new syscall. No changes to `third_party/`, no resolution change (320×240 untouched).
- Every task ends with `make` at zero warnings and a commit.

## Review Focus

1. A file in `/mods` that is not an ELF32 `ET_REL` object (text, ELF64, truncated ELF) must be refused with the OS alive — the VFS is user-writable and the parser runs Ring 0. Pinned in Task 3 (`malformed ELF tables` row + `notelf.txt` fixture).
2. A well-formed object using relocations the loader does not implement (any `-fPIC` output) must be refused as `unsupported relocation`, not crash or mis-patch. Pinned in Task 3 (`badrel.o` row).
3. A module referencing an undefined symbol must be refused with the symbol named, and a refusal must never leave a half-registered module in `lsmod`. Pinned in Tasks 3–4 (listing-count assertions after every refusal).
4. Loading the same name twice, unloading an unknown name, and unloading twice must be refused cleanly. Pinned in Task 4 (duplicate/unknown rows).
5. A module whose `mod_init` is missing or returns non-zero must not stay registered. Pinned in Task 3 (`no mod_init` and `init returned <n>` refusal paths; the gate's duplicate-load row doubles as the "first load really ran init" control).

---

### Task 1: Export infrastructure (`EXPORT_SYMBOL`, `.ksyms`, linker bounds)

**Files:**
- Create: `src/include/module.h`
- Modify: `linker.ld` (add `.ksyms` inside `.data`, KEEP'd)
- Modify: `src/drivers/serial.c`, `src/sys/mem.c`, `src/sys/stack_chk.c` (one `EXPORT_SYMBOL` line after each definition)

**Interfaces:**
- Consumes: nothing (first task).
- Produces:
  - `typedef struct { const char* name; uintptr_t addr; } ksym_t;`
  - `#define EXPORT_SYMBOL(sym) static const ksym_t __ksym_##sym __attribute__((used, section(".ksyms"))) = { #sym, (uintptr_t)&sym };`
  - linker symbols `__ksym_start` / `__ksym_end` (addresses of the table bounds)
  - declarations later tasks use: `int module_load(const char* path); int module_unload(const char* name); void module_list_print(void); int module_count(void);` and `#define MODULE_FILE_MAX 65536`, `#define MAX_MODULES 8`, `#define MODULE_NAME_MAX 32`.

- [ ] **Step 1: Write `src/include/module.h`**

Header guard `MODULE_H`, include `"types.h"`. Contents: the three defines, `ksym_t`, `EXPORT_SYMBOL`, and the four function declarations above with a one-line comment each stating return convention (`0` ok, `-1` refused — details in the serial line).

- [ ] **Step 2: Add the section to `linker.ld`**

Inside the `.data` block, after the `__initcall_end = .;` line, add:

```ld
        . = ALIGN(4);
        __ksym_start = .;
        KEEP(*(.ksyms))
        __ksym_end = .;
```

- [ ] **Step 3: Add export sites**

`src/drivers/serial.c` after `write_serial_string`: `#include "../include/module.h"` at the top and `EXPORT_SYMBOL(write_serial_string);`. Same pattern in `src/sys/mem.c` for `kmalloc`, `kfree`, `paging_nx_enabled`; in `src/sys/stack_chk.c` for `__stack_chk_guard` (a data symbol — this is what makes the loader prove `STT_OBJECT` resolution) and `__stack_chk_fail`.

- [ ] **Step 4: Verify**

Run: `make clean_all && make 2>&1 | grep -i warning` → no output.
Run: `objdump -t myos.bin.debug | grep -E "__ksym_(start|end)|__ksym_"` → both linker bounds plus 6 `__ksym_<name>` entries.
Run: `readelf -S myos.bin.debug | grep ksyms` → a `.ksyms` section exists.

- [ ] **Step 5: Commit**

```bash
git add src/include/module.h linker.ld src/drivers/serial.c src/sys/mem.c src/sys/stack_chk.c
git commit -m "module: EXPORT_SYMBOL table in a .ksyms linker section"
```

---

### Task 2: Fixtures, build target, and VFS seeding

**Files:**
- Create: `modules/hello/hello.c`, `modules/badsym/bad.c`, `modules/badrel/bad.c`, `modules/notelf/notelf.txt`
- Modify: `Makefile` (`mods` target; 4 `objcopy` embed rules; 4 entries in `OBJS`)
- Modify: `src/sys/vfs.c` (module seeding next to the `apps` seeding block at ~line 600)

**Interfaces:**
- Consumes: Task 1's `module.h` (fixtures do NOT include kernel headers — they declare what they use).
- Produces: `/mods/hello.o`, `/mods/badsym.o`, `/mods/badrel.o`, `/mods/notelf.txt` present in a fresh boot; `build/mods/` host copies for the gate's `readelf` pre-step.

- [ ] **Step 1: Write the fixtures**

`modules/hello/hello.c`: no kernel includes; declare `extern void write_serial_string(const char*); extern void* kmalloc(unsigned); extern void kfree(void*);`; a `noinline` function with an opaque volatile 16-byte buffer written with an opaque volatile bound of 20 (the `stack_chk_self_test()` shape — a plain `char buf[8]` emits no canary at `-O2`, verified); `int mod_init(void)` prints `[MOD] hello: init\n`, kmallocs and frees 64 bytes, returns 0; `int mod_exit(void)` prints `[MOD] hello: exit\n`, returns 0.

`modules/badsym/bad.c`: declares `extern void this_symbol_does_not_exist(void);`, `mod_init` calls it (the linker is never run, so it stays `UND`), returns 0.

`modules/badrel/bad.c`: `extern int k_ext; int mod_init(void) { return k_ext; }` — compiled `-fPIC` it carries GOT-based relocations (GCC 13.3 emits `R_386_GOTPC`/`GOTOFF`/`PLT32`/`GOT32X`; do not attempt to pin which).

`modules/notelf/notelf.txt`: 3 lines of prose.

- [ ] **Step 2: Add the `mods` target and embedding to `Makefile`**

```make
# Loadable kernel modules (v38.175). Built with the kernel's own flags; the
# global-guard model is what makes __stack_chk_guard an undefined symbol.
MOD_CFLAGS = -m32 -std=gnu99 -ffreestanding -O2 -march=i686 -fno-pie -fno-pic -MMD -MP
build/mods/hello.o: modules/hello/hello.c | build/mods
	$(CC) $(MOD_CFLAGS) -fstack-protector-strong -mstack-protector-guard=global -c $< -o $@
build/mods/badsym.o: modules/badsym/bad.c | build/mods
	$(CC) $(MOD_CFLAGS) -c $< -o $@
build/mods/badrel.o: modules/badrel/bad.c | build/mods
	$(CC) $(MOD_CFLAGS) -fPIC -c $< -o $@
build/mods:
	mkdir -p $@
mods: build/mods/hello.o build/mods/badsym.o build/mods/badrel.o modules/notelf/notelf.txt
	cp modules/notelf/notelf.txt build/mods/notelf.txt
```

Add `mods` to the `all32` prerequisites. Add embed rules and `OBJS` entries:

```make
$(OBJ_DIR)/mod_hello_o.o: build/mods/hello.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_badsym_o.o: build/mods/badsym.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_badrel_o.o: build/mods/badrel.o | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
$(OBJ_DIR)/mod_notelf_txt.o: modules/notelf/notelf.txt | $(OBJ_DIR)
	objcopy -I binary -O elf32-i386 -B i386 $< $@
```

Each embed rule must also carry the `.SECONDARY`/`.PRECIOUS` treatment the neighbouring `_mct.o` rules use only if those rules have it (check and match neighbours; do not invent).

- [ ] **Step 3: Seed into the VFS at boot**

In `src/sys/vfs.c`, next to the `apps` dir creation (~line 600), create a `mods` dir the same way and four `vfs_update_file_if_needed` calls: `mods/hello.o`, `mods/badsym.o`, `mods/badrel.o`, `mods/notelf.txt`, using the four `_binary_mod_*` symbols (`extern uint8_t _binary_mod_hello_o_start[];` etc., the exact `_binary_mod_hello_o_start`/`_end` names objcopy generates from the embed object paths).

- [ ] **Step 4: Verify**

Run: `make clean_all && make iso 2>&1 | grep -i warning` → no output.
Run: `readelf -r build/mods/hello.o | grep -c R_386_32` → ≥ 1, and `readelf -s build/mods/hello.o | grep -E "__stack_chk_(guard|fail)"` → both `UND`.
Run: `readelf -r build/mods/badrel.o | awk '{print $3}' | grep '^R_386_' | sort -u` → contains at least one type other than `R_386_32`/`R_386_PC32`.
Run: `python3 scripts/boot_test.py --timeout 240` → PASS (the seeding code must not break boot).

- [ ] **Step 5: Commit**

```bash
git add modules/ Makefile src/sys/vfs.c
git commit -m "module: fixtures, build target, and /mods VFS seeding"
```

---

### Task 3: The loader (`src/sys/module.c`) and the `kmod` gate

**Files:**
- Create: `src/sys/module.c`
- Create: `scripts/kmod_test.py`
- Modify: `scripts/check.py` (one `SUITES` row after `("boot", ...)`)
- Modify: `Makefile` if the wildcard misses `src/sys/module.c` (it does not — `$(wildcard $(SRC_DIR)/sys/*.c)` covers it; verify only)

**Interfaces:**
- Consumes: Task 1 `module.h`; Task 2 fixtures at `/mods/`.
- Produces: `module_load`/`module_unload`/`module_list_print`/`module_count` per `module.h`; serial lines per Global Constraints. Module struct is file-local:

```c
typedef struct {
    char name[MODULE_NAME_MAX];
    uint32_t base, size;
    int (*init)(void);
    int (*exit)(void);
    int in_use;
} module_t;
```

`module_lock` is a plain `spinlock_t` — every access is task context (shell/syscall); nothing in IRQ or another CPU's IRQ path reads the list. Document that choice in a comment.

- [ ] **Step 1: Write the failing gate `scripts/kmod_test.py`**

Copy the QEMU harness block from `scripts/spk_test.py` (lines ~95–170: qemu cmd, `mon_cmd`, login keys, Terminal launch via `terminal_launch.launch_terminal`, click-to-focus). Use `--timeout 300`, `SERIAL_LOG=/tmp/mectov_kmod_serial.log`, `MON_SOCK=/tmp/mectov_kmod_monitor.sock`. Add a `type_line(s)` helper mapping characters to QEMU key names: letters, digits, `spc slash dot ret backspace`; no shift needed for any command below. Pre-step (hard FAIL if the tool is missing, the audit-F6 rule): run `readelf -r -s build/mods/hello.o` and assert `__stack_chk_guard` and `__stack_chk_fail` are `UND` and that every relocation type printed is `R_386_32` or `R_386_PC32`. Then boot, and for each row type the command, wait for its serial needle, and after every refusal assert the CURRENT listing count by typing `lsmod` and matching the latest `[MOD] listing: N`:

| typed | needle(s) |
|---|---|
| `insmod /mods/hello.o` | `[MOD] hello: init` then `[MOD] hello loaded base=` |
| `lsmod` | `[MOD] listing: 1 module(s)` and `[MOD]   hello base=` |
| `rmmod hello` | `[MOD] hello: exit` then `[MOD] hello unloaded` |
| `insmod /mods/hello.o` twice | second line `[MOD] hello refused: already loaded`; listing stays 1 |
| `rmmod hello` then `insmod /mods/badsym.o` | `[MOD] badsym refused: unknown symbol this_symbol_does_not_exist`; listing 0 |
| `insmod /mods/badrel.o` | `[MOD] badrel refused: unsupported relocation`; listing 0 |
| `insmod /mods/notelf.txt` | `[MOD] notelf refused: not an ELF32 relocatable` (or `malformed ELF tables` — the gate accepts exactly one of those two classes for this fixture and asserts which one appeared); listing 0 |
| `insmod /mods/nosuch.o` | `[MOD] nosuch refused: missing file`; listing 0 |
| final | no `[PANIC]`, no `[WATCHDOG]`, `listing: 0 module(s)` |

Print `[OK]`/`[FAIL]` per row; exit 0 only if all passed. Register in `scripts/check.py`:

```python
    # Loadable kernel modules (v38.175): insmod/lsmod/rmmod through the shell,
    # plus the refusal classes a user-writable /mods makes reachable. The gate
    # parses [MOD] serial lines, not shell text (print() is GUI-only).
    ("kmod",             "kmod_test.py",              300),
```

- [ ] **Step 2: Run the gate to verify it fails**

Run: `python3 scripts/kmod_test.py --timeout 300`
Expected: FAIL at the first `[MOD] hello loaded` needle — the shell has no `insmod` yet.

- [ ] **Step 3: Implement `src/sys/module.c`**

`module_load(const char* path)`:

1. Derive `name` from `path` basename minus extension (`MODULE_NAME_MAX`). Read the file: `vfs_read_file(path, staging, MODULE_FILE_MAX)`; `< 0` → `missing file`; `== MODULE_FILE_MAX` → `too large`. `staging = kmalloc(MODULE_FILE_MAX)` first; `kfree` it on every exit path (single out label).
2. Duplicate name in list → `already loaded` (checked under `module_lock` before any allocation).
3. ELF32 headers: define packed `Elf32_Ehdr`/`Elf32_Shdr`/`Elf32_Sym`/`Elf32_Rel` structs locally (copy field layout from `src/sys/loader.c`'s ELF section; do not include loader.c). `EI_MAG`/`ELFCLASS32`/`ELFDATA2LSB`/`ET_REL`/`EM_386` failures → `not an ELF32 relocatable`.
4. Bounds-check every table against the real file size (spec §3 step 3 list) — any violation → `malformed ELF tables`. Every index read goes through a checked accessor; no unchecked `sh_offset` arithmetic.
5. Sum `SHF_ALLOC` section sizes (`SHT_NOBITS` contributes its `sh_size` as zeros) with 4-byte alignment into `total`; `kmalloc(total)`; record each alloc section's base in a file-local array `uintptr_t secbase[SHN_LORESERVE]`-sized bounded by `e_shnum <= 64` (refuse above 64 sections as `malformed ELF tables`); copy contents.
6. Relocations: for each `SHT_REL` whose `sh_info` is an alloc section, each record: **type check first** — not `R_386_32`/`R_386_PC32` → free, `unsupported relocation`. Then resolve `S`: `SHN_UNDEF` → linear scan `__ksym_start..__ksym_end` by name; miss → `unknown symbol <sym>`; `SHN_ABS` → `st_value`; else `secbase[st_shndx] + st_value`. Patch: `R_386_32`: `*(uint32_t*)P = S + A`; `R_386_PC32`: `*(uint32_t*)P = S + A - P`, where `P = secbase[sh_info] + r_offset`.
7. `mod_init`: scan `SHT_SYMTAB` (`sh_link` → strtab) for the name; missing/`SHN_UNDEF` → `no mod_init`. Call it; non-zero → `init returned <n>`, free.
8. Register under `module_lock`; log `[MOD] %s loaded base=0x%08X size=%u`. (`write_serial_hex` for the base — do not invent printf.)

`module_unload(name)`: unknown → `[MOD] <name> refused: no such module` (gate does not parse this one; shell prints its own line) — decide once and keep both consistent; found → call `exit` if non-NULL, clear slot, `kfree(base)`, log `[MOD] %s unloaded`.

`module_list_print()`: log `[MOD] listing: %d module(s)` then per row. Backs `lsmod` in Task 4.

- [ ] **Step 4: Run the gate to verify the loader half passes**

The gate will still fail at `lsmod` (no builtin). Confirm the log shows `[MOD] hello: init` and `[MOD] hello loaded base=` — the loader works; the builtin is Task 4.

- [ ] **Step 5: Commit**

```bash
git add src/sys/module.c scripts/kmod_test.py scripts/check.py
git commit -m "module: ELF32 relocatable loader with named refusals"
```

---

### Task 4: Shell builtins and terminal completion

**Files:**
- Create: `src/sys/shell/builtins/module_ops/cmd_insmod_arg.c`, `cmd_rmmod_arg.c`, `cmd_lsmod.c`
- Modify: `src/sys/shell/shell_internal.h` (3 prototypes next to `cmd_mount`)
- Modify: `src/sys/shell/shell_core.c` (dispatch next to `mount`/`umount`; 3 names in `cmd_list[]`)
- Modify: `apps/terminal.c` (3 names in `builtins[]` at ~line 94)

**Interfaces:**
- Consumes: Task 3's `module_load`/`module_unload`/`module_list_print`.
- Produces: shell commands `insmod <path>`, `rmmod <name>`, `lsmod`.

- [ ] **Step 1: Write the three builtins**

`cmd_insmod_arg.c` follows `cmd_mkdir_arg.c`'s shape exactly: `char* path = cmd_b + 7;` trim trailing spaces, `sanitize_path(path)`, `int r = module_load(path);`, GUI line via `print(...)`/`p_int` (`insmod: <name> loaded` or `insmod: <name> failed (see dmesg)`). `cmd_rmmod_arg.c` same with `+ 6`. `cmd_lsmod.c`: call `module_list_print()` (serial) and mirror a short `print` count line for the GUI.

- [ ] **Step 2: Wire dispatch and completion**

`shell_core.c`: `else if (strncmp(cmd_b, "insmod ", 7) == 0) { cmd_insmod_arg(); }`, same for `rmmod ` / `rmmod` (no-arg → print usage), `else if (strcmp(cmd_b, "lsmod") == 0) { cmd_lsmod(); }`. Add `"insmod","rmmod","lsmod"` to `cmd_list[]`. Add the same three to `apps/terminal.c`'s `builtins[]`.

- [ ] **Step 3: Run the gate to verify it passes**

Run: `make iso && python3 scripts/kmod_test.py --timeout 300`
Expected: every row `[OK]`, exit 0.

- [ ] **Step 4: Run through the battery runner**

Run: `python3 scripts/check.py --only kmod --keep-images`
Expected: `[check] [ 1/ 1] kmod  PASS`.

- [ ] **Step 5: Commit**

```bash
git add src/sys/shell/builtins/module_ops/ src/sys/shell/shell_internal.h src/sys/shell/shell_core.c apps/terminal.c
git commit -m "shell: insmod, rmmod, lsmod"
```

---

### Task 5: CI, docs, version bump, full regression

**Files:**
- Modify: `.github/workflows/build-boot-test.yml` (one `boot-core` step)
- Create: `docs/architecture/modules.md`
- Modify: `docs/README.md` (architecture map row)
- Modify: `README.md` (v38.175 version row)
- Modify: `src/include/version.h` (`OS_VERSION "38.175"` + release block)

**Interfaces:**
- Consumes: Tasks 1–4 complete and the gate green.
- Produces: the release.

- [ ] **Step 1: CI step**

In `boot-core`, after the fuzzer step:

```yaml
      - name: Loadable kernel modules (TCG)
        run: |
          # insmod/lsmod/rmmod plus every refusal class, parsed from the
          # [MOD] serial lines (shell print() is GUI-only).
          python3 scripts/kmod_test.py --timeout 300
```

- [ ] **Step 2: Write `docs/architecture/modules.md`**

Sections: the format (ELF32 `ET_REL`, the two relocation types, why `.o` not `.ko`); the loader walk (validate → bound-check → copy → relocate → init); the export table (`EXPORT_SYMBOL`, `.ksyms`, current six symbols, how to add one); building a module (`make mods`, the exact flags, the canary/global-guard note); limits (no params, no vermagic, no device registration from modules yet, unload safety stated as one-task shell context, no float); the gate and how to replay each refusal by hand in the Terminal.

- [ ] **Step 3: Bookkeeping**

`docs/README.md`: architecture row for modules.md. `src/include/version.h`: release block (what was built, the six refusal classes, the serial-vs-GUI evidence rule, numbers from the gate run) and `OS_VERSION "38.175"`. `README.md`: v38.175 row in the version table, matching the file's existing bilingual style.

- [ ] **Step 4: Full regression**

Run: `make check-quick` → all suites PASS.
Run: `python3 scripts/check.py --only kmod --only boot --keep-images --verbose` → both PASS.

- [ ] **Step 5: Commit**

```bash
git add .github/workflows/build-boot-test.yml docs/architecture/modules.md docs/README.md README.md src/include/version.h
git commit -m "v38.175: loadable kernel modules"
```

---

## Self-Review Notes

- Spec coverage: goals 1–6 → Tasks 4, 1/3, 3, 3, 2/3, 3/4. Non-goals untouched. Docs/CI/version → Task 5. The spec's "Calls made during the builder check" items are pinned: serial evidence (Task 3), bounds-checking (Task 3 step 3.4), relocation-type-first (Task 3 step 3.6), `notelf` fixture (Task 2), canary readelf pre-step (Task 3 step 1), terminal completion (Task 4 step 2).
- Type consistency: `module_load`/`module_unload`/`module_list_print`/`module_count` signatures identical in Tasks 1, 3, 4.
- Gate before loader (Task 3 step 1 before step 3) is the TDD cycle for kernel work here; the step-4 check is the intermediate RED that proves the loader half works before the builtin half exists.
