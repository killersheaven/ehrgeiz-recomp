#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_memcard.h"
#include "ps1_tcc.h"
#include "splash/splash_16x9_png.h"
#include "splash/splash_4x3_png.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static PsxCpu g_cpu;
static volatile LONG g_wd_done = 0;

static const PsxTccSym EG_HOOKS[] = {
    { "psx_hle_CdSearchFile",        (const void *)(uintptr_t)psx_hle_CdSearchFile },
    { "psx_hle_CardFirstFile",       (const void *)(uintptr_t)psx_hle_CardFirstFile },
    { "psx_hle_CdRead",              (const void *)(uintptr_t)psx_hle_CdRead },
    { "psx_hle_CdControl",           (const void *)(uintptr_t)psx_hle_CdControl },
    { "psx_hle_CdSync",              (const void *)(uintptr_t)psx_hle_CdSync },
    { "psx_hle_CdSyncCallback",      (const void *)(uintptr_t)psx_hle_CdSyncCallback },
    { "psx_hle_CdReadyCallback",     (const void *)(uintptr_t)psx_hle_CdReadyCallback },
    { "psx_hle_CdGetSector",         (const void *)(uintptr_t)psx_hle_CdGetSector },
    { "psx_hle_CdReadSync",          (const void *)(uintptr_t)psx_hle_CdReadSync },
    { "psx_hle_CdInit",              (const void *)(uintptr_t)psx_hle_CdInit },
    { "psx_hle_ResetGraph",          (const void *)(uintptr_t)psx_hle_ResetGraph },
    { "psx_hle_VSync",               (const void *)(uintptr_t)psx_hle_VSync },
    { "psx_hle_DMACallback",         (const void *)(uintptr_t)psx_hle_DMACallback },
    { "psx_hle_SetGraphDebug",       (const void *)(uintptr_t)psx_hle_SetGraphDebug },
    { "psx_hle_VSyncCallback",       (const void *)(uintptr_t)psx_hle_VSyncCallback },
    { "psx_hle_allbin_open",         (const void *)(uintptr_t)psx_hle_allbin_open },
    { "psx_hle_allbin_seek",         (const void *)(uintptr_t)psx_hle_allbin_seek },
    { "psx_hle_allbin_read",         (const void *)(uintptr_t)psx_hle_allbin_read },
    { "psx_hle_allbin_close",        (const void *)(uintptr_t)psx_hle_allbin_close },
    { "psx_hle_allbin_async_load",   (const void *)(uintptr_t)psx_hle_allbin_async_load },
    { "psx_hle_SsInit",              (const void *)(uintptr_t)psx_hle_SsInit },
    { "psx_hle_SsVabOpenHead",       (const void *)(uintptr_t)psx_hle_SsVabOpenHead },
    { "psx_hle_SsVabTransBody",      (const void *)(uintptr_t)psx_hle_SsVabTransBody },
    { "psx_hle_SsVabTransCompleted", (const void *)(uintptr_t)psx_hle_SsVabTransCompleted },
    { "psx_hle_sprintf",             (const void *)(uintptr_t)psx_hle_sprintf },
    { "psx_gpu_hle_DrawSync",        (const void *)(uintptr_t)psx_gpu_hle_DrawSync },
    { "psx_gpu_hle_ClearImage",      (const void *)(uintptr_t)psx_gpu_hle_ClearImage },
    { "psx_gpu_hle_LoadImage",       (const void *)(uintptr_t)psx_gpu_hle_LoadImage },
    { "psx_gpu_hle_StoreImage",      (const void *)(uintptr_t)psx_gpu_hle_StoreImage },
    { "psx_gpu_hle_MoveImage",       (const void *)(uintptr_t)psx_gpu_hle_MoveImage },
    { "psx_gpu_hle_DrawOTag",        (const void *)(uintptr_t)psx_gpu_hle_DrawOTag },
    { "psx_gpu_hle_PutDrawEnv",      (const void *)(uintptr_t)psx_gpu_hle_PutDrawEnv },
    { "psx_gpu_hle_DrawOTagEnv",     (const void *)(uintptr_t)psx_gpu_hle_DrawOTagEnv },
    { "psx_gpu_hle_PutDispEnv",      (const void *)(uintptr_t)psx_gpu_hle_PutDispEnv },
};

static DWORD WINAPI headless_watchdog(LPVOID p) {
    (void)p;
    for (int i = 0; i < 200; i++) {
        if (InterlockedCompareExchange(&g_wd_done, 0, 0) != 0) return 0;
        Sleep(100);
    }
    fprintf(stderr, "[WIN-BYO] Headless watchdog timeout (20s)\n");
    psx_print_diag();
    fflush(stderr);
    ExitProcess(124);
    return 124;
}

static int file_exists(const char *path) {
    if (!path || !path[0]) return 0;
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static int ends_with_ci(const char *s, const char *ext) {
    size_t sl = strlen(s), el = strlen(ext);
    return sl >= el && _stricmp(s + sl - el, ext) == 0;
}

static int iso_find_file_root(const char *bin_path, const char *iso_name,
                              uint32_t *out_lba, uint32_t *out_sz) {
    FILE *f = fopen(bin_path, "rb");
    if (!f) return 0;
    uint8_t sec[2352];
    if (_fseeki64(f, 16LL * 2352LL, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352 ||
        memcmp(sec + 24 + 1, "CD001", 5) != 0) {
        fclose(f);
        return 0;
    }
    uint32_t root_lba = 0, root_sz = 0;
    memcpy(&root_lba, sec + 24 + 156 + 2, 4);
    memcpy(&root_sz,  sec + 24 + 156 + 10, 4);
    size_t target_len = strlen(iso_name);
    uint32_t sectors = (root_sz + 2047u) / 2048u;
    int found = 0;
    for (uint32_t s = 0; s < sectors && !found; s++) {
        if (_fseeki64(f, (long long)(root_lba + s) * 2352LL, SEEK_SET) != 0) break;
        if (fread(sec, 1, 2352, f) != 2352) break;
        const uint8_t *p = sec + 24;
        uint32_t off = 0;
        while (off < 2048 && p[off] != 0) {
            uint8_t rlen = p[off];
            uint8_t nlen = p[off + 32];
            if (rlen == 0 || off + rlen > 2048) break;
            char name[64];
            size_t cl = 0;
            for (uint8_t i = 0; i < nlen && cl < 63; i++) {
                char c = (char)p[off + 33 + i];
                if (c == ';') break;
                name[cl++] = c;
            }
            name[cl] = '\0';
            if (cl == target_len && _stricmp(name, iso_name) == 0) {
                uint32_t lba = 0, sz = 0;
                memcpy(&lba, p + off + 2, 4);
                memcpy(&sz,  p + off + 10, 4);
                if (out_lba) *out_lba = lba;
                if (out_sz)  *out_sz  = sz;
                found = 1;
                break;
            }
            off += rlen;
        }
    }
    fclose(f);
    return found;
}

static int extract_iso_exe(const char *bin_path, const char *iso_name, const char *out_path) {
    uint32_t lba = 0, sz = 0;
    if (!iso_find_file_root(bin_path, iso_name, &lba, &sz) || sz == 0) return -1;
    FILE *f = fopen(bin_path, "rb");
    if (!f) return -2;
    FILE *out = fopen(out_path, "wb");
    if (!out) { fclose(f); return -3; }
    uint8_t sec[2352];
    uint32_t rem = sz, cur = lba;
    while (rem > 0) {
        if (_fseeki64(f, (long long)cur * 2352LL, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352) break;
        uint32_t chunk = rem > 2048u ? 2048u : rem;
        fwrite(sec + 24, 1, chunk, out);
        rem -= chunk;
        cur++;
    }
    fclose(out);
    fclose(f);
    return rem == 0 ? 0 : -4;
}

static int find_in_dirs(const char *const *dirs, int ndirs, const char *name,
                        char *out, size_t out_sz) {
    for (int i = 0; i < ndirs; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        snprintf(out, out_sz, "%s\\%s", dirs[i], name);
        if (file_exists(out)) return 1;
    }
    out[0] = '\0';
    return 0;
}

static int find_disc_by_marker(const char *const *dirs, int ndirs, const char *marker,
                               char *out, size_t out_sz) {
    long long best_sz = -1;
    out[0] = '\0';
    for (int i = 0; i < ndirs; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        char pat[1080];
        snprintf(pat, sizeof(pat), "%s\\*", dirs[i]);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!ends_with_ci(fd.cFileName, ".bin") && !ends_with_ci(fd.cFileName, ".img")) continue;
            char full[1080];
            snprintf(full, sizeof(full), "%s\\%s", dirs[i], fd.cFileName);
            LARGE_INTEGER li;
            li.LowPart = fd.nFileSizeLow;
            li.HighPart = (LONG)fd.nFileSizeHigh;
            if (li.QuadPart <= 0) continue;
            if (marker) {
                if (!iso_find_file_root(full, marker, NULL, NULL)) continue;
            } else if (li.QuadPart < 16LL * 1024 * 1024) {
                continue;
            }
            if (li.QuadPart > best_sz) {
                best_sz = li.QuadPart;
                snprintf(out, out_sz, "%s", full);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return best_sz > 0;
}

typedef struct {
    const char *label;
    const char *title;
    const char *profile;
    int         is_arcade;
    char        exe_path[1024];
    char        data1_path[1024];
    char        data2_path[1024];
    char        mcd_path[1024];
} GameEntry;

static const char *title_for_profile(const char *profile) {
    if (profile && (strcmp(profile, "ez00_jpn") == 0 || strcmp(profile, "top00_jpn") == 0 ||
                    strcmp(profile, "rpg00_jpn") == 0 || strcmp(profile, "batflg00_jpn") == 0 ||
                    strcmp(profile, "batpnl00_jpn") == 0))
        return "KLRS-011 BYO: Ehrgeiz (PS1 Japan SLPS-01750)";
    if (profile && strcmp(profile, "arcade") == 0)
        return "KLRS-011 BYO: Ehrgeiz Arcade (System 12)";
    return "KLRS-011 BYO: Ehrgeiz (PS1 USA SLUS-00809)";
}

static int detect_versions(const char *exe_dir, const char *cwd, GameEntry *out, int max_out) {
    char d1[1024], d2[1024], d3[1024], d4[1024], d5[1024], d6[1024];
    snprintf(d1, sizeof(d1), "%s\\psx", exe_dir);
    snprintf(d2, sizeof(d2), "%s\\arcade", exe_dir);
    snprintf(d3, sizeof(d3), "%s\\..\\psx", exe_dir);
    snprintf(d4, sizeof(d4), "%s\\..\\arcade", exe_dir);
    snprintf(d5, sizeof(d5), "%s\\psx", cwd);
    snprintf(d6, sizeof(d6), "%s\\arcade", cwd);
    const char *dirs[8] = { exe_dir, d1, d2, d3, d4, cwd, d5, d6 };
    int count = 0;

    if (count < max_out) {
        char bin_p[1024], exe_p[1024];
        int has_bin = find_disc_by_marker(dirs, 8, "SLUS_008.09", bin_p, sizeof(bin_p));
        int has_top = find_in_dirs(dirs, 8, "usa_TOP00.EXE", exe_p, sizeof(exe_p));
        const char *prof = "top00";
        if (!has_bin && has_top) has_bin = find_disc_by_marker(dirs, 8, NULL, bin_p, sizeof(bin_p));
        if (has_bin) {
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s\\usa_TOP00.EXE", exe_dir);
                if (extract_iso_exe(bin_p, "TOP00.EXE", exe_p) == 0 && file_exists(exe_p)) has_top = 1;
            }
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s\\usa_EZ00.EXE", exe_dir);
                if (extract_iso_exe(bin_p, "EZ00.EXE", exe_p) == 0 && file_exists(exe_p)) {
                    has_top = 1; prof = "ez00";
                }
            }
            if (has_top) {
                GameEntry *e = &out[count++];
                memset(e, 0, sizeof(*e));
                e->label = "Ehrgeiz (PS1 USA)";
                e->title = "KLRS-011 BYO: Ehrgeiz (PS1 USA SLUS-00809)";
                e->profile = prof;
                e->is_arcade = 0;
                snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
                snprintf(e->data1_path, sizeof(e->data1_path), "%s", bin_p);
                snprintf(e->mcd_path, sizeof(e->mcd_path), "%s\\mc_usa_slot1.mcd", exe_dir);
            }
        }
    }

    if (count < max_out) {
        char bin_p[1024], exe_p[1024];
        int has_bin = find_disc_by_marker(dirs, 8, "SLPS_017.50", bin_p, sizeof(bin_p));
        int has_top = find_in_dirs(dirs, 8, "jpn_TOP00.EXE", exe_p, sizeof(exe_p));
        const char *prof = "top00_jpn";
        if (has_bin) {
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s\\jpn_TOP00.EXE", exe_dir);
                if (extract_iso_exe(bin_p, "TOP00.EXE", exe_p) == 0 && file_exists(exe_p)) has_top = 1;
            }
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s\\jpn_EZ00.EXE", exe_dir);
                if (extract_iso_exe(bin_p, "EZ00.EXE", exe_p) == 0 && file_exists(exe_p)) {
                    has_top = 1; prof = "ez00_jpn";
                }
            }
            if (has_top) {
                GameEntry *e = &out[count++];
                memset(e, 0, sizeof(*e));
                e->label = "Ehrgeiz (PS1 Japan)";
                e->title = "KLRS-011 BYO: Ehrgeiz (PS1 Japan SLPS-01750)";
                e->profile = prof;
                e->is_arcade = 0;
                snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
                snprintf(e->data1_path, sizeof(e->data1_path), "%s", bin_p);
                snprintf(e->mcd_path, sizeof(e->mcd_path), "%s\\mc_jpn_slot1.mcd", exe_dir);
            }
        }
    }

    char main_p[1024], data_p[1024];
    int has_arc_base = find_in_dirs(dirs, 8, "arcade_eg3_main.exe", main_p, sizeof(main_p)) &&
                       find_in_dirs(dirs, 8, "arcade_data.bin", data_p, sizeof(data_p));
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 8, "arcade_eg3_usa.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG3 (US Ver.3)";
            e->title = "KLRS-011 BYO: Ehrgeiz Arcade (EG3 US)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 8, "arcade_eg2_v2.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG2 (US Ver.2)";
            e->title = "KLRS-011 BYO: Ehrgeiz Arcade (EG2 US Ver.2)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 8, "arcade_eg1_jpn.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG1 (Japan)";
            e->title = "KLRS-011 BYO: Ehrgeiz Arcade (EG1 Japan)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    return count;
}

static int pick_version_interactive(const GameEntry *entries, int count) {
    if (count == 1) return 0;
    printf("Ehrgeiz BYO - Detected versions:\n");
    for (int i = 0; i < count; i++) {
        printf("  [%d] %s\n", i + 1, entries[i].label);
    }
    printf("Select version [1-%d] (default 1): ", count);
    fflush(stdout);
    char line[32] = {0};
    if (!fgets(line, sizeof(line), stdin)) return 0;
    int pick = atoi(line);
    if (pick >= 1 && pick <= count) return pick - 1;
    return 0;
}

int main(int argc, char **argv) {
    const char *profile = NULL;
    const char *exe_path = NULL;
    const char *data1_path = NULL;
    const char *data2_path = NULL;
    const char *mcd_path = NULL;
    const char *wav_path = NULL;
    int headless = 0;
    uint32_t max_frames = 0;
    int scale = 2;
    int filter_linear = 1;
    int fullscreen = 0;
    int fps_cap = 1;
    int test_mode = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) profile = argv[++i];
        else if (strcmp(argv[i], "--exe") == 0 && i + 1 < argc) exe_path = argv[++i];
        else if (strcmp(argv[i], "--data1") == 0 && i + 1 < argc) data1_path = argv[++i];
        else if (strcmp(argv[i], "--data2") == 0 && i + 1 < argc) data2_path = argv[++i];
        else if (strcmp(argv[i], "--mcd") == 0 && i + 1 < argc) mcd_path = argv[++i];
        else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) wav_path = argv[++i];
        else if (strcmp(argv[i], "--headless") == 0 && i + 1 < argc) {
            headless = 1;
            max_frames = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            scale = atoi(argv[++i]);
            if (scale < 1) scale = 1;
            if (scale > 4) scale = 4;
        } else if (strcmp(argv[i], "--nearest") == 0) {
            filter_linear = 0;
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            fullscreen = 1;
        } else if (strcmp(argv[i], "--uncapped") == 0) {
            fps_cap = 0;
        } else if (strcmp(argv[i], "--test-mode") == 0) {
            test_mode = 1;
        }
    }

    GameEntry sel;
    memset(&sel, 0, sizeof(sel));
    int is_arcade = 0;

    if (profile || exe_path) {
        if (!profile || !exe_path || !data1_path) {
            fprintf(stderr, "Usage: ehrgeiz_byo.exe --profile <ez00|ez00_jpn|arcade> --exe <path> --data1 <bin|prg> [--data2 <data.bin>] [--headless <frames>] [--wav <path>]\n");
            return 2;
        }
        is_arcade = (strcmp(profile, "arcade") == 0);
        if (is_arcade && !data2_path) {
            fprintf(stderr, "Arcade profile requires --data2 <arcade_data.bin>\n");
            return 2;
        }
        sel.profile = profile;
        sel.title = title_for_profile(profile);
        sel.is_arcade = is_arcade;
        snprintf(sel.exe_path, sizeof(sel.exe_path), "%s", exe_path);
        snprintf(sel.data1_path, sizeof(sel.data1_path), "%s", data1_path);
        if (data2_path) snprintf(sel.data2_path, sizeof(sel.data2_path), "%s", data2_path);
        if (mcd_path) snprintf(sel.mcd_path, sizeof(sel.mcd_path), "%s", mcd_path);
    } else {
        char exe_dir[1024] = ".", cwd[1024] = ".";
        DWORD len = GetModuleFileNameA(NULL, exe_dir, sizeof(exe_dir) - 1);
        if (len > 0) {
            char *sl = strrchr(exe_dir, '\\');
            if (sl) *sl = '\0';
        }
        GetCurrentDirectoryA(sizeof(cwd) - 1, cwd);

        GameEntry entries[5];
        int count = detect_versions(exe_dir, cwd, entries, 5);
        if (count == 0) {
            const char *msg =
                "100% source-only BYO build (zero game code bundled).\n\n"
                "Place your own Ehrgeiz files next to this executable\n"
                "(or in psx\\ and arcade\\ subfolders):\n"
                "- PS1 USA (SLUS-00809): .bin/.img disc image\n"
                "- PS1 Japan (SLPS-01750): .bin/.img disc image\n"
                "- Arcade EG3/EG2/EG1: arcade_eg3_main.exe, arcade_data.bin, and arcade_eg3_usa.bin / arcade_eg2_v2.bin / arcade_eg1_jpn.bin\n"
                "Optional H8/C352 audio ROMs: eg1vera.11s, eg1wave0.2";
            if (!headless) MessageBoxA(NULL, msg, "Ehrgeiz BYO - Files Needed", MB_ICONINFORMATION | MB_OK);
            else fprintf(stderr, "%s\n", msg);
            return 1;
        }
        int idx = headless ? 0 : pick_version_interactive(entries, count);
        sel = entries[idx];
        is_arcade = sel.is_arcade;
    }

    if (!headless) {
        PsxDisplayCfg cfg;
        cfg.scale = scale;
        cfg.win_w = 960;
        cfg.win_h = 720;
        cfg.fullscreen = fullscreen;
        cfg.aspect_mode = 0;
        cfg.filter_linear = filter_linear;
        cfg.fps_cap = fps_cap;
        cfg.show_fps = 1;
        cfg.title = sel.title;
        psx_win32_configure(&cfg);
        psx_set_headless(0, 0);
        psx_win32_init(cfg.win_w, cfg.win_h);
        psx_win32_show_splash(splash_16x9_png, sizeof(splash_16x9_png),
                              splash_4x3_png, sizeof(splash_4x3_png));
    } else {
        psx_set_headless(1, max_frames);
    }

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    char err[512] = {0};
    PsxTccModule *mod = psx_tcc_compile_exe(sel.exe_path, sel.profile,
                                            EG_HOOKS, sizeof(EG_HOOKS) / sizeof(EG_HOOKS[0]),
                                            err, sizeof(err));
    QueryPerformanceCounter(&t1);
    if (!mod) {
        const char *emsg = err[0] ? err : "Failed to lift/compile executable with TinyCC.";
        fprintf(stderr, "[WIN-BYO] Compile failed: %s\n", emsg);
        if (!headless) MessageBoxA(NULL, emsg, "Ehrgeiz BYO - Compile Error", MB_ICONERROR | MB_OK);
        return 1;
    }
    double dt = (double)(t1.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
    printf("[WIN-BYO] %s lifted+compiled+relocated in %.3fs (%zu funcs, %.2f MB C)\n",
           sel.profile, dt, mod->dispatch_count, (double)mod->lifted_bytes / (1024.0 * 1024.0));
    fflush(stdout);

    PsxCpu *cpu = &g_cpu;
    psx_init(cpu);
    psx_register_dispatch(mod->dispatch, mod->dispatch_count);
    if (is_arcade && test_mode) {
        psx_set_arcade_options(0, 2, 1, NULL);
    }
    if (is_arcade) {
        if (psx_mount_s12_roms(sel.data1_path, sel.data2_path) != 0) {
            fprintf(stderr, "[WIN-BYO] Failed to mount System 12 ROMs.\n");
            psx_tcc_destroy(mod);
            return 3;
        }
    } else if (psx_mount_iso(sel.data1_path) != 0) {
        fprintf(stderr, "[WIN-BYO] Failed to mount PS1 disc image.\n");
        psx_tcc_destroy(mod);
        return 3;
    }
    if (psx_load_exe(cpu, sel.exe_path) != 0) {
        fprintf(stderr, "[WIN-BYO] Failed to load executable.\n");
        psx_tcc_destroy(mod);
        return 4;
    }
    if (!is_arcade && sel.mcd_path[0]) psx_memcard_init(sel.mcd_path);

    psx_audio_init(headless ? 1 : 0, wav_path);
    HANDLE wd = NULL;
    if (headless) {
        InterlockedExchange(&g_wd_done, 0);
        wd = CreateThread(NULL, 0, headless_watchdog, NULL, 0, NULL);
    }

    int is_jpn = (sel.profile && strstr(sel.profile, "_jpn") != NULL);
    for (;;) {
        int swapped = psx_call_with_exec(cpu, mod->entry_pc);
        const char *next_exe = swapped ? psx_get_next_exec() : NULL;
        if (!swapped || !next_exe || is_arcade) break;

        char next_name[64];
        snprintf(next_name, sizeof(next_name), "%s", next_exe);
        psx_clear_next_exec();

        const char *next_prof = NULL;
        if (_stricmp(next_name, "TOP00.EXE") == 0) next_prof = is_jpn ? "top00_jpn" : "top00";
        else if (_stricmp(next_name, "EZ00.EXE") == 0) next_prof = is_jpn ? "ez00_jpn" : "ez00";
        else if (_stricmp(next_name, "RPG00.EXE") == 0) next_prof = is_jpn ? "rpg00_jpn" : "rpg00";
        else if (_stricmp(next_name, "BATFLG00.EXE") == 0) next_prof = is_jpn ? "batflg00_jpn" : "batflg00";
        else if (_stricmp(next_name, "BATPNL00.EXE") == 0) next_prof = is_jpn ? "batpnl00_jpn" : "batpnl00";
        else {
            fprintf(stderr, "[WIN-BYO] Unknown LoadExec target: %s\n", next_name);
            break;
        }
        char out_dir[1024] = ".";
        DWORD olen = GetModuleFileNameA(NULL, out_dir, sizeof(out_dir) - 1);
        if (olen > 0) { char *sl = strrchr(out_dir, '\\'); if (sl) *sl = '\0'; }
        char next_path[1024];
        snprintf(next_path, sizeof(next_path), "%s\\%s_%s", out_dir, is_jpn ? "jpn" : "usa", next_name);
        if (!file_exists(next_path) && extract_iso_exe(sel.data1_path, next_name, next_path) != 0) {
            fprintf(stderr, "[WIN-BYO] Failed to extract %s\n", next_name);
            break;
        }
        psx_tcc_destroy(mod);
        memset(err, 0, sizeof(err));
        mod = psx_tcc_compile_exe(next_path, next_prof,
                                  EG_HOOKS, sizeof(EG_HOOKS) / sizeof(EG_HOOKS[0]),
                                  err, sizeof(err));
        if (!mod) {
            fprintf(stderr, "[WIN-BYO] LoadExec compile failed (%s): %s\n", next_name, err);
            break;
        }
        printf("[WIN-BYO] LoadExec -> %s (%s, entry=0x%08X, %zu funcs)\n",
               next_name, next_prof, mod->entry_pc, mod->dispatch_count);
        fflush(stdout);
        memset(cpu->r, 0, sizeof(cpu->r));
        cpu->hi = 0; cpu->lo = 0; cpu->halted = 0;
        memset(cpu->gte_data, 0, sizeof(cpu->gte_data));
        memset(cpu->gte_ctrl, 0, sizeof(cpu->gte_ctrl));
        memset(cpu->ram, 0, sizeof(cpu->ram));
        psx_register_dispatch(mod->dispatch, mod->dispatch_count);
        if (psx_load_exe(cpu, next_path) != 0) break;
    }

    if (wd) {
        InterlockedExchange(&g_wd_done, 1);
        CloseHandle(wd);
    }
    psx_audio_shutdown();
    if (mod) psx_tcc_destroy(mod);
    printf("[WIN-BYO] %s finished cleanly.\n", sel.profile);
    return 0;
}
