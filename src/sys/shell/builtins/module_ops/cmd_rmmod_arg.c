// src/sys/shell/builtins/module_ops/cmd_rmmod_arg.c — the `rmmod` shell command.
#include "../../shell_internal.h"
#include "../../../../include/module.h"

void cmd_rmmod_arg(void) {
        char* name = cmd_b + 6;   // "rmmod "
        while (*name == ' ') name++;
        int n = strlen(name);
        while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '\n')) name[--n] = '\0';
        if (n == 0) {
            print("usage: rmmod <name>\n", 0x0C);
            return;
        }
        sanitize_path(name);  // both bind/umount path args go through it; so does this one
        if (module_unload(name) == 0) {
            print("rmmod: unloaded ", 0x0A);
            print(name, 0x0A);
            print("\n", 0x0A);
        } else {
            print("rmmod: no such module\n", 0x0C);
        }
}
