// modules/badrel/bad.c — refusal fixture: built -fPIC it carries GOT-based
// relocations (GCC 13.3 emits R_386_GOTPC/GOTOFF/PLT32/GOT32X; which ones is
// deliberately not pinned). The loader checks the relocation TYPE before
// resolving symbols, so the refusal is `unsupported relocation` — not a
// confusing "unknown symbol _GLOBAL_OFFSET_TABLE_".
extern int k_ext;

int mod_init(void) {
    return k_ext;
}
