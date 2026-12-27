// src/sys/shell/builtins/module_ops/cmd_insmod_arg.c — the `insmod` shell command.
//
// Evidence for scripts/kmod_test.py comes from module.c's [MOD] serial lines;
// the print() here is the GUI copy only (Ring 3 print() never reaches serial).
#include "../../shell_internal.h"
#include "../../../../include/module.h"

void cmd_insmod_arg(void) {
        char* path = cmd_b + 7;   // "insmod "
        while (*path == ' ') path++;
        int n = strlen(path);
        while (n > 0 && (path[n - 1] == ' ' || path[n - 1] == '\n')) path[--n] = '\0';
        sanitize_path(path);
        if (module_load(path) == 0) {
            print("insmod: loaded ", 0x0A);
            print(path, 0x0A);
            print("\n", 0x0A);
        } else {
            print("insmod: refused (see dmesg)\n", 0x0C);
        }
}
