#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_memcard.h"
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
#include <SDL.h>
#include <SDL_main.h>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

static int ends_with_ci(const char *s, const char *ext) {
    size_t sl = strlen(s), el = strlen(ext);
    return sl >= el && strcasecmp(s + sl - el, ext) == 0;
}

static int find_largest_disc_bin(const char *dir, char *out, size_t out_sz) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *ent;
    long long best_sz = -1;
    out[0] = '\0';
    while ((ent = readdir(d)) != NULL) {
        if (!ends_with_ci(ent->d_name, ".bin") && !ends_with_ci(ent->d_name, ".img")) continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && st.st_size > best_sz) {
            best_sz = (long long)st.st_size;
            snprintf(out, out_sz, "%s", full);
        }
    }
    closedir(d);
    return best_sz > 0;
}

static int extract_iso_exe(const char *bin_path, const char *iso_name, const char *out_path) {
    FILE *f = fopen(bin_path, "rb");
    if (!f) return -1;
    uint8_t sec[2352];
    fseek(f, 16L * 2352L, SEEK_SET);
    if (fread(sec, 1, 2352, f) != 2352 || memcmp(sec + 24 + 1, "CD001", 5) != 0) {
        fclose(f);
        return -2;
    }
    uint32_t root_lba = 0, root_sz = 0;
    memcpy(&root_lba, sec + 24 + 156 + 2, 4);
    memcpy(&root_sz,  sec + 24 + 156 + 10, 4);
    uint32_t file_lba = 0, file_sz = 0;
    size_t target_len = strlen(iso_name);
    uint32_t sectors = (root_sz + 2047u) / 2048u;
    for (uint32_t s = 0; s < sectors && !file_lba; s++) {
        fseek(f, (long)(root_lba + s) * 2352L, SEEK_SET);
        if (fread(sec, 1, 2352, f) != 2352) break;
        const uint8_t *p = sec + 24;
        uint32_t off = 0;
        while (off < 2048 && p[off] != 0) {
            uint8_t rlen = p[off];
            uint8_t nlen = p[off + 32];
            if (off + rlen > 2048) break;
            char name[64];
            size_t cl = 0;
            for (uint8_t i = 0; i < nlen && cl < 63; i++) {
                char c = (char)p[off + 33 + i];
                if (c == ';') break;
                name[cl++] = c;
            }
            name[cl] = '\0';
            if (cl == target_len && strcasecmp(name, iso_name) == 0) {
                memcpy(&file_lba, p + off + 2, 4);
                memcpy(&file_sz,  p + off + 10, 4);
                break;
            }
            off += rlen;
        }
    }
    if (!file_lba || !file_sz) { fclose(f); return -3; }
    FILE *out = fopen(out_path, "wb");
    if (!out) { fclose(f); return -4; }
    uint32_t left = file_sz, cur = file_lba;
    while (left > 0) {
        fseek(f, (long)cur * 2352L, SEEK_SET);
        if (fread(sec, 1, 2352, f) != 2352) break;
        uint32_t n = left < 2048u ? left : 2048u;
        fwrite(sec + 24, 1, n, out);
        left -= n;
        cur++;
    }
    fclose(out);
    fclose(f);
    return left == 0 ? 0 : -5;
}
#endif

#ifdef BUILD_JPN
extern const PsxFuncEntry ez00_jpn_dispatch[];
extern const size_t ez00_jpn_dispatch_count;
extern const uint32_t ez00_jpn_entry_pc;
#define TGT_DISPATCH       ez00_jpn_dispatch
#define TGT_DISPATCH_COUNT ez00_jpn_dispatch_count
#define TGT_ENTRY_PC       ez00_jpn_entry_pc
#define TGT_TITLE          "KLRS-011: Ehrgeiz (PS1 JPN)"
#else
extern const PsxFuncEntry ez00_dispatch[];
extern const size_t ez00_dispatch_count;
extern const uint32_t ez00_entry_pc;
#define TGT_DISPATCH       ez00_dispatch
#define TGT_DISPATCH_COUNT ez00_dispatch_count
#define TGT_ENTRY_PC       ez00_entry_pc
#define TGT_TITLE          "KLRS-011: Ehrgeiz - God Bless the Ring (PS1 USA)"
#endif

static PsxCpu g_cpu;

#ifdef _WIN32
static DWORD WINAPI headless_watchdog(LPVOID arg) {
    (void)arg;
    Sleep(25000);
    printf("\n[WATCHDOG 25s] ra=0x%08X sp=0x%08X | OTs=%u uploads=%u prims=%u\n",
           g_cpu.r[31], g_cpu.r[29],
           psx_gpu_get_ot_count(), psx_gpu_get_vram_uploads(), psx_gpu_get_prim_count());
    fflush(stdout);
    psx_audio_shutdown();
    psx_gpu_dump_ppm("recomp/build/vram_dump.ppm", "recomp/build/frame_dump.ppm");
    ExitProcess(0);
    return 0;
}
#else
static void *headless_watchdog(void *arg) {
    (void)arg;
    sleep(25);
    psx_audio_shutdown();
    psx_gpu_dump_ppm("recomp/build/vram_dump.ppm", "recomp/build/frame_dump.ppm");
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
    psx_register_dispatch(TGT_DISPATCH, TGT_DISPATCH_COUNT);

    int headless = 0;
    int scale_explicit = 0;
    uint32_t max_frames = 380;
    const char *exe_path = NULL;
    const char *iso_path = NULL;

    PsxDisplayCfg cfg;
    cfg.scale = 2;
    cfg.win_w = 960;
    cfg.win_h = 720;
#ifdef __ANDROID__
    cfg.fullscreen = 1;
#else
    cfg.fullscreen = 0;
#endif
    cfg.aspect_mode = 0;
    cfg.filter_linear = 1;
    cfg.fps_cap = 1;
    cfg.show_fps = 1;
    cfg.title = TGT_TITLE;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) {
            headless = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                max_frames = (uint32_t)atoi(argv[++i]);
            }
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            cfg.scale = atoi(argv[++i]);
            scale_explicit = 1;
        } else if (strcmp(argv[i], "--res") == 0 && i + 1 < argc) {
            int rw = 0, rh = 0;
            if (sscanf(argv[++i], "%dx%d", &rw, &rh) == 2 && rw > 0 && rh > 0) {
                cfg.win_w = rw; cfg.win_h = rh;
            }
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            cfg.fullscreen = 1;
        } else if (strcmp(argv[i], "--aspect") == 0 && i + 1 < argc) {
            cfg.aspect_mode = parse_aspect(argv[++i]);
        } else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            cfg.filter_linear = (strcmp(argv[++i], "nearest") != 0);
        } else if (strcmp(argv[i], "--nofpscap") == 0) {
            cfg.fps_cap = 0;
        } else if (strcmp(argv[i], "--fps") == 0) {
            cfg.show_fps = 1;
        } else if (!exe_path) {
            exe_path = argv[i];
        } else if (!iso_path) {
            iso_path = argv[i];
        }
    }
    if (headless && !scale_explicit) cfg.scale = 1;

#ifdef __ANDROID__
    char auto_exe[1024], auto_bin[1024];
    if (!exe_path) {
        const char *ext = SDL_AndroidGetExternalStoragePath();
        if (ext && find_largest_disc_bin(ext, auto_bin, sizeof(auto_bin))) {
            snprintf(auto_exe, sizeof(auto_exe), "%s/usa_EZ00.EXE", ext);
            struct stat st;
            if (stat(auto_exe, &st) != 0) {
                snprintf(auto_exe, sizeof(auto_exe), "%s/EZ00.EXE", ext);
                if (stat(auto_exe, &st) != 0) {
                    extract_iso_exe(auto_bin, "EZ00.EXE", auto_exe);
                }
            }
            if (stat(auto_exe, &st) == 0) {
                exe_path = auto_exe;
                iso_path = auto_bin;
            }
        }
        if (!exe_path) {
            char msg[1024];
            snprintf(msg, sizeof(msg),
                     "Copy your own Ehrgeiz (USA) PS1 .bin disc image into:\n\n%s\n\nand relaunch. No game data is included with this app.",
                     ext ? ext : "Android/data/com.killersheaven.ehrgeiz/files");
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Ehrgeiz - Disc Image Needed", msg, NULL);
            return 0;
        }
    }
#endif

    printf("=== Ehrgeiz: God Bless the Ring — Native Static Recomp ===\n");
    printf("Registered %zu lifted MIPS R3000A functions (entry PC = 0x%08X)\n",
           TGT_DISPATCH_COUNT, TGT_ENTRY_PC);
    fflush(stdout);

    if (!exe_path) {
        printf("Usage: ehrgeiz_ez00 <EZ00.EXE> <disc.bin> [--headless [frames]] [--scale 1..4] [--res WxH] [--fullscreen] [--aspect 4:3|16:9|stretch] [--filter nearest|linear] [--nofpscap]\n");
        return 0;
    }
    if (iso_path && psx_mount_iso(iso_path) != 0) return 1;
    if (psx_load_exe(cpu, exe_path) != 0) return 1;
#ifdef __ANDROID__
    {
        const char *ext = SDL_AndroidGetExternalStoragePath();
        char mcd_buf[1024];
        if (ext) {
            snprintf(mcd_buf, sizeof(mcd_buf), "%s/mc_slot1.mcd", ext);
            psx_memcard_init(mcd_buf);
        } else {
            psx_memcard_init("mc_slot1.mcd");
        }
    }
#else
    psx_memcard_init("mc_slot1.mcd");
#endif

    psx_win32_configure(&cfg);
    psx_set_headless(headless, max_frames);
    psx_audio_init(headless, headless ? "recomp/build/ehrgeiz_audio_test.wav" : NULL);
    if (headless) {
#ifdef _WIN32
        CreateThread(NULL, 0, headless_watchdog, NULL, 0, NULL);
#else
        pthread_t th; pthread_create(&th, NULL, headless_watchdog, NULL); pthread_detach(th);
#endif
    } else {
        printf("[PSX] Controls: Arrows/WASD=D-Pad | Enter=Start | Z=Cross | X=Circle | C=Square | V=Triangle | Q/E=L1/R1\n");
        printf("[PSX] Hotkeys:  F1=Resolution (1x-4x) | F2=Aspect (4:3/16:9/Stretch) | F3=Filter | F11=Fullscreen | F12=Screenshot | Esc=Quit\n");
        fflush(stdout);
        psx_win32_init(cfg.win_w, cfg.win_h);
    }

    printf("[EZ00] Launching native lifted execution (scale=%dx)...\n", psx_gpu_get_scale());
    fflush(stdout);
    psx_call(cpu, TGT_ENTRY_PC);
    psx_audio_shutdown();
    return 0;
}
