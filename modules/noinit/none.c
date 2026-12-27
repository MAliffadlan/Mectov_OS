// modules/noinit/none.c — refusal fixture: no mod_init in the object.
// The loader must refuse it by name and leave the module list unchanged.
int some_other_entry(void) {
    return 0;
}
