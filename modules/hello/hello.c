// modules/hello/hello.c — the v1 loadable-kernel-module fixture.
//
// Built by `make mods` with the kernel's own CFLAGS plus
// -fstack-protector-strong -mstack-protector-guard=global, so the object
// carries UND references to __stack_chk_guard (an STT_OBJECT export) and
// __stack_chk_fail. That is the proof the loader's data-symbol path works:
// hello.o cannot load unless both resolve.
//
// No kernel headers: a module declares what it uses, and the loader proves
// the export table actually provides it.
extern void  write_serial_string(const char* s);
extern void* kmalloc(unsigned size);
extern void  kfree(void* p);

// A plain `char buf[8]` at -O2 emits no canary reference (verified); the
// opaque volatile shape, copied from stack_chk_self_test(), does.
__attribute__((noinline)) static void touch_locals(int seed) {
    volatile char buf[16];
    volatile int n = seed & 0x1F;
    volatile char* p = buf;
    for (int i = 0; i < n; i++) p[i] = (char)i;
    (void)p;
}

int mod_init(void) {
    write_serial_string("[MOD] hello: init\n");
    touch_locals(5);

    void* probe = kmalloc(64);
    if (!probe) return 1;
    kfree(probe);
    return 0;
}

int mod_exit(void) {
    write_serial_string("[MOD] hello: exit\n");
    return 0;
}
