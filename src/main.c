#include "psx_runtime.h"
#include <stdio.h>

extern const PsxFuncEntry slus_dispatch[];
extern const size_t slus_dispatch_count;
extern const uint32_t slus_entry_pc;

static PsxCpu g_cpu;

int main(int argc, char **argv) {
    PsxCpu *cpu = &g_cpu;
    psx_init(cpu);
    psx_register_dispatch(slus_dispatch, slus_dispatch_count);

    printf("=== Ehrgeiz Static Recomp Harness (SLUS_008.09) ===\n");
    printf("Registered %zu lifted MIPS R3000A functions (entry PC = 0x%08X)\n",
           slus_dispatch_count, slus_entry_pc);
    fflush(stdout);

    if (argc >= 2) {
        if (psx_load_exe(cpu, argv[1]) != 0) {
            return 1;
        }
        printf("[MAIN] Invoking lifted entry point 0x%08X...\n", slus_entry_pc);
        fflush(stdout);
        psx_call(cpu, slus_entry_pc);
        printf("[MAIN] Execution returned (halted=%d).\n", cpu->halted);
    } else {
        printf("Pass path to SLUS_008.09 to run the lifted bootstrap!\n");
    }
    return 0;
}
