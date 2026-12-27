// src/sys/shell/builtins/module_ops/cmd_lsmod.c — the `lsmod` shell command.
//
// module_list_print() writes the [MOD] listing lines to the serial log (the
// gate parses those); the GUI gets a short count.
#include "../../shell_internal.h"
#include "../../../../include/module.h"

void cmd_lsmod(void) {
        module_list_print();
        p_int(module_count(), 0x0A);
        print(" module(s)\n", 0x0A);
}
