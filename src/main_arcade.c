#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <SDL_main.h>
#endif

extern const PsxFuncEntry arcade_dispatch[];
extern const size_t arcade_dispatch_count;
extern const uint32_t arcade_entry_pc;

static PsxCpu g_cpu;

#ifdef _WIN32
static DWORD WINAPI arcade_watchdog(LPVOID arg) {
    (void)arg;
    for (int i = 0; i < 40; i++) {
        Sleep(500);
        printf("[ARCADE %d] ra=0x%08X sp=0x%08X v0=0x%08X a0=0x%08X | OTs=%u uploads=%u prims=%u\n",
               i, g_cpu.r[31], g_cpu.r[29], g_cpu.r[2], g_cpu.r[4],
               psx_gpu_get_ot_count(), psx_gpu_get_vram_uploads(), psx_gpu_get_prim_count());
        fflush(stdout);
    }
    psx_gpu_dump_ppm("recomp/build/arcade_vram.ppm", "recomp/build/arcade_frame.ppm");
    ExitProcess(0);
    return 0;
}
#else
static void *arcade_watchdog(void *arg) {
    (void)arg;
    sleep(20);
    psx_gpu_dump_ppm("recomp/build/arcade_vram.ppm", "recomp/build/arcade_frame.ppm");
    _exit(0);
    return NULL;
}
#endif

static int parse_aspect(const char *s) {
    if (strcmp(s, "16:9") == 0) return 1;
    if (strcmp(s, "stretch") == 0) return 2;
    return 0;
}

int main(int argc, char **argv) {
    PsxCpu *cpu = &g_cpu;
    psx_init(cpu);
    psx_register_dispatch(arcade_dispatch, arcade_dispatch_count);

    int headless = 0;
    int scale_explicit = 0;
    uint32_t max_frames = 120;
    const char *exe_path = NULL;
    const char *prog_rom = NULL;
    const char *data_rom = NULL;

    PsxDisplayCfg cfg;
    cfg.scale = 2;
    cfg.win_w = 960;
    cfg.win_h = 720;
    cfg.fullscreen = 0;
    cfg.aspect_mode = 0;
    cfg.filter_linear = 1;
    cfg.fps_cap = 1;
    cfg.show_fps = 1;
    cfg.title = "KLRS-011: Ehrgeiz Arcade (EG3/Ver.A)";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                max_frames = (uint32_t)atoi(argv[++i]);
            }
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            cfg.scale = atoi(argv[++i]); scale_explicit = 1;
        } else if (strcmp(argv[i], "--res") == 0 && i + 1 < argc) {
            int rw = 0, rh = 0;
            if (sscanf(argv[++i], "%dx%d", &rw, &rh) == 2 && rw > 0 && rh > 0) { cfg.win_w = rw; cfg.win_h = rh; }
        } else if (strcmp(argv[i], "--fullscreen") == 0) cfg.fullscreen = 1;
        else if (strcmp(argv[i], "--aspect") == 0 && i + 1 < argc) cfg.aspect_mode = parse_aspect(argv[++i]);
        else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) cfg.filter_linear = (strcmp(argv[++i], "nearest") != 0);
        else if (strcmp(argv[i], "--nofpscap") == 0) cfg.fps_cap = 0;
        else if (strcmp(argv[i], "--fps") == 0) cfg.show_fps = 1;
        else if (!exe_path) exe_path = argv[i];
        else if (!prog_rom) prog_rom = argv[i];
        else if (!data_rom) data_rom = argv[i];
    }
    if (headless && !scale_explicit) cfg.scale = 1;

    printf("=== Ehrgeiz Arcade (EG3/Ver.A — Namco System 12) Native Static Recomp ===\n");
    printf("Registered %zu lifted MIPS R3000A functions (entry PC = 0x%08X)\n",
           arcade_dispatch_count, arcade_entry_pc);
    fflush(stdout);

    if (!exe_path) {
        printf("Usage: ehrgeiz_arcade <arcade_eg3_main.exe> <arcade_eg3_usa.bin> <arcade_data.bin> [--headless [frames]] [--scale 1..4]\n");
        return 0;
    }
    psx_mount_s12_roms(prog_rom, data_rom);
    if (psx_load_exe(cpu, exe_path) != 0) return 1;

    psx_win32_configure(&cfg);
    psx_set_headless(headless, max_frames);
    if (headless) {
#ifdef _WIN32
        CreateThread(NULL, 0, arcade_watchdog, NULL, 0, NULL);
#else
        pthread_t th; pthread_create(&th, NULL, arcade_watchdog, NULL); pthread_detach(th);
#endif
    } else {
        psx_win32_init(cfg.win_w, cfg.win_h);
    }

    printf("[ARCADE] Invoking lifted entry point 0x%08X (scale=%dx)...\n", arcade_entry_pc, psx_gpu_get_scale());
    fflush(stdout);
    psx_call(cpu, arcade_entry_pc);
    printf("[ARCADE] Returned cleanly (halted=%d).\n", cpu->halted);
    return 0;
}
