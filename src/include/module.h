#ifndef MODULE_H
#define MODULE_H

#include "types.h"

// Loadable kernel modules (v38.175).
//
// A module is an ELF32 relocatable object (gcc -m32 -c) carrying one of the
// kernel's exported symbols as an undefined reference. The loader copies its
// SHF_ALLOC sections into one kmalloc block, applies R_386_32/R_386_PC32
// relocations, resolves undefined symbols through the .ksyms table below, and
// calls mod_init(). See docs/architecture/modules.md.
//
// Export table: EXPORT_SYMBOL() places {name, addr} in the .ksyms section,
// which linker.ld bounds with __ksym_start/__ksym_end. The table is generated
// from the source that defines each symbol, so a rename breaks the build
// instead of leaving a stale hand-written list.
#define MODULE_FILE_MAX  65536  // largest module file the loader will read
#define MAX_MODULES      8      // resident modules at once
#define MODULE_NAME_MAX  32     // name is the file basename minus extension

typedef struct {
    const char* name;
    uintptr_t   addr;
} ksym_t;

#define EXPORT_SYMBOL(sym) \
    static const ksym_t __ksym_##sym \
        __attribute__((used, section(".ksyms"))) = { #sym, (uintptr_t)&sym }

// Load the ELF32 relocatable object at `path` (a VFS path). Returns 0 on
// success; -1 when refused (the reason is in the [MOD] serial line).
int  module_load(const char* path);

// Unload the named module (calls mod_exit first). Returns 0 on success;
// -1 when no module by that name is loaded.
int  module_unload(const char* name);

// Write the module list to the serial log:
//   [MOD] listing: <n> module(s)
//   [MOD]   <name> base=0x........ size=<dec>     (one per module)
void module_list_print(void);

// Number of resident modules.
int  module_count(void);

#endif
