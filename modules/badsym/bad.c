// modules/badsym/bad.c — refusal fixture: an undefined symbol the kernel
// does not export. `make mods` compiles only (-c), so the reference stays
// UND and the loader must refuse the module by name.
extern void this_symbol_does_not_exist(void);

int mod_init(void) {
    this_symbol_does_not_exist();
    return 0;
}
