#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_memcard.h"
#include "psx_launcher.h"
#include "ps1_tcc.h"
#include "splash/splash_16x9_png.h"
#include "splash/splash_4x3_png.h"
#include <SDL.h>
#include <SDL_main.h>
#include <dirent.h>
#ifdef __ANDROID__
#include <pthread.h>
#include <android/log.h>
#else
#include "psx_desktop_launcher.h"
#define ANDROID_LOG_INFO SDL_LOG_PRIORITY_INFO
#define ANDROID_LOG_WARN SDL_LOG_PRIORITY_WARN
#define ANDROID_LOG_ERROR SDL_LOG_PRIORITY_ERROR
#define __android_log_print(priority, tag, ...) SDL_LogMessage(SDL_LOG_CATEGORY_APPLICATION, priority, __VA_ARGS__)
#endif
#include <stdint.h>
#include <stdatomic.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static PsxCpu g_cpu;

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

static int file_exists(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int ends_with_ci(const char *s, const char *ext) {
    size_t sl = strlen(s), el = strlen(ext);
    return sl >= el && strcasecmp(s + sl - el, ext) == 0;
}

static int iso_find_file_root(const char *bin_path, const char *iso_name,
                              uint32_t *out_lba, uint32_t *out_sz) {
    FILE *f = fopen(bin_path, "rb");
    if (!f) return 0;
    uint8_t sec[2352];
    if (fseek(f, 16L * 2352L, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352 ||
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
        if (fseek(f, (long)(root_lba + s) * 2352L, SEEK_SET) != 0) break;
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
            if (cl == target_len && strcasecmp(name, iso_name) == 0) {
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
        if (fseek(f, (long)cur * 2352L, SEEK_SET) != 0 || fread(sec, 1, 2352, f) != 2352) break;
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
        snprintf(out, out_sz, "%s/%s", dirs[i], name);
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
        DIR *d = opendir(dirs[i]);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (!ends_with_ci(ent->d_name, ".bin") && !ends_with_ci(ent->d_name, ".img")) continue;
            char full[1024];
            snprintf(full, sizeof(full), "%s/%s", dirs[i], ent->d_name);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) continue;
            if (marker) {
                if (!iso_find_file_root(full, marker, NULL, NULL)) continue;
            } else {
                if (st.st_size < 16LL * 1024 * 1024) continue;
            }
            if ((long long)st.st_size > best_sz) {
                best_sz = (long long)st.st_size;
                snprintf(out, out_sz, "%s", full);
            }
        }
        closedir(d);
    }
    return best_sz > 0;
}

typedef struct GameEntry {
    const char *label;
    const char *title;
    const char *profile;
    int         is_arcade;
    char        exe_path[1024];
    char        data1_path[1024];
    char        data2_path[1024];
    char        mcd_path[1024];
} GameEntry;

static int detect_versions(const char *data_root, const char *ext, GameEntry *out, int max_out) {
    char d_psx[1024], d_arc[1024];
    snprintf(d_psx, sizeof(d_psx), "%s/psx", data_root);
    snprintf(d_arc, sizeof(d_arc), "%s/arcade", data_root);
    const char *dirs[3] = { data_root, d_psx, d_arc };
    int count = 0;

    if (count < max_out) {
        char bin_p[1024], exe_p[1024];
        int has_bin = find_disc_by_marker(dirs, 3, "SLUS_008.09", bin_p, sizeof(bin_p));
        int has_top = find_in_dirs(dirs, 3, "usa_TOP00.EXE", exe_p, sizeof(exe_p));
        const char *prof = "top00";
        if (!has_bin && has_top) has_bin = find_disc_by_marker(dirs, 3, NULL, bin_p, sizeof(bin_p));
        if (has_bin) {
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s/usa_TOP00.EXE", ext);
                if (extract_iso_exe(bin_p, "TOP00.EXE", exe_p) == 0 && file_exists(exe_p)) has_top = 1;
            }
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s/usa_EZ00.EXE", ext);
                if (extract_iso_exe(bin_p, "EZ00.EXE", exe_p) == 0 && file_exists(exe_p)) {
                    has_top = 1;
                    prof = "ez00";
                }
            }
            if (has_top) {
                GameEntry *e = &out[count++];
                memset(e, 0, sizeof(*e));
                e->label = "Ehrgeiz (PS1 USA)";
                e->title = "KLRS-011: Ehrgeiz (PS1 USA SLUS-00809)";
                e->profile = prof;
                e->is_arcade = 0;
                snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
                snprintf(e->data1_path, sizeof(e->data1_path), "%s", bin_p);
                snprintf(e->mcd_path, sizeof(e->mcd_path), "%s/mc_usa_slot1.mcd", ext);
            }
        }
    }

    if (count < max_out) {
        char bin_p[1024], exe_p[1024];
        int has_bin = find_disc_by_marker(dirs, 3, "SLPS_017.50", bin_p, sizeof(bin_p));
        int has_top = find_in_dirs(dirs, 3, "jpn_TOP00.EXE", exe_p, sizeof(exe_p));
        const char *prof = "top00_jpn";
        if (has_bin) {
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s/jpn_TOP00.EXE", ext);
                if (extract_iso_exe(bin_p, "TOP00.EXE", exe_p) == 0 && file_exists(exe_p)) has_top = 1;
            }
            if (!has_top) {
                snprintf(exe_p, sizeof(exe_p), "%s/jpn_EZ00.EXE", ext);
                if (extract_iso_exe(bin_p, "EZ00.EXE", exe_p) == 0 && file_exists(exe_p)) {
                    has_top = 1;
                    prof = "ez00_jpn";
                }
            }
            if (has_top) {
                GameEntry *e = &out[count++];
                memset(e, 0, sizeof(*e));
                e->label = "Ehrgeiz (PS1 Japan)";
                e->title = "KLRS-011: Ehrgeiz (PS1 Japan SLPS-01750)";
                e->profile = prof;
                e->is_arcade = 0;
                snprintf(e->exe_path, sizeof(e->exe_path), "%s", exe_p);
                snprintf(e->data1_path, sizeof(e->data1_path), "%s", bin_p);
                snprintf(e->mcd_path, sizeof(e->mcd_path), "%s/mc_jpn_slot1.mcd", ext);
            }
        }
    }

    char main_p[1024], data_p[1024];
    int has_arc_base = find_in_dirs(dirs, 3, "arcade_eg3_main.exe", main_p, sizeof(main_p)) &&
                       find_in_dirs(dirs, 3, "arcade_data.bin", data_p, sizeof(data_p));
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 3, "arcade_eg3_usa.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG3 (US Ver.3)";
            e->title = "KLRS-011: Ehrgeiz Arcade (EG3 US)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 3, "arcade_eg2_v2.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG2 (US Ver.2)";
            e->title = "KLRS-011: Ehrgeiz Arcade (EG2 US Ver.2)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    if (count < max_out && has_arc_base) {
        char prg_p[1024];
        if (find_in_dirs(dirs, 3, "arcade_eg1_jpn.bin", prg_p, sizeof(prg_p))) {
            GameEntry *e = &out[count++];
            memset(e, 0, sizeof(*e));
            e->label = "Arcade EG1 (Japan)";
            e->title = "KLRS-011: Ehrgeiz Arcade (EG1 Japan)";
            e->profile = "arcade";
            e->is_arcade = 1;
            snprintf(e->exe_path, sizeof(e->exe_path), "%s", main_p);
            snprintf(e->data1_path, sizeof(e->data1_path), "%s", prg_p);
            snprintf(e->data2_path, sizeof(e->data2_path), "%s", data_p);
        }
    }
    return count;
}

static int pick_version(const GameEntry *entries, int count) {
    if (count == 1) return 0;
    SDL_MessageBoxButtonData btns[8];
    for (int i = 0; i < count; i++) {
        btns[i].flags = (i == 0) ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0;
        btns[i].buttonid = i;
        btns[i].text = entries[i].label;
    }
    SDL_MessageBoxData mbd;
    memset(&mbd, 0, sizeof(mbd));
    mbd.flags = SDL_MESSAGEBOX_INFORMATION;
    mbd.title = "Ehrgeiz - Choose Version";
    mbd.message = "Compiles your own game files on-device with TinyCC (zero game code in APK):";
    mbd.numbuttons = count;
    mbd.buttons = btns;
    int picked = -1;
    if (SDL_ShowMessageBox(&mbd, &picked) != 0 || picked < 0 || picked >= count) return -1;
    return picked;
}

static char g_ext_path[1024] = {0};

static void *game_thread_main(void *arg) {
    (void)arg;
#ifdef __ANDROID__
    const char *ext = g_ext_path[0] ? g_ext_path : SDL_AndroidGetExternalStoragePath();
    const char *data_root = ext;
#else
    const char *ext = g_ext_path;
    const char *data_root = g_windows_data_root;
#endif
    if (!ext || !ext[0]) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ehrgeiz",
                                 "External storage path unavailable.", NULL);
        return (void *)(intptr_t)1;
    }

    char cfg_path[1024], nvram_path[1024];
    snprintf(cfg_path, sizeof(cfg_path), "%s/kh_settings.cfg", ext);
    snprintf(nvram_path, sizeof(nvram_path), "%s/s12_nvram.bin", ext);
    PsxLauncherConfig lcfg;
    psx_launcher_load(&lcfg, cfg_path);

    PsxDisplayCfg cfg;
    cfg.scale = lcfg.scale; cfg.win_w = 960; cfg.win_h = 720; cfg.fullscreen = 0;
#ifdef __ANDROID__
    cfg.fullscreen = 1;
#endif
    cfg.aspect_mode = lcfg.aspect_mode; cfg.filter_linear = lcfg.filter_linear;
    cfg.fps_cap = 1; cfg.show_fps = 1;
    cfg.title = "Ehrgeiz";
    psx_win32_configure(&cfg);
    psx_set_headless(0, 0);
    if (psx_win32_init(cfg.win_w, cfg.win_h) != 0) {
        SDL_Delay(150);
        if (psx_win32_init(cfg.win_w, cfg.win_h) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "SDL init failed after retry");
            return (void *)(intptr_t)1;
        }
    }

    GameEntry entries[5];
    int count = detect_versions(data_root, ext, entries, 5);
    const char *labels[5] = {0};
    unsigned ps1_versions = 0;
    for (int i = 0; i < count; i++) {
        labels[i] = entries[i].label;
        if (!entries[i].is_arcade) ps1_versions |= 1u << i;
    }

    psx_sdl_apply_output_mode(lcfg.output_mode);
    psx_win32_show_splash(splash_16x9_png, sizeof(splash_16x9_png),
                          splash_4x3_png, sizeof(splash_4x3_png));

    const char *help =
        "PS1 USA: .BIN/.IMG WITH SLUS_008.09\n"
        "PS1 JPN: .BIN/.IMG WITH SLPS_017.50\n"
        "ARCADE: ARCADE_EG3_MAIN.EXE, ARCADE_DATA.BIN, PRG ROM\n"
        "AUDIO ROMS: EG1VERA.11S, EG1WAVE0.2";
    for (;;) {
        int idx = psx_launcher_run("EHRGEIZ",
                                   "God Bless the Ring",
                                   labels, count, ps1_versions, ext, nvram_path, cfg_path, help, &lcfg);
        if (idx < 0 || idx >= count) break;
        const GameEntry *sel = &entries[idx];
        __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Selected %s (%s)", sel->title, sel->profile);
        psx_launcher_show_status("EHRGEIZ", sel->label, "Compiling on-device with TinyCC...");

        cfg.scale = lcfg.scale; cfg.aspect_mode = lcfg.aspect_mode;
        cfg.filter_linear = lcfg.filter_linear;
        cfg.fps_cap = psx_launcher_effective_fps_cap(&lcfg, !sel->is_arcade);
        cfg.title = sel->title;
        psx_win32_configure(&cfg);
        psx_sdl_set_touch_mode(lcfg.touch_mode);
        psx_sdl_set_bindings(&lcfg.bindings);
        psx_audio_set_options(lcfg.audio_mute, lcfg.master_vol, lcfg.bgm_vol, lcfg.sfx_vol);
        psx_set_arcade_options(lcfg.arc_free_play, lcfg.arc_start_credits, lcfg.arc_test_mode, nvram_path);

        char err[512] = {0};
        PsxTccModule *mod = psx_tcc_compile_exe(sel->exe_path, sel->profile,
                                                EG_HOOKS, sizeof(EG_HOOKS) / sizeof(EG_HOOKS[0]),
                                                err, sizeof(err));
        if (!mod) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Compile failed: %s", err[0] ? err : "(unknown)");
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ehrgeiz - Compile Error",
                                     err[0] ? err : "Failed to lift/compile game executable on-device.", NULL);
            return (void *)(intptr_t)1;
        }
        __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Compiled OK: entry=0x%08X funcs=%zu lifted=%.2f MB",
                            mod->entry_pc, mod->dispatch_count, (double)mod->lifted_bytes / (1024.0 * 1024.0));

        PsxCpu *cpu = &g_cpu;
        psx_init(cpu);
        psx_register_dispatch(mod->dispatch, mod->dispatch_count);
        if (sel->is_arcade) {
            psx_mount_s12_roms(sel->data1_path, sel->data2_path);
        } else if (psx_mount_iso(sel->data1_path) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Failed to mount ISO: %s", sel->data1_path);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ehrgeiz",
                                     "Failed to mount PS1 disc image.", NULL);
            psx_tcc_destroy(mod);
            return (void *)(intptr_t)1;
        }
        if (psx_load_exe(cpu, sel->exe_path) != 0) {
            __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Failed to load EXE: %s", sel->exe_path);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ehrgeiz",
                                     "Failed to load game executable.", NULL);
            psx_tcc_destroy(mod);
            return (void *)(intptr_t)1;
        }
        if (!sel->is_arcade && sel->mcd_path[0]) psx_memcard_init(sel->mcd_path);

        psx_audio_init(0, NULL);
        psx_win32_reset_vblank_clock();
        int is_jpn = (sel->profile && strstr(sel->profile, "_jpn") != NULL);
        int fatal_mod = 0;
        for (;;) {
            __android_log_print(ANDROID_LOG_INFO, "KH_BYO", "Launching %s (entry=0x%08X)", sel->title, mod->entry_pc);
            printf("[ANDROID-BYO] Running %s (entry=0x%08X, funcs=%zu, lifted=%.2f MB)\n",
                   sel->title, mod->entry_pc, mod->dispatch_count, (double)mod->lifted_bytes / (1024.0 * 1024.0));
            fflush(stdout);
#ifdef __ANDROID__
            psx_android_diag_set_active(1);
#endif
            int swapped = psx_call_with_exec(cpu, mod->entry_pc);
#ifdef __ANDROID__
            psx_android_diag_set_active(0);
#endif
            if (swapped != 1) break;
            const char *next_exe = psx_get_next_exec();
            if (!next_exe || sel->is_arcade) break;

            char next_name[64];
            snprintf(next_name, sizeof(next_name), "%s", next_exe);
            psx_clear_next_exec();

            const char *next_prof = NULL;
            const char *status_msg = "Loading module...";
            if (strcasecmp(next_name, "TOP00.EXE") == 0) {
                next_prof = is_jpn ? "top00_jpn" : "top00";
                status_msg = "Returning to Main Menu...";
            } else if (strcasecmp(next_name, "EZ00.EXE") == 0) {
                next_prof = is_jpn ? "ez00_jpn" : "ez00";
                status_msg = "Loading Arcade / VS Mode...";
            } else if (strcasecmp(next_name, "RPG00.EXE") == 0) {
                next_prof = is_jpn ? "rpg00_jpn" : "rpg00";
                status_msg = "Loading Brand New Quest...";
            } else if (strcasecmp(next_name, "BATFLG00.EXE") == 0) {
                next_prof = is_jpn ? "batflg00_jpn" : "batflg00";
                status_msg = "Loading Battle Runner...";
            } else if (strcasecmp(next_name, "BATPNL00.EXE") == 0) {
                next_prof = is_jpn ? "batpnl00_jpn" : "batpnl00";
                status_msg = "Loading Battle Panel...";
            } else {
                __android_log_print(ANDROID_LOG_WARN, "KH_BYO", "Unknown LoadExec target: %s", next_name);
                break;
            }

            psx_launcher_show_status("EHRGEIZ", next_name, status_msg);
            char next_path[1024];
            snprintf(next_path, sizeof(next_path), "%s/%s_%s", ext, is_jpn ? "jpn" : "usa", next_name);
            if (!file_exists(next_path) && extract_iso_exe(sel->data1_path, next_name, next_path) != 0) {
                __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "Failed to extract %s", next_name);
                break;
            }
            psx_tcc_destroy(mod);
            memset(err, 0, sizeof(err));
            mod = psx_tcc_compile_exe(next_path, next_prof,
                                      EG_HOOKS, sizeof(EG_HOOKS) / sizeof(EG_HOOKS[0]),
                                      err, sizeof(err));
            if (!mod) {
                __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "LoadExec compile failed (%s): %s", next_name, err);
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ehrgeiz - Module Load Error",
                                         err[0] ? err : "Failed to compile requested module.", NULL);
                fatal_mod = 1;
                break;
            }
            /* Preserve VRAM, memory card, audio, and ISO handle across LoadExec! */
            memset(cpu->r, 0, sizeof(cpu->r));
            cpu->hi = 0; cpu->lo = 0; cpu->halted = 0;
            memset(cpu->gte_data, 0, sizeof(cpu->gte_data));
            memset(cpu->gte_ctrl, 0, sizeof(cpu->gte_ctrl));
            memset(cpu->ram, 0, sizeof(cpu->ram));
            psx_register_dispatch(mod->dispatch, mod->dispatch_count);
            if (psx_load_exe(cpu, next_path) != 0) {
                __android_log_print(ANDROID_LOG_ERROR, "KH_BYO", "LoadExec load failed: %s", next_path);
                break;
            }
            psx_win32_reset_vblank_clock();
        }
        psx_save_arcade_nvram();
        psx_audio_shutdown();
        if (mod) psx_tcc_destroy(mod);
        if (fatal_mod) return (void *)(intptr_t)1;
        if (psx_return_to_launcher_requested()) {
            psx_clear_return_to_launcher();
            continue;
        }
        break;
    }
    return (void *)(intptr_t)0;
}

#ifdef __ANDROID__
static _Atomic int g_quest_watchdog_stop = 0;
static void *quest_watchdog_main(void *unused) {
    (void)unused;
    uint32_t prev_heartbeat = 0;
    unsigned stalled_seconds = 0;
    while (!atomic_load_explicit(&g_quest_watchdog_stop, memory_order_relaxed)) {
        struct timespec delay = { 1, 0 };
        nanosleep(&delay, NULL);
        if (atomic_load_explicit(&g_quest_watchdog_stop, memory_order_relaxed)) break;
        uint32_t active, heartbeat, call, ra, read;
        psx_android_diag_snapshot(&active, &heartbeat, &call, &ra, &read);
        if (!active || heartbeat != prev_heartbeat) stalled_seconds = 0;
        else if (stalled_seconds < 1000000u) stalled_seconds++;
        prev_heartbeat = heartbeat;
        if (active && stalled_seconds >= 4u) {
            __android_log_print(ANDROID_LOG_INFO, "KH_EHRGEIZ_DIAG",
                "watchdog no_vsync_report_s=%u last_call=0x%08X last_ra=0x%08X last_r32=0x%08X",
                stalled_seconds, call, ra, read);
        }
    }
    return NULL;
}
static void stop_quest_watchdog(pthread_t watchdog, int started) {
    if (started) {
        atomic_store_explicit(&g_quest_watchdog_stop, 1, memory_order_relaxed);
        pthread_join(watchdog, NULL);
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    const char *ext = SDL_AndroidGetExternalStoragePath();
    if (ext && ext[0]) snprintf(g_ext_path, sizeof(g_ext_path), "%s", ext);
    pthread_t watchdog = (pthread_t)0;
    atomic_store_explicit(&g_quest_watchdog_stop, 0, memory_order_relaxed);
    int watchdog_started = pthread_create(&watchdog, NULL, quest_watchdog_main, NULL) == 0;
    pthread_t th;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        pthread_attr_setstacksize(&attr, 32u * 1024u * 1024u);
        if (pthread_create(&th, &attr, game_thread_main, NULL) == 0) {
            void *res = NULL;
            pthread_join(th, &res);
            pthread_attr_destroy(&attr);
            stop_quest_watchdog(watchdog, watchdog_started);
            return (int)(intptr_t)res;
        }
        pthread_attr_destroy(&attr);
    }
    __android_log_print(ANDROID_LOG_WARN, "KH_BYO", "32MB pthread fallback to direct call");
    void *res = game_thread_main(NULL);
    stop_quest_watchdog(watchdog, watchdog_started);
    return (int)(intptr_t)res;
}
#else
int main(int argc, char **argv) {
    return psx_run_windows_launcher(argc, argv, g_ext_path, sizeof(g_ext_path), game_thread_main);
}
#endif
