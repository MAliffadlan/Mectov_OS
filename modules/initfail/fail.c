// modules/initfail/fail.c — refusal fixture: mod_init returns 7.
// The loader must free the block, never register the module, and report
// `init returned 7`.
int mod_init(void) {
    return 7;
}
