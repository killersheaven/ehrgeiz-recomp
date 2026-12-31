#include "kh_game_folder.h"
#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_c352.h"
#include "psx_h8.h"
#include "psx_mdec.h"
#include "psx_memcard.h"
#ifdef PSX_USE_SDL
#include "psx_launcher.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <ctype.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <stdatomic.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

static uint32_t g_psx_rand_seed = 1u;
static void psx_quest_timer_reset(void);

void psx_dump_ppm_rel(const char *vram_name, const char *frame_name) {
    char vbuf[1024];
    char fbuf[1024];
#ifdef _WIN32
    char dir[768];
    DWORD n = GetModuleFileNameA(NULL, dir, (DWORD)sizeof(dir));
    if (n > 0 && n < sizeof(dir)) {
        char *sep = strrchr(dir, '\\');
        char *sep2 = strrchr(dir, '/');
        if (sep2 && (!sep || sep2 > sep)) sep = sep2;
        if (sep) *(sep + 1) = '\0';
        else dir[0] = '\0';
        snprintf(vbuf, sizeof(vbuf), "%s%s", dir, vram_name);
        snprintf(fbuf, sizeof(fbuf), "%s%s", dir, frame_name);
        psx_gpu_dump_ppm(vbuf, fbuf);
        return;
    }
#endif
    snprintf(vbuf, sizeof(vbuf), "recomp/build/%s", vram_name);
    snprintf(fbuf, sizeof(fbuf), "recomp/build/%s", frame_name);
    psx_gpu_dump_ppm(vbuf, fbuf);
}

static const PsxFuncEntry *g_dispatch_table = NULL;
static size_t g_dispatch_count = 0;
static FILE *g_iso_file = NULL;
static uint8_t *g_s12_prog_rom = NULL;  /* 4 MB System 12 Program ROM @ 0x1FC00000 */
static size_t   g_s12_prog_size = 0;
static uint8_t *g_s12_data_rom = NULL;  /* 28 MB System 12 Data ROM @ 0x1F080000 (banked) */
static size_t   g_s12_data_size = 0;
static uint32_t g_s12_rom_bank = 0;
static uint8_t  g_s12_h8_ram[128 * 1024]; /* H8/3002 Shared Dual-Port RAM @ 0x1F000000 */
static uint8_t  g_s12_nvram[64 * 1024];   /* NVRAM/EEPROM @ 0x1F140000 */
static int      g_arc_free_play = 0;
static int      g_arc_start_credits = 0;
static int      g_arc_test_mode = 0;
static int      g_arc_credits_applied = 0;
static int      g_arc_nvram_dirty = 0;
static char     g_arc_nvram_path[1024] = {0};

void psx_set_arcade_options(int free_play, int start_credits, int test_mode, const char *nvram_path) {
    g_arc_free_play = free_play ? 1 : 0;
    g_arc_start_credits = start_credits < 0 ? 0 : (start_credits > 99 ? 99 : start_credits);
    g_arc_test_mode = test_mode ? 1 : 0;
    g_arc_credits_applied = 0;
    if (nvram_path && nvram_path[0]) {
        snprintf(g_arc_nvram_path, sizeof(g_arc_nvram_path), "%s", nvram_path);
    } else {
        g_arc_nvram_path[0] = '\0';
    }
}

void psx_save_arcade_nvram(void) {
    if (!g_s12_prog_rom || !g_arc_nvram_path[0] || !g_arc_nvram_dirty) return;
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_arc_nvram_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    size_t w = fwrite(g_s12_nvram, 1, sizeof(g_s12_nvram), f);
    fflush(f);
    fclose(f);
    if (w == sizeof(g_s12_nvram)) {
        remove(g_arc_nvram_path);
        rename(tmp, g_arc_nvram_path);
        g_arc_nvram_dirty = 0;
    } else {
        remove(tmp);
    }
}
static uint32_t g_next_event_id = 0xF1000001u;
static uint32_t g_vblank_counter = 0;
static uint64_t g_last_vsync_tick = 0;
static uint64_t g_last_audio_tick = 0;
static uint16_t g_timer1 = 0; /* PS1 Root Counter 1 (0x1F801110) */
static uint16_t g_timer1_base = 0;
static uint64_t g_timer1_t0_us = 0;
static uint16_t g_timer1_last_val = 0;
static uint32_t g_timer1_spin = 0;

static int      g_headless = 0;

static uint16_t psx_read_timer1(void) {
    if (!g_headless && psx_win32_is_fps_capped()) {
        uint64_t now_us = psx_win32_now_us();
        if (g_timer1_t0_us == 0) g_timer1_t0_us = now_us;
        uint64_t dt_us = (now_us >= g_timer1_t0_us) ? (now_us - g_timer1_t0_us) : 0;
        uint64_t hblanks = (dt_us * 1573427ULL) / 100000000ULL;
        uint16_t val = (uint16_t)((g_timer1_base + hblanks) & 0xFFFFu);
        if (val == g_timer1_last_val) {
            if (++g_timer1_spin >= 16u) {
                g_timer1_spin = 0;
                psx_win32_sleep_ms(1);
            }
        } else {
            g_timer1_last_val = val;
            g_timer1_spin = 0;
        }
        return val;
    }
    return (uint16_t)(++g_timer1 & 0x1FFu);
}

static void psx_write_timer1(uint16_t val) {
    g_timer1 = val;
    g_timer1_base = val;
    g_timer1_last_val = val;
    g_timer1_spin = 0;
    g_timer1_t0_us = g_headless ? 0 : psx_win32_now_us();
}
static uint32_t g_call_count = 0;
static uint16_t g_vram[1024 * 512]; /* 1 MB PSX VRAM (1024x512x16bpp) */
static uint32_t g_gpu_otag_count = 0;
static uint32_t g_gpu_loadimg_count = 0;
static uint32_t g_gpu_cb_log = 0;
static uint32_t g_drawsync_cb = 0;
static uint32_t g_headless_max_frames = 0;
static uint16_t g_pad1_override = 0;
static uint32_t g_allbin_base_lba = 1212u;
static uint32_t g_ps1_allbin_tbl  = 0x800E5B98u;
static uint32_t g_ps1_allbin_id   = 0x80101270u;
static uint32_t g_ps1_allbin_pos  = 0x80101284u;
static uint32_t g_ps1_lzss_gp_off = 0x050Cu;
static uint32_t g_ps1_lzss_read   = 0x8006DD8Cu;
static uint32_t g_ps1_pad_raw     = 0x801F9750u;
static uint32_t g_ps1_pad_gp0     = 0x0A64u;
static uint32_t g_ps1_pad_gp1     = 0x0A6Cu;
static uint32_t g_ps1_pad_gp2     = 0x0A70u;
static uint32_t g_ps1_gpu_cb      = 0x800ECF44u;
static uint32_t g_ps1_gpu_max_w   = 0x800ED1E8u;
static uint32_t g_ps1_cd_poll     = 0;
static uint32_t g_ps1_cd_poll_cnt = 0;
static uint32_t g_ps1_vblank_poll = 0;
static uint32_t g_ps1_vb_poll_cnt = 0;
static uint32_t g_ps1_str_poll    = 0;
static uint32_t g_ps1_str_poll_cnt = 0;
#ifdef __ANDROID__
static _Atomic uint32_t g_diag_last_call = 0;
static _Atomic uint32_t g_diag_last_r32 = 0;
static _Atomic uint32_t g_diag_last_ra = 0;
static _Atomic uint32_t g_diag_heartbeat = 0;
static _Atomic uint32_t g_diag_guest_active = 0;

void psx_android_diag_set_active(int active) {
    atomic_store_explicit(&g_diag_guest_active, active != 0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_diag_heartbeat, 1u, memory_order_relaxed);
}
void psx_android_diag_snapshot(uint32_t *active, uint32_t *heartbeat,
                               uint32_t *last_call, uint32_t *last_ra, uint32_t *last_r32) {
    *active = atomic_load_explicit(&g_diag_guest_active, memory_order_relaxed);
    *heartbeat = atomic_load_explicit(&g_diag_heartbeat, memory_order_relaxed);
    *last_call = atomic_load_explicit(&g_diag_last_call, memory_order_relaxed);
    *last_ra = atomic_load_explicit(&g_diag_last_ra, memory_order_relaxed);
    *last_r32 = atomic_load_explicit(&g_diag_last_r32, memory_order_relaxed);
}
#else
static volatile uint32_t g_diag_last_call = 0;
static volatile uint32_t g_diag_last_r32 = 0;
#endif
static int      g_is_ps1_jpn      = 0;
static int      g_is_ez00         = 1;
static int      g_exe_swap_count  = 0;
static uint32_t g_bios_pad_buf1   = 0;
static uint32_t g_bios_pad_buf2   = 0;
static char     g_next_exec_name[64] = {0};
static jmp_buf  g_exec_jmp;
static int      g_exec_jmp_active    = 0;
static int      g_return_to_launcher = 0;

/* State reset across relaunches (promoted from function-local statics & later globals) */
static uint32_t g_cd_cur_lba = 0;
static uint32_t g_allbin_stream_id = 0;
static uint32_t g_allbin_stream_lba = 0;
static uint32_t g_allbin_stream_size = 0;
static uint32_t g_allbin_stream_pos = 0;
static uint32_t g_cd_sync_cb = 0;
static uint32_t g_cd_ready_cb = 0;
static int      g_cd_reading = 0;
static int      g_cd_in_read_pump = 0;
static uint32_t g_cd_data_generation = 0;
static int      g_cd_event_header_read = 0;
static uint8_t  g_cd_last_raw_sec[2352];
static int      g_cd_have_raw_sec = 0;
static uint32_t g_cd_last_raw_lba = 0xFFFFFFFFu;
static uint32_t g_vsync_cb = 0;
static uint32_t g_dpcr = 0x07654321u;
static uint32_t g_dicr = 0u;
static uint32_t g_dma_cb[7] = {0};
static uint8_t  g_cd_mode = 0u;
static int      g_cd_str_streaming = 0;
static uint8_t  g_cd_dma_buf[2352];
static uint32_t g_cd_dma_pos = sizeof(g_cd_dma_buf);
static uint32_t g_cd_dma3_madr = 0, g_cd_dma3_bcr = 0;
static int      g_in_cd_pump = 0;
static int      g_dma3_cb_pending = 0;
static int      g_in_pump = 0;
static uint64_t g_last_cd_tick = 0;
static uint32_t g_cd_sec_accum = 0;
static uint32_t g_fmv_vs_polls = 0;
static int      g_in_ds_cb = 0;
static uint32_t g_last_present_ot = 0xFFFFFFFFu;
static uint32_t g_stale_vsyncs = 0;
static uint64_t g_last_ot_tick = 0;
static uint16_t g_s12_coin_count = 0;
static uint32_t g_s12_last_ot = 0xFFFFFFFFu;
static uint16_t g_s12_prev_pad1 = 0;
static uint16_t g_s12_prev_sel = 0;

void psx_request_return_to_launcher(void) {
    g_return_to_launcher = 1;
    if (g_exec_jmp_active) longjmp(g_exec_jmp, 2);
}

int psx_return_to_launcher_requested(void) {
    return g_return_to_launcher;
}

void psx_clear_return_to_launcher(void) {
    g_return_to_launcher = 0;
}

const char *psx_get_next_exec(void) {
    return g_next_exec_name[0] ? g_next_exec_name : NULL;
}

void psx_clear_next_exec(void) {
    g_next_exec_name[0] = '\0';
}

int psx_call_with_exec(PsxCpu *cpu, uint32_t addr) {
    g_next_exec_name[0] = '\0';
    g_return_to_launcher = 0;
    g_exec_jmp_active = 1;
    int j = setjmp(g_exec_jmp);
    if (j != 0) {
        g_exec_jmp_active = 0;
        if (j == 1) g_exe_swap_count++;
        return j;
    }
    psx_call(cpu, addr);
    g_exec_jmp_active = 0;
    return 0;
}

void psx_set_headless(int headless, uint32_t max_frames) {
    g_headless = headless;
    g_headless_max_frames = max_frames;
}

void psx_set_pad1(uint16_t buttons) {
    g_pad1_override = buttons;
}

void psx_init(PsxCpu *cpu) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->r[29] = 0x801FFF00u; /* Default PSX stack */
    /* Close previous disc handle and release arcade ROM/sub-CPU state on relaunch */
    if (g_iso_file) { fclose(g_iso_file); g_iso_file = NULL; }
    psx_audio_set_iso(NULL);
    psx_h8_shutdown();
    psx_c352_shutdown();
    if (g_s12_prog_rom) { free(g_s12_prog_rom); g_s12_prog_rom = NULL; }
    if (g_s12_data_rom) { free(g_s12_data_rom); g_s12_data_rom = NULL; }
    g_s12_prog_size = 0;
    g_s12_data_size = 0;
    g_s12_rom_bank = 0;
    memset(g_s12_h8_ram, 0, sizeof(g_s12_h8_ram));
    g_arc_credits_applied = 0;
    g_arc_nvram_dirty = 0;
    /* Clear all stale callbacks, DMA, CD, VSync, and dispatch state */
    g_dispatch_table = NULL;
    g_dispatch_count = 0;
    g_next_event_id = 0xF1000001u;
    g_call_count = 0;
    g_exe_swap_count = 0;
    g_return_to_launcher = 0;
    g_next_exec_name[0] = '\0';
    g_last_vsync_tick = 0;
    g_last_audio_tick = 0;
    g_vblank_counter = 0;
    g_timer1 = 0; g_timer1_base = 0; g_timer1_last_val = 0;
    g_timer1_t0_us = 0; g_timer1_spin = 0;
    g_gpu_otag_count = 0; g_gpu_loadimg_count = 0;
    g_drawsync_cb = 0; g_vsync_cb = 0;
    g_cd_sync_cb = 0; g_cd_ready_cb = 0;
    g_cd_reading = 0; g_cd_in_read_pump = 0;
    g_cd_have_raw_sec = 0; g_cd_last_raw_lba = 0xFFFFFFFFu;
    g_cd_cur_lba = 0;
    g_allbin_stream_id = 0; g_allbin_stream_lba = 0;
    g_allbin_stream_size = 0; g_allbin_stream_pos = 0;
    g_ps1_cd_poll = 0; g_ps1_cd_poll_cnt = 0;
    psx_quest_timer_reset();
    g_ps1_vblank_poll = 0; g_ps1_vb_poll_cnt = 0;
    g_ps1_str_poll = 0; g_ps1_str_poll_cnt = 0;
    g_bios_pad_buf1 = 0; g_bios_pad_buf2 = 0;
    g_dpcr = 0x07654321u; g_dicr = 0u;
    memset(g_dma_cb, 0, sizeof(g_dma_cb));
    g_cd_mode = 0u; g_cd_str_streaming = 0;
    g_cd_dma_pos = sizeof(g_cd_dma_buf);
    g_cd_dma3_madr = 0; g_cd_dma3_bcr = 0;
    g_in_cd_pump = 0; g_dma3_cb_pending = 0; g_in_pump = 0;
    g_last_cd_tick = 0; g_cd_sec_accum = 0; g_fmv_vs_polls = 0;
    psx_mdec_reset();
    g_in_ds_cb = 0;
    g_last_present_ot = 0xFFFFFFFFu;
    g_stale_vsyncs = 0;
    g_last_ot_tick = 0;
    g_s12_coin_count = 0;
    g_s12_last_ot = 0xFFFFFFFFu;
    g_s12_prev_pad1 = 0;
    g_s12_prev_sel = 0;
    psx_gpu_set_vram_2mb(0);
    psx_gpu_init();
}

int psx_mount_iso(const char *bin_path) {
    if (g_iso_file) { fclose(g_iso_file); g_iso_file = NULL; }
    g_iso_file = fopen(bin_path, "rb");
    if (!g_iso_file) {
        fprintf(stderr, "[PSX-ISO] Failed to open ISO: %s\n", bin_path);
        return -1;
    }
    psx_audio_set_iso(g_iso_file);
    printf("[PSX-ISO] Mounted Mode2/2352 disc image: %s\n", bin_path);
    return 0;
}

static int s12_file_exists(const char *path) {
    if (!path || !path[0]) return 0;
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

static int s12_find_in_ref_dir(const char *ref_path, const char *filename, char *out, size_t out_sz) {
    if (!ref_path || !ref_path[0]) return 0;
    const char *slash = strrchr(ref_path, '\\');
    const char *fslash = strrchr(ref_path, '/');
    if (fslash && (!slash || fslash > slash)) slash = fslash;
    if (!slash) return 0;
    size_t dlen = (size_t)(slash - ref_path + 1);
    if (dlen + strlen(filename) + 1 <= out_sz) {
        memcpy(out, ref_path, dlen);
        strcpy(out + dlen, filename);
        if (s12_file_exists(out)) return 1;
    }
    if (dlen + strlen("arcade/") + strlen(filename) + 1 <= out_sz) {
        memcpy(out, ref_path, dlen);
        strcpy(out + dlen, "arcade/");
        strcpy(out + dlen + strlen("arcade/"), filename);
        if (s12_file_exists(out)) return 1;
    }
    return 0;
}

static int s12_find_aux(const char *ref1, const char *ref2, const char *filename, char *out, size_t out_sz) {
    if (s12_find_in_ref_dir(ref1, filename, out, out_sz)) return 1;
    if (s12_find_in_ref_dir(ref2, filename, out, out_sz)) return 1;
    const char *rels[] = { "ehrgeiz/arcade/%s", "../../arcade/%s", "../arcade/%s", "%s", NULL };
    for (int i = 0; rels[i]; i++) {
        if (snprintf(out, out_sz, rels[i], filename) < (int)out_sz && s12_file_exists(out)) return 1;
    }
#ifdef _WIN32
    char dir[768];
    DWORD n = GetModuleFileNameA(NULL, dir, (DWORD)sizeof(dir));
    if (n > 0 && n < sizeof(dir)) {
        char *sep = strrchr(dir, '\\');
        char *sep2 = strrchr(dir, '/');
        if (sep2 && (!sep || sep2 > sep)) sep = sep2;
        if (sep) *(sep + 1) = '\0';
        if (snprintf(out, out_sz, "%s%s", dir, filename) < (int)out_sz && s12_file_exists(out)) return 1;
        if (snprintf(out, out_sz, "%s../../arcade/%s", dir, filename) < (int)out_sz && s12_file_exists(out)) return 1;
    }
#endif
    out[0] = '\0';
    return 0;
}

int psx_mount_s12_roms(const char *prog_rom_path, const char *data_rom_path) {
    psx_gpu_set_vram_2mb(1);
    memset(g_s12_h8_ram, 0, sizeof(g_s12_h8_ram));
    memset(g_s12_nvram, 0, sizeof(g_s12_nvram));
    g_arc_nvram_dirty = 0;
    if (g_arc_nvram_path[0]) {
        FILE *nf = fopen(g_arc_nvram_path, "rb");
        if (nf) {
            size_t got = fread(g_s12_nvram, 1, sizeof(g_s12_nvram), nf);
            fclose(nf);
            if (got == sizeof(g_s12_nvram)) {
                printf("[SYS12-NVRAM] Loaded %zu B from %s\n", got, g_arc_nvram_path);
            }
        }
    }
    /* Namco System 12 H8/3002 JVS I/O Ready handshake @ 0x1F083002 = 0x7601, 0x1F083004 = 1 JVS board */
    g_s12_h8_ram[0x3002] = 0x01; g_s12_h8_ram[0x3003] = 0x76;
    g_s12_h8_ram[0x3004] = 0x01; g_s12_h8_ram[0x3005] = 0x00;
    memcpy(g_s12_h8_ram + 0x2076, "NAMCO LTD.;I/O PCB-1000;ver1.0", 31);
    memcpy(g_s12_h8_ram + 0x20F6, "NAMCO LTD.;JVS I/O;ver1.0", 26);

    /* Auto-load System 12 H8/3002 sound ROM (eg1vera.11s) + C352 wave ROM (eg1wave0.2) */
    {
        char sub_path[1024], wav_path[1024];
        sub_path[0] = '\0';
        wav_path[0] = '\0';
        s12_find_aux(prog_rom_path, data_rom_path, "eg1vera.11s", sub_path, sizeof(sub_path));
        s12_find_aux(prog_rom_path, data_rom_path, "eg1wave0.2", wav_path, sizeof(wav_path));
        if (wav_path[0]) {
            psx_c352_init(44100u, 25401600u, 288u);
            if (psx_c352_load_wave_rom(wav_path) == 0) {
                printf("[SYS12-C352] Loaded wave ROM: %s\n", wav_path);
            }
        }
        if (sub_path[0]) {
            psx_h8_init(sub_path, g_s12_h8_ram);
        } else {
            printf("[SYS12-H8] eg1vera.11s not found; arcade audio disabled\n");
        }
    }
    if (prog_rom_path) {
        FILE *f = fopen(prog_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s12_prog_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s12_prog_rom = (uint8_t *)malloc(g_s12_prog_size);
            if (g_s12_prog_rom) {
                g_s12_prog_size = fread(g_s12_prog_rom, 1, g_s12_prog_size, f);
                printf("[SYS12] Mounted Program ROM (%zu KB): %s\n", g_s12_prog_size / 1024u, prog_rom_path);
            }
            fclose(f);
        }
    }
    if (data_rom_path) {
        FILE *f = fopen(data_rom_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            g_s12_data_size = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            g_s12_data_rom = (uint8_t *)malloc(g_s12_data_size);
            if (g_s12_data_rom) {
                g_s12_data_size = fread(g_s12_data_rom, 1, g_s12_data_size, f);
                printf("[SYS12] Mounted Data ROM (%zu KB): %s\n", g_s12_data_size / 1024u, data_rom_path);
            }
            fclose(f);
        }
    }
    fflush(stdout);
    return 0;
}

int psx_read_iso_sector(uint32_t lba, uint8_t *dst2048) {
    if (!g_iso_file) return -1;
    if (fseek(g_iso_file, (long)(lba * 2352u + 24u), SEEK_SET) != 0) return -2;
    return (fread(dst2048, 1, 2048, g_iso_file) == 2048) ? 0 : -3;
}

int psx_read_iso_raw2352(uint32_t lba, uint8_t *dst2352) {
    if (!g_iso_file) return -1;
    if (fseek(g_iso_file, (long)(lba * 2352u), SEEK_SET) != 0) return -2;
    return (fread(dst2352, 1, 2352, g_iso_file) == 2352) ? 0 : -3;
}

int psx_load_exe(PsxCpu *cpu, const char *exe_path) {
    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        fprintf(stderr, "[PSX] Failed to open EXE: %s\n", exe_path);
        return -1;
    }
    uint8_t hdr[0x800];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return -2;
    }
    if (memcmp(hdr, "PS-X EXE", 8) != 0) {
        fprintf(stderr, "[PSX] Not a PS-X EXE: %s\n", exe_path);
        fclose(f);
        return -3;
    }
    uint32_t pc0, gp0, t_addr, t_size, sp_base, sp_off;
    memcpy(&pc0,    hdr + 0x10, 4);
    memcpy(&gp0,    hdr + 0x14, 4);
    memcpy(&t_addr, hdr + 0x18, 4);
    memcpy(&t_size, hdr + 0x1C, 4);
    memcpy(&sp_base,hdr + 0x30, 4);
    memcpy(&sp_off, hdr + 0x34, 4);

    uint32_t phys = t_addr & PSX_RAM_MASK;
    if (phys + t_size > PSX_RAM_SIZE) {
        fprintf(stderr, "[PSX] EXE too large for RAM: 0x%x + 0x%x\n", phys, t_size);
        fclose(f);
        return -4;
    }
    size_t nread = fread(cpu->ram + phys, 1, t_size, f);
    fclose(f);
    if (nread != t_size) {
        fprintf(stderr, "[PSX] Short read: %zu / %u\n", nread, t_size);
        return -5;
    }
    cpu->pc = pc0;
    cpu->r[28] = gp0;
    if (sp_base != 0) cpu->r[29] = sp_base + sp_off;
    g_bios_pad_buf1 = 0;
    g_bios_pad_buf2 = 0;
    g_drawsync_cb = 0;
    g_vsync_cb = 0;
    g_in_ds_cb = 0;
    memset(g_dma_cb, 0, sizeof(g_dma_cb));
    g_cd_sync_cb = 0;
    g_cd_ready_cb = 0;
    g_cd_reading = 0;
    g_cd_in_read_pump = 0;
    g_cd_mode = 0u;
    g_cd_str_streaming = 0;
    g_cd_dma_pos = sizeof(g_cd_dma_buf);
    g_cd_dma3_madr = 0;
    g_cd_dma3_bcr = 0;
    g_in_cd_pump = 0;
    g_dma3_cb_pending = 0;
    g_in_pump = 0;
    g_last_cd_tick = 0;
    g_cd_sec_accum = 0;
    g_fmv_vs_polls = 0;
    g_dpcr = 0x07654321u;
    g_dicr = 0u;
    psx_xa_stop();
    psx_mdec_reset();
    g_is_ez00 = 0;
    g_ps1_cd_poll = 0;
    g_ps1_cd_poll_cnt = 0;
    psx_quest_timer_reset();
    g_ps1_vblank_poll = 0;
    g_ps1_vb_poll_cnt = 0;
    g_ps1_str_poll = 0;
    g_ps1_str_poll_cnt = 0;
    psx_gpu_reset_tween();
    if (pc0 == 0x8001CCD8u) {
        /* Ehrgeiz PS1 USA Retail (SLUS-00809 EZ00.EXE) */
        g_is_ps1_jpn = 0; g_is_ez00 = 1;
        g_ps1_allbin_tbl = 0x800E5B98u; g_ps1_allbin_id = 0x80101270u; g_ps1_allbin_pos = 0x80101284u;
        g_ps1_lzss_gp_off = 0x050Cu; g_ps1_lzss_read = 0x8006DD8Cu;
        g_ps1_pad_raw = 0x801F9750u; g_ps1_pad_gp0 = 0x0A64u; g_ps1_pad_gp1 = 0x0A6Cu; g_ps1_pad_gp2 = 0x0A70u;
        g_ps1_gpu_cb = 0x800ECF44u; g_ps1_gpu_max_w = 0x800ED1E8u;
    } else if (pc0 == 0x8001C938u) {
        /* Ehrgeiz PS1 Japan Retail (SLPS-01750 EZ00.EXE) */
        g_is_ps1_jpn = 1; g_is_ez00 = 1;
        g_ps1_allbin_tbl = 0x800E4EF0u; g_ps1_allbin_id = 0x80100EB0u; g_ps1_allbin_pos = 0x80100EB4u;
        g_ps1_lzss_gp_off = 0x0500u; g_ps1_lzss_read = 0x8006D980u;
        g_ps1_pad_raw = 0x801F9380u; g_ps1_pad_gp0 = 0x0A54u; g_ps1_pad_gp1 = 0x0A5Cu; g_ps1_pad_gp2 = 0x0A60u;
        g_ps1_gpu_cb = 0x800ECBB8u; g_ps1_gpu_max_w = 0x800ECE5Cu;
        printf("[PSX] Detected JPN Retail (SLPS-01750) EZ00 runtime profile.\n");
    } else if (pc0 == 0x80012540u) { /* USA TOP00.EXE */
        g_is_ps1_jpn = 0; g_ps1_gpu_cb = 0x8006C6D4u; g_ps1_gpu_max_w = 0x8006C948u; g_ps1_cd_poll = 0x8007C950u;
        g_ps1_vblank_poll = 0x80073BB0u; g_ps1_str_poll = 0x8017E4ECu;
    } else if (pc0 == 0x80011FA8u) { /* JPN TOP00.EXE */
        g_is_ps1_jpn = 1; g_ps1_gpu_cb = 0x8006C064u; g_ps1_gpu_max_w = 0x8006C2D8u; g_ps1_cd_poll = 0x8007C2C0u;
        g_ps1_vblank_poll = 0x80073524u; g_ps1_str_poll = 0x8017DE54u;
    } else if (pc0 == 0x80012874u) { /* USA RPG00.EXE */
        g_is_ps1_jpn = 0; g_ps1_gpu_cb = 0x800ACCFCu; g_ps1_gpu_max_w = 0x800A5238u; g_ps1_cd_poll = 0x800B5B70u;
    } else if (pc0 == 0x800127D8u) { /* JPN RPG00.EXE */
        g_is_ps1_jpn = 1; g_ps1_gpu_cb = 0x800AC8C8u; g_ps1_gpu_max_w = 0x800A4E04u; g_ps1_cd_poll = 0x800B52C8u;
    } else if (pc0 == 0x8001202Cu) { /* USA BATFLG00.EXE */
        g_is_ps1_jpn = 0; g_ps1_gpu_cb = 0x80076F20u; g_ps1_gpu_max_w = 0x800771A4u; g_ps1_cd_poll = 0x80087248u;
    } else if (pc0 == 0x80012024u) { /* JPN BATFLG00.EXE */
        g_is_ps1_jpn = 1; g_ps1_gpu_cb = 0x80076F00u; g_ps1_gpu_max_w = 0x80077184u; g_ps1_cd_poll = 0x80087228u;
    } else if (pc0 == 0x80012148u) { /* USA BATPNL00.EXE */
        g_is_ps1_jpn = 0; g_ps1_gpu_cb = 0x8007AF6Cu; g_ps1_gpu_max_w = 0x8007B1F0u; g_ps1_cd_poll = 0x8008B310u;
    } else if (pc0 == 0x80011FA4u) { /* JPN BATPNL00.EXE */
        g_is_ps1_jpn = 1; g_ps1_gpu_cb = 0x8007A788u; g_ps1_gpu_max_w = 0x8007AA0Cu; g_ps1_cd_poll = 0x8008AB20u;
    }
    if (g_s12_prog_rom == NULL && g_is_ez00 && g_exe_swap_count == 0) {
        /* Only seed Slot 0 defaults when booting EZ00 directly without TOP00.EXE */
        uint8_t slot0[896];
        memset(slot0, 0, sizeof(slot0));
        slot0[768 + 8]  = 16; /* func_800A4488 default */
        slot0[768 + 10] = 2;  /* Difficulty = Normal */
        slot0[768 + 11] = 2;  /* Rounds to win = 2 (fixes Round 1 Set 1 infinite loop) */
        slot0[768 + 12] = 3;  /* Time limit index 3 = 60 seconds (3840 ticks) */
        slot0[768 + 13] = 1;  /* Handicap / Life = 1 (standard) */
        psx_gpu_write_vram_rect(960, 448, 64, 7, (const uint16_t *)slot0);
        printf("[PSX] Seeded EZ00 VRAM Slot 0 defaults (rounds=2, diff=2, time=60s).\n");
    }
    printf("[PSX] Loaded %s: PC=0x%08X TEXT=0x%08X (0x%X bytes) SP=0x%08X\n",
           exe_path, pc0, t_addr, t_size, cpu->r[29]);
    return 0;
}

void psx_register_dispatch(const PsxFuncEntry *table, size_t count) {
    g_dispatch_table = table;
    g_dispatch_count = count;
}

static int psx_read_card_path(PsxCpu *cpu, uint32_t addr, char path[26]) {
    for (uint32_t i = 0; i < 26; i++) {
        path[i] = (char)psx_r8(cpu, addr + i);
        if (path[i] == '\0') return 1;
    }
    return 0;
}

/* RPG00's PsyQ firstfile wrapper consults the absent physical BIOS device
   table before issuing B0:42. Route supported card paths to the same HLE. */
void psx_hle_CardFirstFile(PsxCpu *cpu) {
    char path[26];
    cpu->r[2] = psx_read_card_path(cpu, cpu->r[4], path)
        ? psx_mc_firstfile(cpu, path, cpu->r[5]) : 0u;
    printf("[KH-MCD] quest firstfile result=%08x\n", cpu->r[2]);
}

static void psx_bios_hle(PsxCpu *cpu, uint32_t vector) {
    uint32_t fn = cpu->r[9]; /* $t1 */
    if (vector == 0xA0) {
        switch (fn) {
            case 0x15: /* strcat(dst, src) */
            case 0x16: { /* strncat(dst, src, n) */
                uint32_t dst = cpu->r[4], src = cpu->r[5];
                uint32_t n = (fn == 0x16u) ? cpu->r[6] : 4096u;
                uint32_t tail = 0;
                while (tail < 4096u && psx_r8(cpu, dst + tail) != 0u) ++tail;
                if (tail < 4096u) {
                    uint32_t copied = 0;
                    while (copied < n && copied < 4095u - tail) {
                        uint8_t c = psx_r8(cpu, src + copied);
                        if (c == 0u) break;
                        psx_w8(cpu, dst + tail + copied, c);
                        ++copied;
                    }
                    psx_w8(cpu, dst + tail + copied, 0u);
                }
                cpu->r[2] = dst; return;
            }
            case 0x17: { /* strcmp(s1, s2) */
                uint32_t s1 = cpu->r[4], s2 = cpu->r[5];
                int32_t diff = 0;
                for (uint32_t i = 0; i < 4096; i++) {
                    uint8_t c1 = psx_r8(cpu, s1 + i);
                    uint8_t c2 = psx_r8(cpu, s2 + i);
                    if (c1 != c2) { diff = (int32_t)c1 - (int32_t)c2; break; }
                    if (c1 == 0) break;
                }
                cpu->r[2] = (uint32_t)diff; return;
            }
            case 0x18: { /* strncmp(s1, s2, n) */
                uint32_t s1 = cpu->r[4], s2 = cpu->r[5], n = cpu->r[6];
                int32_t diff = 0;
                for (uint32_t i = 0; i < n && i < 4096; i++) {
                    uint8_t c1 = psx_r8(cpu, s1 + i);
                    uint8_t c2 = psx_r8(cpu, s2 + i);
                    if (c1 != c2) { diff = (int32_t)c1 - (int32_t)c2; break; }
                    if (c1 == 0) break;
                }
                cpu->r[2] = (uint32_t)diff; return;
            }
            case 0x19: { /* strcpy(dst, src) */
                uint32_t d = cpu->r[4], s = cpu->r[5];
                for (uint32_t i = 0; i < 4096; i++) {
                    uint8_t c = psx_r8(cpu, s + i);
                    psx_w8(cpu, d + i, c);
                    if (c == 0) break;
                }
                cpu->r[2] = d; return;
            }
            case 0x1A: { /* strncpy(dst, src, n) */
                uint32_t d = cpu->r[4], s = cpu->r[5], n = cpu->r[6];
                uint32_t i = 0;
                for (; i < n && i < 4096; i++) {
                    uint8_t c = psx_r8(cpu, s + i);
                    psx_w8(cpu, d + i, c);
                    if (c == 0) { i++; break; }
                }
                for (; i < n && i < 4096; i++) psx_w8(cpu, d + i, 0);
                cpu->r[2] = d; return;
            }
            case 0x1B: { /* strlen(s) */
                uint32_t s = cpu->r[4], n = 0;
                while (n < 4096 && psx_r8(cpu, s + n) != 0) n++;
                cpu->r[2] = n; return;
            }
            case 0x1E: { /* strchr(s, c) */
                uint32_t s = cpu->r[4];
                uint8_t needle = (uint8_t)cpu->r[5];
                uint32_t res = 0;
                if (s >= 0x80000000u || s >= 0x00010000u) {
                    for (uint32_t i = 0; i < 4096; i++) {
                        uint8_t c = psx_r8(cpu, s + i);
                        if (c == needle) { res = s + i; break; }
                        if (c == 0) break;
                    }
                }
                cpu->r[2] = res; return;
            }
            case 0x2A: { /* memcpy(dst, src, n) */
                uint32_t d = cpu->r[4], s = cpu->r[5], n = cpu->r[6];
                for (uint32_t i = 0; i < n; i++) psx_w8(cpu, d + i, psx_r8(cpu, s + i));
                cpu->r[2] = d; return;
            }
            case 0x2B: { /* memset(dst, val, n) */
                uint32_t d = cpu->r[4], n = cpu->r[6];
                uint8_t v = (uint8_t)cpu->r[5];
                for (uint32_t i = 0; i < n; i++) psx_w8(cpu, d + i, v);
                cpu->r[2] = d; return;
            }
            case 0x2F: { /* rand() */
                g_psx_rand_seed = g_psx_rand_seed * 1103515245u + 12345u;
                cpu->r[2] = (g_psx_rand_seed >> 16) & 0x7FFFu;
                return;
            }
            case 0x30: { /* srand(seed) */
                g_psx_rand_seed = cpu->r[4];
                cpu->r[2] = 0;
                return;
            }
            case 0x39: /* InitHeap(addr, size) */
                printf("[BIOS A0:39 InitHeap] base=0x%08X size=0x%08X\n", cpu->r[4], cpu->r[5]);
                cpu->r[2] = 0; return;
            case 0x3C: /* putchar */
                putchar((int)(cpu->r[4] & 0xFF)); fflush(stdout); return;
            case 0x3F: { /* printf */
                const char *fmt = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                printf("[PSX printf] %s", fmt); fflush(stdout);
                cpu->r[2] = 0; return;
            }
            case 0x44: /* FlushCache */
                return;
            case 0x51: { /* LoadExec(filename, stackbase, stackoffset) */
                const char *src = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                const char *p = src;
                if (strncasecmp(p, "cdrom:", 6) == 0) p += 6;
                while (*p == '\\' || *p == '/') p++;
                size_t n = 0;
                while (p[n] && p[n] != ';' && n < sizeof(g_next_exec_name) - 1) {
                    g_next_exec_name[n] = (char)toupper((unsigned char)p[n]);
                    n++;
                }
                g_next_exec_name[n] = '\0';
                printf("[BIOS A0:51 LoadExec] target='%s' (raw='%s')\n", g_next_exec_name, src);
                fflush(stdout);
                if (g_exec_jmp_active) longjmp(g_exec_jmp, 1);
                cpu->halted = 1;
                return;
            }
            case 0x70: /* _bu_init */
                cpu->r[2] = psx_mc_bu_init(); return;
            case 0x9F: /* SetMem(mb) */
                printf("[BIOS A0:9F SetMem] %u MB\n", cpu->r[4]); return;
            case 0xAB: /* _card_info(chan) */
                cpu->r[2] = psx_mc_card_info(cpu, cpu->r[4]); return;
            case 0xAC: /* _card_load(chan) */
                cpu->r[2] = psx_mc_card_load(cpu, cpu->r[4]); return;
            case 0xAD: /* _card_auto(flag) */
                cpu->r[2] = psx_mc_card_auto(cpu->r[4]); return;
            case 0xB4: /* GetSystemInfo */
                cpu->r[2] = 0x19980213u; return;
            default:
                printf("[BIOS A0:0x%02X] a0=0x%08X a1=0x%08X a2=0x%08X\n", fn, cpu->r[4], cpu->r[5], cpu->r[6]);
                cpu->r[2] = 0; return;
        }
    } else if (vector == 0xB0) {
        switch (fn) {
            case 0x07: /* DeliverEvent */
                psx_mc_deliver_event(cpu, cpu->r[4], cpu->r[5]);
                cpu->r[2] = 0; return;
            case 0x08: /* OpenEvent */
                cpu->r[2] = psx_mc_open_event(cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[7]);
                printf("[BIOS B0:08 OpenEvent] class=0x%08X spec=0x%04X mode=0x%04X cb=0x%08X -> id=0x%08X\n",
                       cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[7], cpu->r[2]);
                return;
            case 0x09: /* CloseEvent */
                cpu->r[2] = psx_mc_close_event(cpu->r[4]); return;
            case 0x0A: /* WaitEvent */
                cpu->r[2] = psx_mc_wait_event(cpu->r[4]); return;
            case 0x0B: /* TestEvent */
                cpu->r[2] = psx_mc_test_event(cpu->r[4]); return;
            case 0x0C: /* EnableEvent */
                cpu->r[2] = psx_mc_enable_event(cpu->r[4]); return;
            case 0x0D: /* DisableEvent */
                cpu->r[2] = psx_mc_disable_event(cpu->r[4]); return;
            case 0x12: /* InitPAD(buf1, len1, buf2, len2) */
                g_bios_pad_buf1 = cpu->r[4];
                g_bios_pad_buf2 = cpu->r[6];
                if (g_bios_pad_buf1) {
                    psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                    psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                    psx_w8(cpu, g_bios_pad_buf1 + 2, 0xFFu);
                    psx_w8(cpu, g_bios_pad_buf1 + 3, 0xFFu);
                }
                if (g_bios_pad_buf2) {
                    psx_w8(cpu, g_bios_pad_buf2 + 0, 0xFFu);
                    psx_w8(cpu, g_bios_pad_buf2 + 1, 0xFFu);
                }
                cpu->r[2] = 1; return;
            case 0x13: /* StartPAD */
            case 0x14: /* StopPAD */
                cpu->r[2] = 1; return;
            case 0x17: /* ReturnFromException */
            case 0x18: /* SetDefaultExitFromException */
            case 0x19: /* SetCustomExitFromException */
                cpu->r[2] = 0; return;
            case 0x32: { /* open(filename, mode) */
                char path[26];
                cpu->r[2] = psx_read_card_path(cpu, cpu->r[4], path) && psx_mc_is_bu_path(path)
                    ? psx_mc_open(path, cpu->r[5]) : 0xFFFFFFFFu;
                printf("[KH-MCD] open mode=%08x result=%08x\n", cpu->r[5], cpu->r[2]);
                return;
            }
            case 0x33: /* lseek(fd, offset, whence) */
                cpu->r[2] = psx_mc_lseek(cpu->r[4], (int32_t)cpu->r[5], cpu->r[6]);
                return;
            case 0x34: /* read(fd, dst, len) */
                cpu->r[2] = psx_mc_read(cpu, cpu->r[4], cpu->r[5], cpu->r[6]);
                return;
            case 0x35: /* write(fd, src, len) */
                cpu->r[2] = psx_mc_write(cpu, cpu->r[4], cpu->r[5], cpu->r[6]);
                printf("[KH-MCD] write fd=%u bytes=%u result=%08x\n", cpu->r[4], cpu->r[6], cpu->r[2]);
                return;
            case 0x36: /* close(fd) */
                cpu->r[2] = psx_mc_close(cpu->r[4]);
                printf("[KH-MCD] close fd=%u result=%08x\n", cpu->r[4], cpu->r[2]);
                return;
            case 0x3F: { /* puts */
                const char *s = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                printf("[PSX puts] %s\n", s); fflush(stdout);
                cpu->r[2] = 0; return;
            }
            case 0x41: { /* format(dev) */
                char path[26];
                cpu->r[2] = psx_read_card_path(cpu, cpu->r[4], path) ? psx_mc_bios_format(path) : 0u;
                printf("[KH-MCD] format result=%u\n", cpu->r[2]); return;
            }
            case 0x42: { /* firstfile(pattern, dirent) */
                char path[26];
                cpu->r[2] = psx_read_card_path(cpu, cpu->r[4], path)
                    ? psx_mc_firstfile(cpu, path, cpu->r[5]) : 0u;
                printf("[KH-MCD] firstfile result=%08x\n", cpu->r[2]); return;
            }
            case 0x43: /* nextfile(dirent) */
                cpu->r[2] = psx_mc_nextfile(cpu, cpu->r[4]);
                printf("[KH-MCD] nextfile result=%08x\n", cpu->r[2]); return;
            case 0x44: { /* rename(old, new) */
                char old_path[26], new_path[26];
                cpu->r[2] = 0;
                if (psx_read_card_path(cpu, cpu->r[4], old_path) &&
                    psx_read_card_path(cpu, cpu->r[5], new_path)) {
                    cpu->r[2] = psx_mc_rename(old_path, new_path);
                }
                printf("[KH-MCD] rename result=%u\n", cpu->r[2]);
                return;
            }
            case 0x45: { /* erase(filename) */
                char path[26];
                cpu->r[2] = psx_read_card_path(cpu, cpu->r[4], path) ? psx_mc_erase(path) : 0u;
                printf("[KH-MCD] erase result=%u\n", cpu->r[2]); return;
            }
            case 0x4A: /* InitCARD */
                cpu->r[2] = psx_mc_init_card(cpu->r[4]); return;
            case 0x4B: /* StartCARD */
                cpu->r[2] = psx_mc_start_card(); return;
            case 0x4C: /* StopCARD */
                cpu->r[2] = psx_mc_stop_card(); return;
            case 0x4E: /* _card_write(chan, sector, buf) */
                cpu->r[2] = psx_mc_card_write(cpu, cpu->r[4], cpu->r[5], cpu->r[6]); return;
            case 0x4F: /* _card_read(chan, sector, buf) */
                cpu->r[2] = psx_mc_card_read(cpu, cpu->r[4], cpu->r[5], cpu->r[6]); return;
            case 0x50: /* _new_card */
                cpu->r[2] = psx_mc_new_card(); return;
            case 0x51: /* Krom2RawAdd */
                cpu->r[2] = 0xBFC66000u; return;
            case 0x5B: /* ChangeClearPAD */
                cpu->r[2] = 0; return;
            default:
                printf("[BIOS B0:0x%02X] a0=0x%08X a1=0x%08X a2=0x%08X\n", fn, cpu->r[4], cpu->r[5], cpu->r[6]);
                cpu->r[2] = 1; return;
        }
    } else if (vector == 0xC0) {
        switch (fn) {
            case 0x0A: /* ChangeClearRCnt */
                cpu->r[2] = 0; return;
            default:
                printf("[BIOS C0:0x%02X] a0=0x%08X a1=0x%08X\n", fn, cpu->r[4], cpu->r[5]);
                cpu->r[2] = 1; return;
        }
    }
}

static int is_usa_hle(uint32_t a) {
    switch (a) {
        case 0x800AAA5Cu: case 0x800AA1FCu: case 0x800ADD6Cu: case 0x800AC3CCu:
        case 0x800AC544u: case 0x800ADEE0u: case 0x800ADFF0u: case 0x80063884u:
        case 0x800638F0u: case 0x800639CCu: case 0x80063B08u: case 0x8006966Cu:
        case 0x80069824u: case 0x80069D98u: case 0x80069E0Cu: case 0x800B571Cu:
        case 0x800BB88Cu: case 0x800BA15Cu: case 0x800BA5BCu: case 0x800BA67Cu:
        case 0x800A645Cu: case 0x800AE0E8u: case 0x800AE0F0u: case 0x800AE26Cu:
        case 0x800AE2FCu: case 0x800AE394u: case 0x800B0910u: case 0x800AE3F4u:
        case 0x800AE454u: case 0x800AE6DCu: case 0x800AE6E4u: case 0x800AE74Cu:
        case 0x800AE80Cu: case 0x800AE918u:
            return 1;
        default: return 0;
    }
}

static int g_interp_mode = -1;
static int interp_all_enabled(void) {
    if (g_interp_mode < 0) {
        const char *e = getenv("EHRGEIZ_INTERP_ALL");
        g_interp_mode = (e && e[0] == '1') ? 1 : 0;
    }
    return g_interp_mode;
}

int psx_has_func(uint32_t addr) {
    if (interp_all_enabled()) return is_usa_hle(addr);
    size_t lo = 0, hi = g_dispatch_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (g_dispatch_table[mid].addr < addr) lo = mid + 1;
        else hi = mid;
    }
    return (lo < g_dispatch_count && g_dispatch_table[lo].addr == addr) ? 1 : 0;
}

void psx_print_diag(void) {
    fprintf(stderr, "[PSX-DIAG] last_call=0x%08X last_r32=0x%08X ot=%u cd_str=%d mdec_mb=%u vb=%u dma_cb1=0x%08X dma_cb3=0x%08X\n",
            g_diag_last_call, g_diag_last_r32, psx_gpu_get_ot_count(),
            g_cd_str_streaming, psx_mdec_get_mb_count(), g_vblank_counter,
            g_dma_cb[1], g_dma_cb[3]);
    fflush(stderr);
}

/* RPG00's CD queue watchdog uses its own VBlank callback counter.
 * The runtime also calls that callback from a busy-poll drawsync hook.
 * Bound just the verified regional timer callbacks to one host VBlank;
 * do not suppress other drawsync callbacks or change arcade clocks. */
static uint64_t g_quest_timer_last_tick;
static uint32_t g_quest_timer_profile;
static int g_quest_timer_armed;
static uint32_t g_quest_timer_delivered, g_quest_timer_suppressed;

static int psx_is_quest_timer_callback(uint32_t addr) {
    return (g_ps1_cd_poll == 0x800B5B70u && addr == 0x80097E2Cu) ||
           (g_ps1_cd_poll == 0x800B52C8u && addr == 0x80097B10u);
}

static void psx_quest_timer_reset(void) {
    g_quest_timer_armed = 0;
    g_quest_timer_profile = 0;
    g_quest_timer_last_tick = 0;
    g_quest_timer_delivered = g_quest_timer_suppressed = 0;
}

static int psx_quest_timer_allow(uint32_t addr) {
    if (g_headless || !psx_is_quest_timer_callback(addr)) return 1;
    uint64_t now = psx_win32_vblank_tick();
    if (g_quest_timer_armed && g_quest_timer_profile == g_ps1_cd_poll &&
        now == g_quest_timer_last_tick) {
        ++g_quest_timer_suppressed;
        return 0;
    }
    g_quest_timer_armed = 1;
    g_quest_timer_profile = g_ps1_cd_poll;
    g_quest_timer_last_tick = now;
    ++g_quest_timer_delivered;
    return 1;
}

void psx_call(PsxCpu *cpu, uint32_t addr) {
    if (cpu->halted) return;
    if (!psx_quest_timer_allow(addr)) return;
#ifdef __ANDROID__
    atomic_store_explicit(&g_diag_last_call, addr, memory_order_relaxed);
    atomic_store_explicit(&g_diag_last_ra, cpu->r[31], memory_order_relaxed);
#else
    g_diag_last_call = addr;
#endif
    g_call_count++;
    uint32_t masked = addr & 0x1FFFFFFFu;
    if (masked == 0xA0 || masked == 0xB0 || masked == 0xC0) {
        psx_bios_hle(cpu, masked);
        return;
    }
    /* PsyQ libpad patch stubs computed from B0:0x57 (GetB0Table=0 + 0x884/0x894) */
    if (addr == 0x00000884u || addr == 0x00000894u) {
        cpu->r[2] = 1;
        return;
    }
    /* Synthetic GPU_cb vtable dispatch (0x8000F000 + slot*4) */
    if ((addr & 0xFFFFFF00u) == 0x8000F000u) {
        uint32_t slot = (addr - 0x8000F000u) / 4u;
        if (++g_gpu_cb_log <= 40) {
            printf("[GPU_cb slot=%u] a0=0x%08X a1=0x%08X a2=0x%08X ra=0x%08X\n",
                   slot, cpu->r[4], cpu->r[5], cpu->r[6], cpu->r[31]);
            fflush(stdout);
        }
        if (slot == 1) { /* +4: DMACallback(ch, cb) */
            psx_hle_DMACallback(cpu);
            return;
        } else if (slot == 4) { /* +16: GPU GP1 cmd or DrawOTag */
            uint32_t gp1_op = cpu->r[4] >> 24;
            if (gp1_op == 0x03u || gp1_op == 0x05u || gp1_op == 0x08u || gp1_op == 0x00u || gp1_op == 0x01u) {
                psx_gpu_mmio_w32(cpu, 0x1F801814u, cpu->r[4]);
                cpu->r[2] = 0;
                return;
            }
            g_gpu_otag_count++;
            if (g_drawsync_cb != 0) {
                uint32_t saved_ra = cpu->r[31];
                uint32_t saved_a0 = cpu->r[4];
                psx_call(cpu, g_drawsync_cb);
                cpu->r[31] = saved_ra;
                cpu->r[4] = saved_a0;
            }
        } else if (slot == 5) { /* +20: GPU queue cmd */
            uint32_t cmd = cpu->r[4];
            if (cmd == 4) {
                g_drawsync_cb = cpu->r[5];
            } else if (cmd == 3) {
                g_gpu_loadimg_count++;
            }
        } else if (slot == 6) { /* +24: LoadImage */
            psx_gpu_hle_LoadImage(cpu);
            return;
        } else if (slot == 7) { /* +28: StoreImage */
            psx_gpu_hle_StoreImage(cpu);
            return;
        }
        cpu->r[2] = 0;
        return;
    }
    if (addr >= 0x00010000u && addr < 0x00400000u) addr |= 0x80000000u;
    /* Binary search dispatch table */
    if (!interp_all_enabled() || is_usa_hle(addr)) {
        size_t lo = 0, hi = g_dispatch_count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (g_dispatch_table[mid].addr < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < g_dispatch_count && g_dispatch_table[lo].addr == addr) {
            g_dispatch_table[lo].fn(cpu);
            return;
        }
    }
    if (addr >= 0x80010000u && addr < 0x80400000u && (addr & 3u) == 0) {
        psx_exec_overlay(cpu, addr);
        return;
    }
    fprintf(stderr, "[PSX] Unmapped indirect call to 0x%08X (ra=0x%08X, calls=%u) [0x800139DC]=0x%08X\n",
            addr, cpu->r[31], g_call_count, psx_r32(cpu, 0x800139DCu));
    fflush(stderr);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_ERROR, "KH_PSX",
                        "Unmapped indirect call to 0x%08X (ra=0x%08X, calls=%u) [0x800139DC]=0x%08X",
                        addr, cpu->r[31], g_call_count, psx_r32(cpu, 0x800139DCu));
#endif
    cpu->halted = 1;
    exit(0);
}

void psx_syscall(PsxCpu *cpu, uint32_t code) {
    uint32_t fn = cpu->r[4]; /* $a0 */
    if (fn == 1) { /* EnterCriticalSection */
        cpu->r[2] = 1; return;
    }
    if (fn == 2) { /* ExitCriticalSection */
        cpu->r[2] = 0; return;
    }
    printf("[PSX] SYSCALL code=0x%X a0=0x%08X\n", code, fn);
    fflush(stdout);
}

/* psx_cop2 is implemented in psx_gte.c */

/* ---- PsyQ HLE Overrides (CD-ROM ISO-9660 + GPU/VSync) ---- */

static uint8_t to_bcd(uint32_t v) {
    return (uint8_t)(((v / 10u) << 4) | (v % 10u));
}

static int iso_find_file(const char *path, uint32_t *out_lba, uint32_t *out_size) {
    if (!g_iso_file) return -1;
    /* Strip leading backslash and trailing ;1 */
    const char *name = path;
    while (*name == '\\' || *name == '/') name++;
    char target[64];
    size_t n = 0;
    while (name[n] && name[n] != ';' && n < sizeof(target) - 1) {
        char c = name[n];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        target[n++] = c;
    }
    target[n] = '\0';

    uint8_t sec[2048];
    if (psx_read_iso_sector(16, sec) != 0) return -2;
    uint32_t root_lba, root_sz;
    memcpy(&root_lba, sec + 158, 4);
    memcpy(&root_sz,  sec + 166, 4);

    uint32_t num_secs = (root_sz + 2047u) / 2048u;
    for (uint32_t s = 0; s < num_secs; s++) {
        if (psx_read_iso_sector(root_lba + s, sec) != 0) return -3;
        uint32_t pos = 0;
        while (pos < 2048) {
            uint8_t rl = sec[pos];
            if (rl == 0) break;
            uint8_t nl = sec[pos + 32];
            char entry[64];
            size_t en = 0;
            for (uint8_t i = 0; i < nl && en < sizeof(entry) - 1; i++) {
                char c = (char)sec[pos + 33 + i];
                if (c == ';') break;
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
                entry[en++] = c;
            }
            entry[en] = '\0';
            if (strcmp(entry, target) == 0) {
                memcpy(out_lba,  sec + pos + 2, 4);
                memcpy(out_size, sec + pos + 10, 4);
                return 0;
            }
            pos += rl;
        }
    }
    return -4;
}

void psx_hle_CdSearchFile(PsxCpu *cpu) {
    /* CdlFILE *CdSearchFile(CdlFILE *fp, char *name) */
    uint32_t fp_addr = cpu->r[4];
    const char *name = (const char *)&cpu->ram[cpu->r[5] & PSX_RAM_MASK];
    uint32_t lba = 0, sz = 0;
    if (iso_find_file(name, &lba, &sz) == 0) {
        /* CdlLOC: minute, second, sector (BCD, +150 pregap), track */
        uint32_t total = lba + 150u;
        uint32_t m = total / (75u * 60u);
        uint32_t s = (total / 75u) % 60u;
        uint32_t f = total % 75u;
        psx_w8(cpu, fp_addr + 0, to_bcd(m));
        psx_w8(cpu, fp_addr + 1, to_bcd(s));
        psx_w8(cpu, fp_addr + 2, to_bcd(f));
        psx_w8(cpu, fp_addr + 3, 0);
        psx_w32(cpu, fp_addr + 4, sz);
        g_cd_cur_lba = lba;
        if (strstr(name, "ALLBIN") != NULL) g_allbin_base_lba = lba;
        printf("[PsyQ CdSearchFile] FOUND '%s' -> LBA=%u size=%u bytes\n", name, lba, sz);
        fflush(stdout);
        cpu->r[2] = fp_addr;
    } else {
        printf("[PsyQ CdSearchFile] NOT FOUND '%s'\n", name);
        fflush(stdout);
        cpu->r[2] = 0;
    }
}

static uint32_t from_bcd(uint8_t b) {
    return (uint32_t)((b >> 4) * 10u + (b & 0x0Fu));
}

void psx_hle_CdInit(PsxCpu *cpu) {
    ++g_cd_data_generation;
    g_cd_event_header_read = 0;
    g_cd_ready_cb = 0;
    g_cd_sync_cb = 0;
    g_cd_reading = 0;
    g_cd_have_raw_sec = 0;
    g_cd_str_streaming = 0;
    g_in_cd_pump = 0;
    g_dma3_cb_pending = 0;
    g_in_pump = 0;
    g_cd_dma_pos = sizeof(g_cd_dma_buf);
    cpu->r[2] = 1;
}

void psx_hle_CdReadyCallback(PsxCpu *cpu) {
    uint32_t old = g_cd_ready_cb;
    g_cd_ready_cb = cpu->r[4];
    if (old != g_cd_ready_cb) ++g_cd_data_generation;
    if (g_cd_ready_cb == 0u) {
        g_cd_reading = 0;
        g_cd_str_streaming = 0;
    }
    cpu->r[2] = old;
}

void psx_hle_CdSyncCallback(PsxCpu *cpu) {
    uint32_t old = g_cd_sync_cb;
    g_cd_sync_cb = cpu->r[4];
    cpu->r[2] = old;
}

void psx_hle_CdReadSync(PsxCpu *cpu) {
    uint32_t result = cpu->r[5];
    if (result != 0) psx_w8(cpu, result, 0x02u);
    cpu->r[2] = 0;
}

/* CD DMA/HLE transfers must honor the same guest address map as psx_r8/w8.
 * RPG00 reads a sector header into a stack buffer in the scratchpad.
 * The old RAM mask aliases 0x1F800xxx to unrelated low RAM. */
static uint8_t *psx_cd_guest_dest(PsxCpu *cpu, uint32_t addr, uint32_t len) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE && len <= PSX_RAM_SIZE - phys)
        return cpu->ram + phys;
    if (phys >= 0x1F800000u && phys < 0x1F800000u + PSX_SCRATCH_SIZE) {
        uint32_t off = phys - 0x1F800000u;
        if (len <= PSX_SCRATCH_SIZE - off)
            return cpu->scratch + off;
    }
    return NULL;
}

void psx_hle_CdGetSector(PsxCpu *cpu) {
    uint32_t dst_addr = cpu->r[4];
    uint32_t size_words = cpu->r[5];
    if (size_words > UINT32_MAX / 4u) { cpu->r[2] = 0; return; }
    uint32_t nbytes = size_words * 4u;
    if (g_cd_str_streaming) {
        uint8_t *dst = psx_cd_guest_dest(cpu, dst_addr, nbytes);
        if (dst && g_cd_dma_pos < sizeof(g_cd_dma_buf)) {
            uint32_t avail = (uint32_t)sizeof(g_cd_dma_buf) - g_cd_dma_pos;
            uint32_t take = (nbytes < avail) ? nbytes : avail;
            memcpy(dst, g_cd_dma_buf + g_cd_dma_pos, take);
            g_cd_dma_pos += take;
        }
        cpu->r[2] = 1;
        return;
    }
    if (!g_cd_have_raw_sec || g_cd_last_raw_lba != g_cd_cur_lba) {
        g_cd_have_raw_sec = 0;
        if (psx_read_iso_sector(g_cd_cur_lba, g_cd_last_raw_sec) == 0) {
            g_cd_have_raw_sec = 1;
            g_cd_last_raw_lba = g_cd_cur_lba;
        }
    }
    if (g_cd_have_raw_sec) {
        if (size_words == 3u) {
            /* 12-byte Mode2 header (BCD M, S, F, mode=0x02 + zeroed subheader) */
            uint32_t amsf = g_cd_cur_lba + 150u;
            uint8_t hdr12[12] = {
                to_bcd(amsf / (75u * 60u)),
                to_bcd((amsf / 75u) % 60u),
                to_bcd(amsf % 75u),
                0x02u, 0, 0, 0, 0, 0, 0, 0, 0
            };
            uint8_t *dst = psx_cd_guest_dest(cpu, dst_addr, 12u);
            if (!dst) { cpu->r[2] = 0; return; }
            memcpy(dst, hdr12, 12);
            if (g_cd_in_read_pump) g_cd_event_header_read = 1;
#ifdef __ANDROID__
            static unsigned scratch_headers_logged = 0;
            if ((dst_addr & 0x1FFFFFFFu) >= 0x1F800000u &&
                (dst_addr & 0x1FFFFFFFu) < 0x1F800400u &&
                scratch_headers_logged < 4u) {
                ++scratch_headers_logged;
                __android_log_print(ANDROID_LOG_INFO, "KH_PSX",
                    "CD header copied to scratchpad (sample %u)", scratch_headers_logged);
            }
#endif
        } else {
            if (nbytes > 2048u) nbytes = 2048u;
            uint8_t *dst = psx_cd_guest_dest(cpu, dst_addr, nbytes);
            if (!dst) { cpu->r[2] = 0; return; }
            memcpy(dst, g_cd_last_raw_sec, nbytes);
            if (nbytes >= 2048u) {
                g_cd_cur_lba++;
                g_cd_have_raw_sec = 0;
            }
        }
    } else {
        cpu->r[2] = 0;
        return;
    }
    cpu->r[2] = 1;
}

/* One data-ready event corresponds to one advancing physical sector. A
 * header-only callback may deliberately discard the sector body. Preserve
 * explicit seek/new command/stop and never double-advance a full read. */
static void psx_cd_finish_data_event(uint32_t lba, uint32_t generation) {
    if (!g_cd_event_header_read || !g_cd_reading || g_cd_str_streaming ||
        !g_cd_ready_cb || generation != g_cd_data_generation ||
        lba != g_cd_cur_lba || !g_cd_have_raw_sec ||
        g_cd_last_raw_lba != lba || lba == UINT32_MAX) return;
    ++g_cd_cur_lba;
    g_cd_have_raw_sec = 0;
#ifdef __ANDROID__
    static unsigned header_skip_logged = 0;
    if (header_skip_logged < 4u) {
        ++header_skip_logged;
        __android_log_print(ANDROID_LOG_INFO, "KH_PSX",
            "CD data-ready header-only advance (sample %u)", header_skip_logged);
    }
#endif
}

static void psx_pump_cd_stream(PsxCpu *cpu, int n_sectors) {
    if (!g_cd_str_streaming || g_cd_ready_cb == 0u || !g_iso_file) return;
    if (g_in_pump) return;
    g_in_pump = 1;
    uint8_t raw[2352];
    while (g_cd_str_streaming && g_cd_ready_cb != 0u && n_sectors-- > 0) {
        if (psx_read_iso_raw2352(g_cd_cur_lba, raw) != 0) {
            g_cd_str_streaming = 0;
            break;
        }
        g_cd_cur_lba++;
        uint8_t submode = raw[18];
        if ((submode & 0x04u) != 0u) {
            psx_xa_feed_raw_sector(raw);
            if (submode & 0x80u) g_cd_str_streaming = 0;
            continue;
        }
        if ((g_cd_mode & 0x20u) != 0u) {
            /* CdlModeSize1 whole-sector 2340 bytes: 4B header + 8B subheader + 2328B data */
            memcpy(g_cd_dma_buf, raw + 12, 2340u);
        } else {
            memcpy(g_cd_dma_buf, raw + 24, 2048u);
        }
        g_cd_dma_pos = 0u;
        uint32_t saved_r[32];
        uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
        memcpy(saved_r, cpu->r, sizeof(saved_r));
        psx_w8(cpu, 0x80000900u, 0x22u);
        cpu->r[4] = 1u; /* CdlDataReady */
        cpu->r[5] = 0x80000900u;
        g_in_cd_pump = 1;
        psx_call(cpu, g_cd_ready_cb);
        g_in_cd_pump = 0;
        if (g_dma3_cb_pending) {
            g_dma3_cb_pending = 0;
            if (g_dma_cb[3] != 0u && (g_dicr & (1u << 19))) {
                uint32_t d3_r[32];
                uint32_t d3_hi = cpu->hi, d3_lo = cpu->lo;
                memcpy(d3_r, cpu->r, sizeof(d3_r));
                psx_call(cpu, g_dma_cb[3]);
                memcpy(cpu->r, d3_r, sizeof(d3_r));
                cpu->hi = d3_hi;
                cpu->lo = d3_lo;
            }
        }
        memcpy(cpu->r, saved_r, sizeof(saved_r));
        cpu->hi = saved_hi;
        cpu->lo = saved_lo;
    }
    g_in_pump = 0;
}

#ifdef __ANDROID__
/* Numeric CD queue diagnostics, sampled in the guest thread only. USA RPG00
 * profile offsets confirmed from the exact executable. Never print payload. */
static uint32_t kh_cd_guest_word(PsxCpu *cpu, uint32_t offset) {
    uint32_t gp = cpu->r[28] & 0x1FFFFFFFu;
    uint32_t v = UINT32_MAX;
    if (gp < PSX_RAM_SIZE && offset <= PSX_RAM_SIZE - gp &&
        PSX_RAM_SIZE - gp - offset >= sizeof(v))
        memcpy(&v, cpu->ram + gp + offset, sizeof(v));
    return v;
}
static uint32_t kh_cd_ram_word(PsxCpu *cpu, uint32_t addr) {
    uint32_t phys = addr & 0x1FFFFFFFu, v = UINT32_MAX;
    if (phys < PSX_RAM_SIZE && PSX_RAM_SIZE-phys >= sizeof(v))
        memcpy(&v, cpu->ram+phys, sizeof(v));
    return v;
}
static void kh_cd_state(PsxCpu *cpu, unsigned phase, unsigned cmd) {
    if (g_ps1_cd_poll != 0x800B5B70u) return;
    static uint64_t prev[2] = {0,0};
    static unsigned calls[2] = {0,0};
    unsigned slot = phase != 0u;
    unsigned count = ++calls[slot];
    uint64_t now = psx_win32_now_us();
    if (count > 12u && now >= prev[slot] && now - prev[slot] < 1000000u) return;
    prev[slot] = now;
    __android_log_print(ANDROID_LOG_INFO, "KH_PSX",
        "RPG CD state phase=%u cmd=%02X count=%u mode=%02X lba=%u exp=%u remain=%u gen=%u reading=%d str=%d header=%d cached=%d cache_lba=%u ready=%08X sync=%08X timer=%u timer_calls=%u timer_suppressed=%u",
        phase,cmd,count,g_cd_mode,g_cd_cur_lba,kh_cd_guest_word(cpu,0x13dcu),
        kh_cd_guest_word(cpu,0x13d8u),g_cd_data_generation,g_cd_reading,
        g_cd_str_streaming,g_cd_event_header_read,g_cd_have_raw_sec,g_cd_last_raw_lba,
        g_cd_ready_cb,g_cd_sync_cb,kh_cd_guest_word(cpu,0x1284u),
        g_quest_timer_delivered,g_quest_timer_suppressed);
    /* Exact USA RPG00 double-buffer fields. No string or raw game payload. */
    uint32_t slot0 = kh_cd_ram_word(cpu,0x800B722Cu);
    uint32_t slot1 = kh_cd_ram_word(cpu,0x800B7238u);
    uint32_t flag0 = kh_cd_ram_word(cpu,0x800B7230u) & 0xffu;
    uint32_t flag1 = kh_cd_ram_word(cpu,0x800B723Cu) & 0xffu;
    __android_log_print(ANDROID_LOG_INFO, "KH_PSX",
        "RPG CD buffers phase=%u count=%u slot0=%u full0=%u slot1=%u full1=%u producer=%u consumer_last=%u qstate=%u",
        phase,count,slot0,flag0,slot1,flag1,kh_cd_guest_word(cpu,0x13e0u)&0xffu,
        kh_cd_guest_word(cpu,0x13e4u),kh_cd_ram_word(cpu,0x800B5B68u));
}
#endif

/* RPG00's alternating two-sector buffer is a producer/consumer queue.
 * Deliver data-ready interrupts at a physical-drive cadence after returning
 * to the guest, rather than synchronously filling all buffers in CdControl. */
static uint64_t g_quest_cd_due_us = 0;
static uint64_t g_quest_cd_last_us = 0;
static uint32_t g_quest_cd_generation = 0;
static int g_quest_cd_armed = 0;

static int psx_quest_cd_profile(void) {
    return g_ps1_cd_poll == 0x800B5B70u || g_ps1_cd_poll == 0x800B52C8u;
}

static uint64_t psx_quest_cd_interval_us(void) {
    return (g_cd_mode & 0x80u) ? 6667u : 13334u;
}

static void psx_quest_cd_arm(uint64_t now) {
    g_quest_cd_generation = g_cd_data_generation;
    g_quest_cd_last_us = now;
    g_quest_cd_due_us = now + psx_quest_cd_interval_us();
    g_quest_cd_armed = 1;
}

/* RPG00 can move its live stack into the 1 KiB scratchpad. Both local
 * regional layouts save the suspended main-RAM SP at scratch+0x3fc.
 * A CD interrupt may require a 0x130-byte callback frame plus nested calls;
 * running it on that tiny, already occupied stack can lose the header.
 * Use the suspended RAM stack below its live frame, then restore the entire
 * interrupted register context. Do not borrow arbitrary guest RAM. */
static int psx_quest_cd_irq_stack(PsxCpu *cpu, uint32_t *irq_sp) {
    uint32_t sp = cpu->r[29];
    uint32_t phys = sp & 0x1FFFFFFFu;
    if (phys >= 0x1F800000u && phys < 0x1F800000u + PSX_SCRATCH_SIZE) {
        uint32_t saved;
        memcpy(&saved, cpu->scratch + PSX_SCRATCH_SIZE - 4u, sizeof(saved));
        uint32_t main_phys = saved & 0x1FFFFFFFu;
        if ((saved & 3u) || main_phys < 0x11000u || main_phys > PSX_RAM_SIZE)
            return 0;
        /* The saved frame starts at saved SP; the interrupt grows downward. */
        *irq_sp = (saved & ~7u) - 16u;
        return 1;
    }
    if ((sp & 3u) || phys < 0x11000u || phys > PSX_RAM_SIZE) return 0;
    *irq_sp = sp;
    return 1;
}

static void psx_pump_quest_cd_data(PsxCpu *cpu) {
    if (!psx_quest_cd_profile() || !g_cd_reading || !g_cd_ready_cb ||
        g_cd_str_streaming) {
        g_quest_cd_armed = 0;
        return;
    }
    if (g_cd_in_read_pump || g_in_pump || g_in_ds_cb) return;
    uint64_t now = psx_win32_now_us();
    if (!g_quest_cd_armed || g_quest_cd_generation != g_cd_data_generation ||
        now < g_quest_cd_last_us) {
        psx_quest_cd_arm(now);
        return;
    }
    g_quest_cd_last_us = now;
    if (now < g_quest_cd_due_us) return;
    uint32_t irq_sp;
    if (!psx_quest_cd_irq_stack(cpu, &irq_sp)) {
        /* Preserve the pending event: no unsafe stack write or sector skip. */
#ifdef __ANDROID__
        static uint64_t bad_stack_last;
        if (!bad_stack_last || now < bad_stack_last || now-bad_stack_last >= 1000000u) {
            bad_stack_last = now;
            __android_log_print(ANDROID_LOG_WARN, "KH_PSX", "RPG CD IRQ waiting for valid stack sp=%08X lba=%u", cpu->r[29], g_cd_cur_lba);
        }
#endif
        return;
    }
    /* No catch-up bursts: a late host tick still dispatches just one event. */
    g_quest_cd_due_us = now + psx_quest_cd_interval_us();
    g_cd_in_read_pump = 1;
    uint32_t event_lba = g_cd_cur_lba;
    uint32_t event_generation = g_cd_data_generation;
    g_cd_event_header_read = 0;
    uint32_t saved_r[32], saved_hi = cpu->hi, saved_lo = cpu->lo, saved_pc = cpu->pc;
    memcpy(saved_r, cpu->r, sizeof(saved_r));
#ifdef __ANDROID__
    if (irq_sp != saved_r[29]) {
        static unsigned stack_switches, low_stack_switches;
        ++stack_switches;
        int low_stack = (saved_r[29] & 0x1FFFFFFFu) < 0x1F800140u;
        if (low_stack) ++low_stack_switches;
        if (stack_switches <= 8u || (low_stack && low_stack_switches <= 8u))
            __android_log_print(ANDROID_LOG_INFO, "KH_PSX", "RPG CD IRQ using RAM stack (sample %u) scratch_sp=%08X irq_sp=%08X", stack_switches, saved_r[29], irq_sp);
    }
#endif
    cpu->r[29] = irq_sp;
    const uint8_t status[8] = {0x22u,0,0,0,0,0,0,0};
    for (uint32_t i = 0; i < 8; ++i) psx_w8(cpu, 0x80000920u + i, status[i]);
    cpu->r[4] = 1u;  /* CdlDataReady */
    cpu->r[5] = 0x80000920u;
    psx_call(cpu, g_cd_ready_cb);
    memcpy(cpu->r, saved_r, sizeof(saved_r));
    cpu->hi = saved_hi; cpu->lo = saved_lo; cpu->pc = saved_pc;
    psx_cd_finish_data_event(event_lba, event_generation);
#ifdef __ANDROID__
    kh_cd_state(cpu, 1u, 6u);
#endif
    g_cd_in_read_pump = 0;
}

void psx_hle_CdControl(PsxCpu *cpu) {
    uint32_t com = cpu->r[4] & 0xFFu;
    uint32_t param = cpu->r[5];
    uint32_t result = cpu->r[6];
    if (com == 0x02u || com == 0x06u || com == 0x1Bu ||
        com == 0x08u || com == 0x09u || com == 0x15u || com == 0x16u) {
        ++g_cd_data_generation;
        g_cd_event_header_read = 0;
    }
    if ((com == 0x02u || com == 0x06u || com == 0x15u || com == 0x16u || com == 0x1Bu) && param != 0) {
        uint32_t m = from_bcd(psx_r8(cpu, param + 0));
        uint32_t s = from_bcd(psx_r8(cpu, param + 1));
        uint32_t f = from_bcd(psx_r8(cpu, param + 2));
        uint32_t total = (m * 60u + s) * 75u + f;
        g_cd_cur_lba = (total >= 150u) ? (total - 150u) : 0u;
        g_cd_have_raw_sec = 0;
    } else if (com == 0x0Du && param != 0) { /* CdlSetfilter */
        psx_xa_set_filter(psx_r8(cpu, param + 0), psx_r8(cpu, param + 1));
    } else if (com == 0x0Eu && param != 0) { /* CdlSetmode */
        g_cd_mode = psx_r8(cpu, param + 0);
        psx_xa_set_mode(g_cd_mode);
    } else if (com == 0x09u || com == 0x08u) { /* CdlPause / CdlStop */
        psx_xa_stop();
        g_cd_reading = 0;
        g_cd_str_streaming = 0;
        g_in_cd_pump = 0;
        g_dma3_cb_pending = 0;
        g_last_cd_tick = 0;
        g_cd_sec_accum = 0;
        g_fmv_vs_polls = 0;
    }
    uint8_t resbuf[8] = { 0x02u, 0, 0, 0, 0, 0, 0, 0 };
    if (com == 0x11u) { /* CdlGetlocP: track, index, rel M/S/F, abs M/S/F (BCD) */
        uint32_t lba = psx_xa_get_lba();
        if (lba == 0) lba = g_cd_cur_lba;
        uint32_t amsf = lba + 150u;
        resbuf[0] = 0x01u;
        resbuf[1] = 0x01u;
        resbuf[2] = to_bcd(lba / (75u * 60u));
        resbuf[3] = to_bcd((lba / 75u) % 60u);
        resbuf[4] = to_bcd(lba % 75u);
        resbuf[5] = to_bcd(amsf / (75u * 60u));
        resbuf[6] = to_bcd((amsf / 75u) % 60u);
        resbuf[7] = to_bcd(amsf % 75u);
    } else if (com == 0x10u) { /* CdlGetlocL: abs M/S/F, mode */
        uint32_t lba = psx_xa_get_lba();
        if (lba == 0) lba = g_cd_cur_lba;
        uint32_t amsf = lba + 150u;
        resbuf[0] = to_bcd(amsf / (75u * 60u));
        resbuf[1] = to_bcd((amsf / 75u) % 60u);
        resbuf[2] = to_bcd(amsf % 75u);
        resbuf[3] = 0x02u;
    }
    if (result != 0) {
        for (uint32_t i = 0; i < 8; i++) psx_w8(cpu, result + i, resbuf[i]);
    }
    int is_data_read = 0;
    int is_str_read = 0;
    if (com == 0x06u || com == 0x1Bu) {
        if (psx_xa_is_mode_enabled() && g_cd_ready_cb == 0u) {
            psx_xa_start(g_cd_cur_lba);
        } else if (g_cd_ready_cb != 0u) {
            if ((g_cd_mode & 0x40u) != 0u) {
                g_cd_reading = 1;
                g_cd_str_streaming = 1;
                g_last_cd_tick = 0;
                g_cd_sec_accum = 0;
                g_fmv_vs_polls = 0;
                g_ps1_vb_poll_cnt = 0;
                g_ps1_str_poll_cnt = 0;
                is_str_read = 1;
            } else {
                g_cd_reading = 1;
                g_ps1_vb_poll_cnt = 0;
                g_ps1_str_poll_cnt = 0;
                is_data_read = 1;
            }
        }
    }
#ifdef __ANDROID__
    kh_cd_state(cpu, 0u, com);
#endif
    uint32_t cb = g_cd_sync_cb;
    if (cb != 0) {
        for (uint32_t i = 0; i < 8; i++) psx_w8(cpu, 0x80000900u + i, resbuf[i]);
        uint32_t saved_ra = cpu->r[31];
        uint32_t saved_a0 = cpu->r[4];
        uint32_t saved_a1 = cpu->r[5];
        uint32_t saved_s[8];
        for (int i = 0; i < 8; i++) saved_s[i] = cpu->r[16 + i];
        cpu->r[4] = 2u; /* CdlComplete */
        cpu->r[5] = 0x80000900u;
        psx_call(cpu, cb);
        for (int i = 0; i < 8; i++) cpu->r[16 + i] = saved_s[i];
        cpu->r[31] = saved_ra;
        cpu->r[4] = saved_a0;
        cpu->r[5] = saved_a1;
    }
    if (is_str_read) {
        /* Pre-pump 8 sectors so Frame 0 is ready before first StGetNext */
        psx_pump_cd_stream(cpu, 8);
        cpu->r[2] = 1;
        return;
    }
    if (is_data_read && psx_quest_cd_profile()) {
        psx_quest_cd_arm(psx_win32_now_us());
        cpu->r[2] = 1;
        return;
    }
    if (is_data_read && !g_cd_in_read_pump && g_cd_ready_cb != 0) {
        g_cd_in_read_pump = 1;
        uint32_t saved_ra = cpu->r[31];
        uint32_t saved_a0 = cpu->r[4];
        uint32_t saved_a1 = cpu->r[5];
        uint32_t saved_s[8];
        for (int i = 0; i < 8; i++) saved_s[i] = cpu->r[16 + i];
        for (int n = 0; n < 4096 && g_cd_reading && g_cd_ready_cb != 0 && !g_cd_str_streaming; n++) {
            uint32_t event_lba = g_cd_cur_lba;
            uint32_t event_generation = g_cd_data_generation;
            g_cd_event_header_read = 0;
            uint8_t rres[8] = { 0x22u, 0, 0, 0, 0, 0, 0, 0 };
            for (uint32_t i = 0; i < 8; i++) psx_w8(cpu, 0x80000920u + i, rres[i]);
            cpu->r[4] = 1u; /* CdlDataReady */
            cpu->r[5] = 0x80000920u;
            psx_call(cpu, g_cd_ready_cb);
            psx_cd_finish_data_event(event_lba, event_generation);
#ifdef __ANDROID__
            kh_cd_state(cpu, 1u, com);
#endif
        }
        for (int i = 0; i < 8; i++) cpu->r[16 + i] = saved_s[i];
        cpu->r[31] = saved_ra;
        cpu->r[4] = saved_a0;
        cpu->r[5] = saved_a1;
        g_cd_in_read_pump = 0;
    }
    cpu->r[2] = 1;
}

void psx_hle_CdSync(PsxCpu *cpu) {
    uint32_t result = cpu->r[5];
    if (result != 0) psx_w8(cpu, result, 0x02u);
    cpu->r[2] = 2; /* CdlComplete */
}

void psx_hle_CdRead(PsxCpu *cpu) {
    /* int CdRead(int sectors, u_long *buf, int mode) */
    uint32_t sectors = cpu->r[4];
    uint32_t buf_addr = cpu->r[5];
    uint32_t mode = cpu->r[6];
    printf("[PsyQ CdRead] sectors=%u dst=0x%08X mode=0x%X (cur_lba=%u)\n",
           sectors, buf_addr, mode, g_cd_cur_lba);
    fflush(stdout);
    uint8_t sec[2048];
    for (uint32_t i = 0; i < sectors; i++) {
        if (psx_read_iso_sector(g_cd_cur_lba + i, sec) == 0) {
            uint32_t dst = (buf_addr + i * 2048u) & PSX_RAM_MASK;
            if (dst + 2048u <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + dst, sec, 2048);
            }
        }
    }
    g_cd_cur_lba += sectors;
    cpu->r[2] = 1;
}

static uint32_t g_resetgraph_log = 0;

void psx_hle_ResetGraph(PsxCpu *cpu) {
    if (++g_resetgraph_log <= 6) {
        printf("[PsyQ ResetGraph] mode=%u (installing synthetic GPU_cb vtable @ 0x80000800)\n", cpu->r[4]);
        fflush(stdout);
    }
    /* Populate synthetic GPU_cb vtable at 0x80000800 with 0x8000F000 + slot*4 */
    uint32_t vtbl = 0x80000800u;
    for (uint32_t i = 0; i < 16; i++) {
        psx_w32(cpu, vtbl + i * 4u, 0x8000F000u + i * 4u);
    }
    /* Point GPU_cb global to our synthetic vtable */
    if (g_s12_prog_rom) psx_w32(cpu, 0x8013AE0Cu, vtbl);
    else {
        psx_w32(cpu, g_ps1_gpu_cb, vtbl);
        psx_w16(cpu, g_ps1_gpu_max_w, 1024u);      /* libgpu GPU_MAX_W */
        psx_w16(cpu, g_ps1_gpu_max_w + 2u, 512u);  /* libgpu GPU_MAX_H */
    }
    (void)g_vram;
    cpu->r[2] = 0;
}

void psx_hle_VSyncCallback(PsxCpu *cpu) {
    uint32_t old = g_vsync_cb;
    g_vsync_cb = cpu->r[4];
    printf("[PsyQ VSyncCallback] cb=0x%08X (old=0x%08X, ra=0x%08X)\n", g_vsync_cb, old, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = old;
}

void psx_hle_load_allbin(PsxCpu *cpu) {
    /* void *load_allbin(int file_id, void *dst_ram, int flag) */
    uint32_t file_id = cpu->r[4];
    uint32_t dst_ram = cpu->r[5];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    uint32_t lba = w0 >> 8;
    uint32_t flg = w0 & 0xFFu;
    printf("[ALLBIN Load] id=%3u lba=%5u flg=%u size=%7u -> RAM 0x%08X\n",
           file_id, lba, flg, sz, dst_ram);
    fflush(stdout);
    uint32_t rem = sz;
    uint32_t cur_lba = lba;
    uint32_t cur_dst = dst_ram & PSX_RAM_MASK;
    uint8_t sec[2048];
    while (rem > 0) {
        if (psx_read_iso_sector(cur_lba, sec) != 0) break;
        uint32_t take = (rem < 2048u) ? rem : 2048u;
        if (cur_dst + take <= PSX_RAM_SIZE) {
            memcpy(cpu->ram + cur_dst, sec, take);
        }
        cur_dst += take;
        rem -= take;
        cur_lba++;
    }
    cpu->r[2] = dst_ram + sz;
}

void psx_hle_allbin_open(PsxCpu *cpu) {
    /* void allbin_open(int file_id) */
    uint32_t file_id = cpu->r[4];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    g_allbin_stream_id   = file_id;
    g_allbin_stream_lba  = w0 >> 8;
    g_allbin_stream_size = sz;
    g_allbin_stream_pos  = 0;
    psx_w32(cpu, g_ps1_allbin_id, file_id);
    psx_w32(cpu, g_ps1_allbin_pos, 0);
    printf("[ALLBIN Open] id=%3u lba=%u size=%7u (ra=0x%08X)\n",
           file_id, g_allbin_stream_lba, sz, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = 0;
}

void psx_hle_allbin_seek(PsxCpu *cpu) {
    /* void allbin_seek(uint32_t offset) @ 0x800638F0 */
    g_allbin_stream_pos = cpu->r[4];
    psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
    cpu->r[2] = 0;
}

void psx_hle_allbin_read(PsxCpu *cpu) {
    /* int allbin_read(void *dst, uint32_t len) @ 0x800639CC */
    uint32_t dst_addr = cpu->r[4];
    uint32_t len = cpu->r[5];
    if (psx_r32(cpu, cpu->r[28] + g_ps1_lzss_gp_off) != 0) {
        /* LZSS memory-stream mode: delegate to native lifted lzss_read(0, dst, len) */
        uint32_t saved_ra = cpu->r[31];
        cpu->r[4] = 0u;
        cpu->r[5] = dst_addr;
        cpu->r[6] = len;
        psx_call(cpu, g_ps1_lzss_read);
        cpu->r[31] = saved_ra;
        return;
    }
    if (g_allbin_stream_pos == 0 || len > 10000) {
        printf("  [ALLBIN Read] id=%u pos=%u len=%u -> dst=0x%08X\n",
               g_allbin_stream_id, g_allbin_stream_pos, len, dst_addr);
        fflush(stdout);
    }
    uint32_t done = 0;
    if (dst_addr < 0x1F800000u) {
        g_allbin_stream_pos += len;
        psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
        cpu->r[2] = len;
        return;
    }
    uint8_t sec[2048];
    while (done < len) {
        uint32_t abs_pos = g_allbin_stream_pos + done;
        uint32_t sec_idx = abs_pos / 2048u;
        uint32_t sec_off = abs_pos % 2048u;
        uint32_t take = 2048u - sec_off;
        if (take > len - done) take = len - done;
        if (psx_read_iso_sector(g_allbin_stream_lba + sec_idx, sec) != 0) break;
        uint32_t cur_dst = dst_addr + done;
        if ((cur_dst & 0x1FFFFFFFu) >= 0x1F800000u && (cur_dst & 0x1FFFFFFFu) < 0x1F800400u) {
            uint32_t sp_off = (cur_dst & 0x1FFFFFFFu) - 0x1F800000u;
            if (sp_off + take <= 1024u) {
                memcpy(cpu->scratch + sp_off, sec + sec_off, take);
            }
        } else {
            uint32_t dst_phys = cur_dst & PSX_RAM_MASK;
            if (dst_phys + take <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + dst_phys, sec + sec_off, take);
            }
        }
        done += take;
    }
    g_allbin_stream_pos += done;
    psx_w32(cpu, g_ps1_allbin_pos, g_allbin_stream_pos);
    cpu->r[2] = done;
}

void psx_hle_allbin_async_load(PsxCpu *cpu) {
    /* handle = allbin_async_load(file_id, dst_ram, sec_off, num_secs) */
    uint32_t file_id  = cpu->r[4];
    uint32_t dst_ram  = cpu->r[5];
    uint32_t sec_off  = cpu->r[6];
    uint32_t num_secs = cpu->r[7];
    uint32_t tbl = g_ps1_allbin_tbl + file_id * 8u;
    uint32_t w0 = psx_r32(cpu, tbl);
    uint32_t sz = psx_r32(cpu, tbl + 4u);
    uint32_t lba = (w0 >> 8) + sec_off;
    uint32_t bytes = (num_secs != 0) ? (num_secs * 2048u) : sz;
    printf("[ALLBIN Async] id=%3u lba=%5u bytes=%7u -> RAM 0x%08X (ra=0x%08X)\n",
           file_id, lba, bytes, dst_ram, cpu->r[31]);
    fflush(stdout);
    if (dst_ram >= 0x80000000u) {
        uint32_t rem = bytes;
        uint32_t cur_lba = lba;
        uint32_t cur_dst = dst_ram & PSX_RAM_MASK;
        uint8_t sec[2048];
        while (rem > 0) {
            if (psx_read_iso_sector(cur_lba, sec) != 0) break;
            uint32_t take = (rem < 2048u) ? rem : 2048u;
            if (cur_dst + take <= PSX_RAM_SIZE) {
                memcpy(cpu->ram + cur_dst, sec, take);
            }
            cur_dst += take;
            rem -= take;
            cur_lba++;
        }
    }
    /* Return valid non-zero handle */
    cpu->r[2] = 0x80000900u;
}

void psx_hle_allbin_close(PsxCpu *cpu) {
    printf("[ALLBIN Close] id=%3u pos=%u/%u (ra=0x%08X)\n",
           g_allbin_stream_id, g_allbin_stream_pos, g_allbin_stream_size, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = 0;
}

void psx_hle_SsVabOpenHead(PsxCpu *cpu) {
    /* short SsVabOpenHead(u_char *addr, short vabid) -> returns vabid (0) */
    cpu->r[2] = 0;
}

void psx_hle_SsVabTransBody(PsxCpu *cpu) {
    /* short SsVabTransBody(u_char *addr, short vabid) -> returns vabid */
    cpu->r[2] = cpu->r[5];
}

void psx_hle_SsVabTransCompleted(PsxCpu *cpu) {
    /* short SsVabTransCompleted(short immediateFlag) -> 1 = completed */
    cpu->r[2] = 1;
}

void psx_notify_drawsync(PsxCpu *cpu) {
    if (g_drawsync_cb != 0 && !g_in_ds_cb) {
        g_in_ds_cb = 1;
        uint32_t saved_r[32];
        memcpy(saved_r, cpu->r, sizeof(saved_r));
        psx_call(cpu, g_drawsync_cb);
        memcpy(cpu->r, saved_r, sizeof(saved_r));
        g_in_ds_cb = 0;
    }
}

#ifdef __ANDROID__
static uint64_t g_kh_diag_start_us;
static uint32_t g_kh_diag_start_ot, g_kh_diag_start_vblank;
static unsigned g_kh_diag_calls, g_kh_diag_waits, g_kh_diag_mode2;
static unsigned g_kh_diag_pad_samples, g_kh_diag_jvs_samples, g_kh_diag_input_samples;
static int g_kh_diag_arcade = -1, g_kh_diag_capped = -1;

static void kh_diag_vsync(int mode, uint32_t ot) {
    if (g_headless) return;
    /* Avoid a clock query for every fast guest poll. */
    static unsigned sample_counter;
    if (g_kh_diag_start_us && (++sample_counter & 63u) != 0u) {
        g_kh_diag_calls++;
        if (mode >= 0) g_kh_diag_waits++;
        if (mode >= 2) g_kh_diag_mode2++;
        return;
    }
    uint64_t now = psx_win32_now_us();
    int arcade = g_s12_prog_rom != NULL;
    int capped = psx_win32_is_fps_capped();
    if (!g_kh_diag_start_us || now < g_kh_diag_start_us ||
        ot < g_kh_diag_start_ot || g_vblank_counter < g_kh_diag_start_vblank ||
        arcade != g_kh_diag_arcade || capped != g_kh_diag_capped) {
        g_kh_diag_start_us = now;
        g_kh_diag_start_ot = ot;
        g_kh_diag_start_vblank = g_vblank_counter;
        g_kh_diag_arcade = arcade;
        g_kh_diag_capped = capped;
        g_kh_diag_calls = g_kh_diag_waits = g_kh_diag_mode2 = 0;
        g_kh_diag_pad_samples = g_kh_diag_jvs_samples = g_kh_diag_input_samples = 0;
    }
    g_kh_diag_calls++;
    if (mode >= 0) g_kh_diag_waits++;
    if (mode >= 2) g_kh_diag_mode2++;
    uint64_t elapsed = now - g_kh_diag_start_us;
    if (elapsed >= 2000000u) {
        atomic_fetch_add_explicit(&g_diag_heartbeat, 1u, memory_order_relaxed);
        __android_log_print(ANDROID_LOG_INFO, "KH_EHRGEIZ_DIAG",
          "arcade=%d capped=%d elapsed_ms=%llu ot_delta=%u vb_delta=%u vsync_calls=%u wait_calls=%u mode2plus=%u input_samples=%u host_dir=%u jvs_dir=%u",
          arcade, capped, (unsigned long long)(elapsed/1000u),
          ot-g_kh_diag_start_ot, g_vblank_counter-g_kh_diag_start_vblank,
          g_kh_diag_calls,g_kh_diag_waits,g_kh_diag_mode2,g_kh_diag_input_samples,
          g_kh_diag_pad_samples,g_kh_diag_jvs_samples);
        g_kh_diag_start_us = now;
        g_kh_diag_start_ot = ot;
        g_kh_diag_start_vblank = g_vblank_counter;
        g_kh_diag_calls = g_kh_diag_waits = g_kh_diag_mode2 = 0;
        g_kh_diag_pad_samples = g_kh_diag_jvs_samples = g_kh_diag_input_samples = 0;
    }
}
#endif

void psx_hle_VSync(PsxCpu *cpu) {
    if (psx_quest_cd_profile() && g_cd_reading && !g_cd_str_streaming)
        psx_pump_quest_cd_data(cpu);
    int mode = (int)cpu->r[4];
    if (mode >= 0) {
        g_ps1_vb_poll_cnt = 0;
        g_ps1_str_poll_cnt = 0;
    }
    uint32_t ot_f = psx_gpu_get_ot_count();
    int is_new_ot = (ot_f != g_last_present_ot);
#ifdef __ANDROID__
    kh_diag_vsync(mode, ot_f);
#endif
    if (mode < 0 && (!is_new_ot || g_cd_str_streaming)) {
        if (g_cd_str_streaming) {
            if (!g_headless && psx_win32_is_fps_capped()) {
                uint64_t now_tick = psx_win32_vblank_tick();
                if (g_last_cd_tick == 0) {
                    g_last_cd_tick = now_tick;
                    g_last_audio_tick = now_tick;
                }
                if (now_tick <= g_last_cd_tick) {
                    if (++g_fmv_vs_polls >= 2u) {
                        g_fmv_vs_polls = 0;
                        now_tick = psx_win32_wait_vblank(g_last_cd_tick + 1u);
                        if (psx_win32_should_quit()) {
                            psx_audio_shutdown();
                            printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
                            fflush(stdout);
                            exit(0);
                        }
                        uint16_t p1 = psx_win32_poll_pad1();
                        uint16_t p2 = psx_win32_poll_pad2();
#ifdef PSX_USE_SDL
                        if (psx_win32_poll_menu()) {
                            int mres = psx_launcher_open_ingame();
                            if (mres == 1) {
                                psx_sdl_request_quit();
                            } else if (mres == 2) {
                                psx_request_return_to_launcher();
                            }
                            psx_win32_reset_vblank_clock();
                            g_last_cd_tick = 0;
                            g_last_vsync_tick = 0;
                            g_last_audio_tick = 0;
                            now_tick = psx_win32_vblank_tick();
                        }
#endif
                        if (g_is_ez00) {
                            psx_w16(cpu, g_ps1_pad_raw, p1);
                            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp0, 0u);
                            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp1, 1u);
                            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp2, 0u);
                        }
                        if (g_bios_pad_buf1) {
                            psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                            psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                            psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~((p1 >> 8) & 0xFFu) & 0xFFu));
                            psx_w8(cpu, g_bios_pad_buf1 + 3, (uint8_t)(~(p1 & 0xFFu) & 0xFFu));
                            if (g_bios_pad_buf2) {
                                psx_w8(cpu, g_bios_pad_buf2 + 0, 0x00u);
                                psx_w8(cpu, g_bios_pad_buf2 + 1, 0x41u);
                                psx_w8(cpu, g_bios_pad_buf2 + 2, (uint8_t)(~((p2 >> 8) & 0xFFu) & 0xFFu));
                                psx_w8(cpu, g_bios_pad_buf2 + 3, (uint8_t)(~(p2 & 0xFFu) & 0xFFu));
                            }
                        }
                    }
                } else {
                    g_fmv_vs_polls = 0;
                }
                if (now_tick > g_last_cd_tick) {
                    uint64_t d = now_tick - g_last_cd_tick;
                    if (d > 4u) d = 4u;
                    g_last_cd_tick = now_tick;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                    int pump_n = (int)(g_cd_sec_accum / 2u);
                    g_cd_sec_accum %= 2u;
                    if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                    for (uint64_t ti = 0; ti < d; ti++) {
                        psx_audio_step_frame();
                    }
                    g_last_audio_tick = now_tick;
                }
                g_vblank_counter = (uint32_t)now_tick;
                cpu->r[2] = (uint32_t)now_tick;
                return;
            }
            if (++g_fmv_vs_polls >= 2u) {
                g_fmv_vs_polls = 0;
                ++g_vblank_counter;
                g_cd_sec_accum += 5u;
                int pump_n = (int)(g_cd_sec_accum / 2u);
                g_cd_sec_accum %= 2u;
                if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                if (g_headless && psx_mdec_get_mb_count() >= 4500u && g_bios_pad_buf1) {
                    psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                    psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                    psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~(0x0800u >> 8) & 0xFFu));
                    psx_w8(cpu, g_bios_pad_buf1 + 3, 0xFFu);
                }
                psx_audio_step_frame();
            }
            cpu->r[2] = g_vblank_counter;
            return;
        }
        if (!g_headless && psx_win32_is_fps_capped()) {
            cpu->r[2] = (uint32_t)psx_win32_vblank_tick();
        } else {
            cpu->r[2] = ++g_vblank_counter;
        }
        return;
    }
    g_fmv_vs_polls = 0;
    uint32_t wait_v = (mode >= 2) ? (uint32_t)(mode > 60 ? 60 : mode) : 1u;
    int should_present = 0;
    if (is_new_ot) {
        g_last_present_ot = ot_f;
        g_stale_vsyncs = 0;
        should_present = 1;
    } else if (g_cd_str_streaming) {
        should_present = 1;
    } else if (mode >= 0 && ++g_stale_vsyncs >= 2) {
        g_stale_vsyncs = 0;
        should_present = 1;
    }
    uint16_t pad1 = g_pad1_override;
    uint16_t pad2 = 0;
    uint64_t dt_ticks = is_new_ot ? 1u : 0u;
    if (!g_headless) {
        if (should_present) {
            const uint16_t *vram = NULL;
            int dx = 0, dy = 0, dw = 360, dh = 480;
            psx_gpu_get_display(&vram, &dx, &dy, &dw, &dh);
            if (is_new_ot && psx_gpu_get_tween() && !psx_gpu_is_rgb24() && psx_win32_is_fps_capped()) {
                uint64_t now_t = psx_win32_vblank_tick();
                int is_30fps = (wait_v >= 2u) || (g_last_ot_tick != 0 && (now_t - g_last_ot_tick) >= 2u);
                g_last_ot_tick = now_t;
                if (is_30fps && psx_gpu_render_tween_frame()) {
                    psx_gpu_set_present_tween(1);
                    psx_win32_present(vram, dx, dy, dw, dh);
                    psx_gpu_set_present_tween(0);
                    psx_win32_wait_vblank(now_t + 1u);
                }
            } else if (is_new_ot && psx_win32_is_fps_capped()) {
                g_last_ot_tick = psx_win32_vblank_tick();
            }
            psx_win32_present(vram, dx, dy, dw, dh);
        }
        pad1 = psx_win32_poll_pad1();
        pad2 = psx_win32_poll_pad2();
#ifdef PSX_USE_SDL
        if (psx_win32_poll_menu()) {
            int mres = psx_launcher_open_ingame();
            if (mres == 1) {
                psx_sdl_request_quit();
            } else if (mres == 2) {
                psx_request_return_to_launcher();
            }
            psx_win32_reset_vblank_clock();
            g_last_vsync_tick = 0;
            g_last_audio_tick = 0;
        }
#endif
        if (psx_win32_should_quit()) {
            psx_audio_shutdown();
            printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
            fflush(stdout);
            exit(0);
        }
        if (mode >= 0 && psx_win32_is_fps_capped()) {
            uint64_t cur = psx_win32_vblank_tick();
            if (g_last_vsync_tick == 0) {
                g_last_vsync_tick = cur;
                g_last_audio_tick = cur;
            }
            uint64_t target = (mode >= 2) ? (g_last_vsync_tick + wait_v) : (cur + 1u);
            if (target <= cur) target = cur + 1u;
            uint64_t now_tick = psx_win32_wait_vblank(target);
            if (psx_win32_should_quit()) {
                psx_audio_shutdown();
                printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
                fflush(stdout);
                exit(0);
            }
            dt_ticks = (now_tick > g_last_audio_tick) ? (now_tick - g_last_audio_tick) : 1u;
            if (dt_ticks > 8u) dt_ticks = 8u;
            g_last_vsync_tick = now_tick;
            g_last_audio_tick = now_tick;
            g_vblank_counter = (uint32_t)now_tick;
        } else if (psx_win32_is_fps_capped()) {
            uint64_t now_tick = psx_win32_vblank_tick();
            dt_ticks = (now_tick > g_last_audio_tick) ? (now_tick - g_last_audio_tick) : 0u;
            if (dt_ticks > 8u) dt_ticks = 8u;
            if (dt_ticks > 0u) g_last_audio_tick = now_tick;
            g_vblank_counter = (uint32_t)now_tick;
        } else {
            g_vblank_counter += (mode >= 0) ? wait_v : 1u;
        }
    } else {
        g_vblank_counter += (mode >= 0) ? wait_v : 1u;
    }
    if (1) {
        if (g_s12_prog_rom != NULL) {
            /* Namco System 12 (Arcade EG3/Ver.A) JVS Coin + P1/P2 Input Injection */
            int new_frame = (ot_f != g_s12_last_ot);
            g_s12_last_ot = ot_f;
            if (!g_headless) {
                if (!g_arc_credits_applied && g_arc_start_credits > 0) {
                    g_s12_coin_count = (uint16_t)g_arc_start_credits;
                    g_arc_credits_applied = 1;
                }
                if (g_arc_free_play && g_s12_coin_count < 9) {
                    g_s12_coin_count = 9;
                }
                uint16_t sel_now = (pad1 | pad2) & 0x0100u;
                if (psx_win32_poll_arcade_coin() || (sel_now && !g_s12_prev_sel)) {
                    g_s12_coin_count++;
                }
                g_s12_prev_sel = sel_now;
            } else {
                if (new_frame && ot_f == 660) g_s12_coin_count += 2; /* Insert 2 coins */
                if (ot_f >= 680 && ot_f <= 688) pad1 |= 0x0800u; /* P1 Start */
                if (new_frame && ot_f == 760) {
                    psx_dump_ppm_rel("vram_arcade_cs.ppm", "frame_arcade_cs.ppm");
                }
                if (ot_f >= 780 && ot_f <= 788) pad1 |= 0x0040u; /* Button 1 (Confirm Fighter) */
            }
            /* Translate standard PsyQ pad1/pad2 bitmask -> Namco System 12 JVS 0x1F083140/3142 */
            uint16_t jvs_p1 = 0, jvs_p2 = 0;
            if (pad1 & 0x1000u) jvs_p1 |= 0x2000u; /* Up */
            if (pad1 & 0x4000u) jvs_p1 |= 0x1000u; /* Down */
            if (pad1 & 0x8000u) jvs_p1 |= 0x0800u; /* Left */
            if (pad1 & 0x2000u) jvs_p1 |= 0x0400u; /* Right */
            if (pad1 & 0x0040u) jvs_p1 |= 0x0200u; /* Btn1 / Cross / Low */
            if (pad1 & 0x0010u) jvs_p1 |= 0x0100u; /* Btn2 / Triangle / High */
            if (pad1 & 0x0080u) jvs_p1 |= 0x0080u; /* Btn3 / Square / Special */
            if (pad1 & 0x0028u) jvs_p1 |= 0x0040u; /* Btn4 / Circle or R1 / Guard */
            if (pad1 & 0x0100u) jvs_p1 |= 0x0020u; /* Select */
            if (pad1 & 0x0001u) jvs_p1 |= 0x0010u; /* L2 */
            if (pad1 & 0x0004u) jvs_p1 |= 0x0008u; /* L1 */
            if (pad1 & 0x0002u) jvs_p1 |= 0x0004u; /* R2 */
            if (pad1 & 0x0800u) jvs_p1 |= 0x8000u; /* P1 Start */

            if (pad2 & 0x1000u) jvs_p2 |= 0x2000u;
            if (pad2 & 0x4000u) jvs_p2 |= 0x1000u;
            if (pad2 & 0x8000u) jvs_p2 |= 0x0800u;
            if (pad2 & 0x2000u) jvs_p2 |= 0x0400u;
            if (pad2 & 0x0040u) jvs_p2 |= 0x0200u;
            if (pad2 & 0x0010u) jvs_p2 |= 0x0100u;
            if (pad2 & 0x0080u) jvs_p2 |= 0x0080u;
            if (pad2 & 0x0028u) jvs_p2 |= 0x0040u;
            if (pad2 & 0x0100u) jvs_p2 |= 0x0020u;
            if (pad2 & 0x0001u) jvs_p2 |= 0x0010u;
            if (pad2 & 0x0004u) jvs_p2 |= 0x0008u;
            if (pad2 & 0x0002u) jvs_p2 |= 0x0004u;
            if (pad2 & 0x0800u) jvs_p2 |= 0x8000u;

#ifdef __ANDROID__
            if (!g_headless && new_frame) {
                g_kh_diag_input_samples++;
                if (pad1 & 0xF000u) g_kh_diag_pad_samples++;
                if (jvs_p1 & 0x3C00u) g_kh_diag_jvs_samples++;
            }
#endif
            g_s12_h8_ram[0x3140] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3141] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3142] = (uint8_t)(jvs_p2 & 0xFFu);
            g_s12_h8_ram[0x3143] = (uint8_t)(jvs_p2 >> 8);
            g_s12_h8_ram[0x3382] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3383] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3384] = (uint8_t)(jvs_p2 & 0xFFu);
            g_s12_h8_ram[0x3385] = (uint8_t)(jvs_p2 >> 8);
            g_s12_h8_ram[0x3900] = (uint8_t)(g_s12_coin_count & 0xFFu);
            g_s12_h8_ram[0x3901] = (uint8_t)(g_s12_coin_count >> 8);
            {
                uint16_t s12_sys = 0;
                if ((g_arc_test_mode && ot_f >= 2u) || (!g_headless && psx_win32_poll_arcade_test()))
                    s12_sys |= 0x0040u; /* Test switch (func_8001BE14 tests 0x8040) */
                if (!g_headless && psx_win32_poll_arcade_service())
                    s12_sys |= 0x0020u; /* Service switch */
                g_s12_h8_ram[0x3380] = (uint8_t)(s12_sys & 0xFFu);
                g_s12_h8_ram[0x3381] = (uint8_t)(s12_sys >> 8);
            }
            if (new_frame && g_arc_nvram_dirty && (ot_f % 180u) == 0u) {
                psx_save_arcade_nvram();
            }
            /* Also inject directly into Arcade EG3 processed P1 pad struct (0x80155410 / 0x801B16F8) */
            if (new_frame) {
                uint16_t trig1 = pad1 & (uint16_t)(~g_s12_prev_pad1);
                g_s12_prev_pad1 = pad1;
                psx_w16(cpu, 0x80155410u, pad1);
                psx_w16(cpu, 0x801B16F8u, pad1);
                psx_w16(cpu, 0x801B16FAu, trig1);
                psx_w16(cpu, 0x801B1700u, pad1);
                // Character select reads direction pulses from the repeat field.
                // The held and press writes above bypass the guest's edge calculation.
                const uint16_t direction_mask = 0xF000u;
                uint16_t repeat = psx_r16(cpu, 0x801B16FEu);
                psx_w16(cpu, 0x801B16FEu,
                        (uint16_t)((repeat & ~direction_mask) | (trig1 & direction_mask)));
                if (psx_h8_is_active()) {
                    for (uint64_t ti = 0; ti < (dt_ticks > 0 ? dt_ticks : 1u); ti++) {
                        psx_h8_step_cycles(282240);
                        psx_h8_vblank_irq();
                        psx_audio_step_frame();
                    }
                }
            }
        } else {
            if (g_headless && g_is_ez00) {
                /* Headless test script: Start on Title -> clean Character Select dump -> Cross to enter 3D Fight! */
                if (ot_f >= 130 && ot_f <= 136) pad1 |= 0x0800u; /* Start */
                if (ot_f == 195) {
                    psx_dump_ppm_rel("vram_charselect.ppm", "frame_charselect.ppm");
                }
                if (ot_f >= 210 && ot_f <= 216) pad1 |= 0x0040u; /* Cross (pick Godhand & enter 3D Arena!) */
            }
            if (g_is_ez00) {
                /* Inject P1 controller state into EZ00.EXE's raw pad buffer */
                psx_w16(cpu, g_ps1_pad_raw, pad1);
                psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp0, 0u);
                psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp1, 1u);
                psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp2, 0u);
            }
            if (g_bios_pad_buf1) {
                /* Inject standard PS1 digital pad (active-low: buf[2]=hi(D-pad/Start/Sel), buf[3]=lo(Face/Shldr)) */
                psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~((pad1 >> 8) & 0xFFu) & 0xFFu));
                psx_w8(cpu, g_bios_pad_buf1 + 3, (uint8_t)(~(pad1 & 0xFFu) & 0xFFu));
                if (g_bios_pad_buf2) {
                    psx_w8(cpu, g_bios_pad_buf2 + 0, 0x00u);
                    psx_w8(cpu, g_bios_pad_buf2 + 1, 0x41u);
                    psx_w8(cpu, g_bios_pad_buf2 + 2, (uint8_t)(~((pad2 >> 8) & 0xFFu) & 0xFFu));
                    psx_w8(cpu, g_bios_pad_buf2 + 3, (uint8_t)(~(pad2 & 0xFFu) & 0xFFu));
                }
            }
            if (g_cd_str_streaming) {
                if (!g_headless && psx_win32_is_fps_capped()) {
                    uint64_t cur_t = g_last_vsync_tick;
                    uint64_t d = (cur_t > g_last_cd_tick) ? (cur_t - g_last_cd_tick) : 0u;
                    if (d > 4u) d = 4u;
                    g_last_cd_tick = cur_t;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                } else {
                    uint64_t d = (dt_ticks > 0u) ? dt_ticks : 1u;
                    g_cd_sec_accum += (uint32_t)(d * 5u);
                }
                int pump_n = (int)(g_cd_sec_accum / 2u);
                g_cd_sec_accum %= 2u;
                if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                if (g_headless && psx_mdec_get_mb_count() >= 4500u && g_bios_pad_buf1) {
                    psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                    psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                    psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~(0x0800u >> 8) & 0xFFu));
                    psx_w8(cpu, g_bios_pad_buf1 + 3, 0xFFu);
                }
            }
            for (uint64_t ti = 0; ti < (g_headless ? 1u : dt_ticks); ti++) {
                psx_audio_step_frame();
            }
        }

        if (g_vsync_cb != 0) {
            uint32_t saved_ra = cpu->r[31];
            uint32_t saved_a0 = cpu->r[4];
            psx_call(cpu, g_vsync_cb);
            cpu->r[31] = saved_ra;
            cpu->r[4] = saved_a0;
        }
        if (g_headless && g_headless_max_frames > 0 && ot_f >= g_headless_max_frames) {
            if (psx_h8_is_active()) {
                uint64_t hi = 0; uint32_t cw = 0, hu = 0;
                psx_h8_get_stats(&hi, &cw, &hu);
                printf("[SYS12-H8] Stats: insns=%llu c352_writes=%u unimpl=%u pc=0x%06X\n",
                       (unsigned long long)hi, cw, hu, psx_h8_get_pc());
                psx_h8_shutdown();
                psx_c352_shutdown();
            }
            psx_audio_shutdown();
            uint32_t fc_addr = g_is_ps1_jpn ? 0x800F4640u : 0x800F49ECu;
            printf("[PsyQ VSync] Reached %u rendered DrawOTag frames (0x%08X=%u, mdec_mb=%u) — dumping VRAM & Display framebuffer!\n",
                   ot_f, fc_addr, psx_r32(cpu, fc_addr), psx_mdec_get_mb_count());
            fflush(stdout);
            psx_dump_ppm_rel("vram_dump.ppm", "frame_dump.ppm");
            exit(0);
        }
    }
    cpu->r[2] = g_vblank_counter;
}

static uint32_t g_ssinit_log = 0;

void psx_hle_SsInit(PsxCpu *cpu) {
    if (++g_ssinit_log <= 3) {
        printf("[PsyQ SsInit/SpuInit] stubbed OK (ra=0x%08X)\n", cpu->r[31]);
        fflush(stdout);
    }
    cpu->r[2] = 0;
}

void psx_hle_sprintf(PsxCpu *cpu) {
    /* int sprintf(char *dst, const char *fmt, ...) */
    uint32_t dst_addr = cpu->r[4];
    const char *fmt = (const char *)&cpu->ram[cpu->r[5] & PSX_RAM_MASK];
    char out[512];
    size_t oi = 0;
    int arg_idx = 0;
    for (size_t fi = 0; fmt[fi] && oi + 1 < sizeof(out); fi++) {
        if (fmt[fi] != '%') {
            out[oi++] = fmt[fi];
            continue;
        }
        fi++;
        if (fmt[fi] == '%') { out[oi++] = '%'; continue; }
        char spec[16];
        size_t si = 0;
        spec[si++] = '%';
        while (fmt[fi] && si + 2 < sizeof(spec) &&
               (fmt[fi] == '-' || fmt[fi] == '+' || fmt[fi] == ' ' || fmt[fi] == '0' ||
                (fmt[fi] >= '0' && fmt[fi] <= '9') || fmt[fi] == '.' || fmt[fi] == 'l')) {
            spec[si++] = fmt[fi++];
        }
        char conv = fmt[fi];
        if (!conv) break;
        spec[si++] = conv;
        spec[si] = '\0';

        uint32_t val = 0;
        if (arg_idx == 0) val = cpu->r[6];
        else if (arg_idx == 1) val = cpu->r[7];
        else val = psx_r32(cpu, cpu->r[29] + 16u + (uint32_t)(arg_idx - 2) * 4u);
        arg_idx++;

        char tmp[128];
        if (conv == 's') {
            const char *s = (val != 0) ? (const char *)&cpu->ram[val & PSX_RAM_MASK] : "(null)";
            snprintf(tmp, sizeof(tmp), spec, s);
        } else if (conv == 'c') {
            snprintf(tmp, sizeof(tmp), spec, (int)(val & 0xFFu));
        } else if (conv == 'd' || conv == 'i') {
            snprintf(tmp, sizeof(tmp), spec, (int32_t)val);
        } else {
            snprintf(tmp, sizeof(tmp), spec, (uint32_t)val);
        }
        for (size_t k = 0; tmp[k] && oi + 1 < sizeof(out); k++) out[oi++] = tmp[k];
    }
    out[oi] = '\0';
    for (size_t k = 0; k <= oi; k++) psx_w8(cpu, dst_addr + (uint32_t)k, (uint8_t)out[k]);
    cpu->r[2] = (uint32_t)oi;
}

void psx_hle_SetGraphDebug(PsxCpu *cpu) {
    printf("[PsyQ SetGraphDebug] level=%u\n", cpu->r[4]);
    fflush(stdout);
    cpu->r[2] = 0;
}

static inline uint32_t phys_addr(uint32_t addr) {
    return addr & 0x1FFFFFFFu;
}

uint8_t psx_r8(PsxCpu *cpu, uint32_t addr) {
    uint32_t p = phys_addr(addr);
    if (p < PSX_RAM_SIZE) return cpu->ram[p];
    if (p >= 0x1F800000u && p < 0x1F800400u) return cpu->scratch[p - 0x1F800000u];
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) < g_s12_prog_size)
        return g_s12_prog_rom[p - 0x1FC00000u];
    if (p >= 0x1F080000u && p < 0x1F0A0000u) return g_s12_h8_ram[p - 0x1F080000u];
    if (p >= 0x1F140000u && p < 0x1F150000u) return g_s12_nvram[p - 0x1F140000u];
    if (g_s12_data_rom && p >= 0x1FA00000u && p < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        return (off < g_s12_data_size) ? g_s12_data_rom[off] : 0;
    }
    if (p >= 0x1F8010F0u && p <= 0x1F8010F3u) return (uint8_t)((g_dpcr >> ((p - 0x1F8010F0u) * 8u)) & 0xFFu);
    if (p >= 0x1F8010F4u && p <= 0x1F8010F7u) return (uint8_t)((g_dicr >> ((p - 0x1F8010F4u) * 8u)) & 0xFFu);
    if (p == 0x1F801800u) return 0x58u; /* CD-ROM status: DRQSTS | PRMWRDY | PRMEMPT */
    if (p == 0x1F801802u) {
        if (g_cd_str_streaming || g_cd_dma_pos < sizeof(g_cd_dma_buf)) {
            return (g_cd_dma_pos < sizeof(g_cd_dma_buf)) ? g_cd_dma_buf[g_cd_dma_pos++] : 0u;
        }
        return 0u;
    }
    return 0;
}

uint16_t psx_r16(PsxCpu *cpu, uint32_t addr) {
    uint32_t p = phys_addr(addr);
    if (p + 1 < PSX_RAM_SIZE) {
        uint16_t v; memcpy(&v, cpu->ram + p, 2); return v;
    }
    if (p >= 0x1F800000u && p + 1 < 0x1F800400u) {
        uint16_t v; memcpy(&v, cpu->scratch + (p - 0x1F800000u), 2); return v;
    }
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 1 < g_s12_prog_size) {
        uint16_t v; memcpy(&v, g_s12_prog_rom + (p - 0x1FC00000u), 2); return v;
    }
    if (p == 0x1F083002u) return 0x7601u; /* System 12 H8/3002 JVS Ready */
    if (p == 0x1F083040u || p == 0x1F0830F0u || p == 0x1F083800u || p == 0x1F083A00u) return 0x0000u; /* System 12 H8/3002 Command ACK */
    if (p >= 0x1F080000u && p + 1 < 0x1F0A0000u) {
        uint16_t v; memcpy(&v, g_s12_h8_ram + (p - 0x1F080000u), 2); return v;
    }
    if (p >= 0x1F140000u && p + 1 < 0x1F150000u) {
        uint16_t v; memcpy(&v, g_s12_nvram + (p - 0x1F140000u), 2); return v;
    }
    if (g_s12_data_rom && p >= 0x1FA00000u && p + 1 < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        if (off + 1 < g_s12_data_size) { uint16_t v; memcpy(&v, g_s12_data_rom + off, 2); return v; }
        return 0;
    }
    if (p == 0x1F8010F0u || p == 0x1F8010F2u) return (uint16_t)((g_dpcr >> ((p - 0x1F8010F0u) * 8u)) & 0xFFFFu);
    if (p == 0x1F8010F4u || p == 0x1F8010F6u) return (uint16_t)((g_dicr >> ((p - 0x1F8010F4u) * 8u)) & 0xFFFFu);
    if (p == 0x1F801110u) return psx_read_timer1(); /* Timer 1 (real-time NTSC HBlank) */
    if (p >= 0x1F801C00u && p < 0x1F801E00u) return psx_spu_r16(p);
    return 0;
}


void psx_hle_DMACallback(PsxCpu *cpu) {
    uint32_t ch = cpu->r[4];
    uint32_t cb = cpu->r[5];
    uint32_t old = (ch < 7u) ? g_dma_cb[ch] : 0u;
    if (ch < 7u) {
        g_dma_cb[ch] = cb;
        if (cb != 0u) g_dicr |= (1u << (16u + ch)) | (1u << 23u);
        else          g_dicr &= ~(1u << (16u + ch));
    }
    printf("[PsyQ DMACallback] ch=%u cb=0x%08X (old=0x%08X, dicr=0x%08X, ra=0x%08X)\n",
           ch, cb, old, g_dicr, cpu->r[31]);
    fflush(stdout);
    cpu->r[2] = old;
}

uint32_t psx_r32(PsxCpu *cpu, uint32_t addr) {
#ifdef __ANDROID__
    atomic_store_explicit(&g_diag_last_r32, addr, memory_order_relaxed);
#else
    g_diag_last_r32 = addr;
#endif
    if (psx_quest_cd_profile() && g_cd_reading && !g_cd_str_streaming &&
        addr == g_ps1_cd_poll && !g_cd_in_read_pump) {
        psx_pump_quest_cd_data(cpu);
    }
    if (g_ps1_cd_poll != 0 && addr == g_ps1_cd_poll && g_drawsync_cb != 0) {
        if (++g_ps1_cd_poll_cnt >= 4u) {
            g_ps1_cd_poll_cnt = 0;
            if (g_headless || !psx_is_quest_timer_callback(g_drawsync_cb) ||
                !g_quest_timer_armed || g_quest_timer_profile != g_ps1_cd_poll ||
                psx_win32_vblank_tick() != g_quest_timer_last_tick) {
                psx_notify_drawsync(cpu);
            } else {
                ++g_quest_timer_suppressed;
            }
        }
    }
    if (g_ps1_vblank_poll != 0u && addr == g_ps1_vblank_poll &&
        psx_gpu_get_ot_count() > 0u && !g_in_ds_cb && !g_in_pump) {
        if (++g_ps1_vb_poll_cnt >= 64u) {
            g_ps1_vb_poll_cnt = 0u;
            if (!g_headless && psx_win32_is_fps_capped()) {
                uint64_t cur = psx_win32_vblank_tick();
                uint64_t nxt = psx_win32_wait_vblank(cur + 1u);
                g_last_vsync_tick = nxt;
                g_last_audio_tick = nxt;
                g_vblank_counter = (uint32_t)nxt;
                psx_audio_step_frame();
            } else {
                g_vblank_counter++;
            }
            psx_notify_drawsync(cpu);
        }
    }
    if (g_cd_str_streaming && g_ps1_str_poll != 0u && addr == g_ps1_str_poll && !g_in_pump && !g_in_ds_cb) {
        if (++g_ps1_str_poll_cnt >= 4u) {
            g_ps1_str_poll_cnt = 0u;
            if (!g_headless && psx_win32_is_fps_capped()) {
                uint64_t now_tick = psx_win32_vblank_tick();
                if (g_last_cd_tick == 0u) g_last_cd_tick = now_tick;
                if (now_tick <= g_last_cd_tick) {
                    now_tick = psx_win32_wait_vblank(g_last_cd_tick + 1u);
                    if (psx_win32_should_quit()) {
                        psx_audio_shutdown();
                        exit(0);
                    }
                    uint16_t p1 = psx_win32_poll_pad1();
                    uint16_t p2 = psx_win32_poll_pad2();
#ifdef PSX_USE_SDL
                    if (psx_win32_poll_menu()) {
                        int mres = psx_launcher_open_ingame();
                        if (mres == 1) psx_sdl_request_quit();
                        else if (mres == 2) psx_request_return_to_launcher();
                        psx_win32_reset_vblank_clock();
                        g_last_cd_tick = 0u; g_last_vsync_tick = 0u; g_last_audio_tick = 0u;
                        now_tick = psx_win32_vblank_tick();
                    }
#endif
                    if (g_bios_pad_buf1) {
                        psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                        psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                        psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~((p1 >> 8) & 0xFFu) & 0xFFu));
                        psx_w8(cpu, g_bios_pad_buf1 + 3, (uint8_t)(~(p1 & 0xFFu) & 0xFFu));
                        if (g_bios_pad_buf2) {
                            psx_w8(cpu, g_bios_pad_buf2 + 0, 0x00u);
                            psx_w8(cpu, g_bios_pad_buf2 + 1, 0x41u);
                            psx_w8(cpu, g_bios_pad_buf2 + 2, (uint8_t)(~((p2 >> 8) & 0xFFu) & 0xFFu));
                            psx_w8(cpu, g_bios_pad_buf2 + 3, (uint8_t)(~(p2 & 0xFFu) & 0xFFu));
                        }
                    }
                }
                uint64_t d = (now_tick > g_last_cd_tick) ? (now_tick - g_last_cd_tick) : 1u;
                if (d > 4u) d = 4u;
                g_last_cd_tick = now_tick;
                g_cd_sec_accum += (uint32_t)(d * 5u);
                int pump_n = (int)(g_cd_sec_accum / 2u);
                g_cd_sec_accum %= 2u;
                if (pump_n > 0) psx_pump_cd_stream(cpu, pump_n);
                for (uint64_t ti = 0; ti < d; ti++) psx_audio_step_frame();
                g_last_audio_tick = now_tick;
                g_vblank_counter = (uint32_t)now_tick;
            } else {
                psx_pump_cd_stream(cpu, 2);
                psx_audio_step_frame();
                if (g_headless && psx_mdec_get_mb_count() >= 4500u && g_bios_pad_buf1) {
                    psx_w8(cpu, g_bios_pad_buf1 + 0, 0x00u);
                    psx_w8(cpu, g_bios_pad_buf1 + 1, 0x41u);
                    psx_w8(cpu, g_bios_pad_buf1 + 2, (uint8_t)(~(0x0800u >> 8) & 0xFFu));
                    psx_w8(cpu, g_bios_pad_buf1 + 3, 0xFFu);
                }
            }
        }
    }
    uint32_t p = phys_addr(addr);
    if (p + 3 < PSX_RAM_SIZE) {
        uint32_t v; memcpy(&v, cpu->ram + p, 4); return v;
    }
    if (p >= 0x1F800000u && p + 3 < 0x1F800400u) {
        uint32_t v; memcpy(&v, cpu->scratch + (p - 0x1F800000u), 4); return v;
    }
    if (g_s12_prog_rom && p >= 0x1FC00000u && (p - 0x1FC00000u) + 3 < g_s12_prog_size) {
        uint32_t v; memcpy(&v, g_s12_prog_rom + (p - 0x1FC00000u), 4); return v;
    }
    if (p >= 0x1F080000u && p + 3 < 0x1F0A0000u) {
        uint32_t v; memcpy(&v, g_s12_h8_ram + (p - 0x1F080000u), 4); return v;
    }
    if (p >= 0x1F140000u && p + 3 < 0x1F150000u) {
        uint32_t v; memcpy(&v, g_s12_nvram + (p - 0x1F140000u), 4); return v;
    }
    if (g_s12_data_rom && p >= 0x1FA00000u && p + 3 < 0x1FC00000u) {
        size_t off = (size_t)g_s12_rom_bank * 0x200000u + (p - 0x1FA00000u);
        if (off + 3 < g_s12_data_size) { uint32_t v; memcpy(&v, g_s12_data_rom + off, 4); return v; }
        return 0;
    }
    if (p == 0x1F801820u || p == 0x1F801824u) return psx_mdec_r32(p);
    if (p == 0x1F801810u) return psx_gpu_mmio_r32(p);
    if (p == 0x1F801814u) {
        /* GPUSTAT: ready for cmd/VRAM/DMA, toggle even/odd interlace bit */
        return 0x1C000000u | ((++g_vblank_counter & 1u) << 31);
    }
    if (p == 0x1F801110u) return psx_read_timer1();
    if (p == 0x1F801070u) return 0x0001u; /* I_STAT: VBLANK pending */
    if (p == 0x1F8010F0u) return g_dpcr;  /* DPCR */
    if (p == 0x1F8010F4u) return g_dicr;  /* DICR */
    if (p >= 0x1F801080u && p <= 0x1F8010ECu) return 0u; /* DMA CHCR: transfer complete */
    return 0;
}

void psx_w8(PsxCpu *cpu, uint32_t addr, uint8_t val) {
    uint32_t p = phys_addr(addr);
    if (p < PSX_RAM_SIZE) { cpu->ram[p] = val; return; }
    if (p >= 0x1F800000u && p < 0x1F800400u) { cpu->scratch[p - 0x1F800000u] = val; return; }
    if (p >= 0x1F080000u && p < 0x1F0A0000u) { g_s12_h8_ram[p - 0x1F080000u] = val; return; }
    if (p >= 0x1F140000u && p < 0x1F150000u) { g_s12_nvram[p - 0x1F140000u] = val; g_arc_nvram_dirty = 1; return; }
    if (p >= 0x1F8010F0u && p <= 0x1F8010F3u) {
        uint32_t sh = (p - 0x1F8010F0u) * 8u;
        g_dpcr = (g_dpcr & ~(0xFFu << sh)) | ((uint32_t)val << sh);
        return;
    }
    if (p >= 0x1F8010F4u && p <= 0x1F8010F7u) {
        uint32_t sh = (p - 0x1F8010F4u) * 8u;
        if (p == 0x1F8010F7u) g_dicr &= ~(((uint32_t)val & 0x7Fu) << 24);
        else g_dicr = (g_dicr & ~(0xFFu << sh)) | ((uint32_t)val << sh);
        return;
    }
}

void psx_w16(PsxCpu *cpu, uint32_t addr, uint16_t val) {
    uint32_t p = phys_addr(addr);
    if (p + 1 < PSX_RAM_SIZE) { g_ps1_str_poll_cnt = 0u; memcpy(cpu->ram + p, &val, 2); return; }
    if (p >= 0x1F800000u && p + 1 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 2); return; }
    if (p >= 0x1F080000u && p + 1 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 2); return; }
    if (p >= 0x1F140000u && p + 1 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 2); g_arc_nvram_dirty = 1; return; }
    if (p == 0x1F8010F0u || p == 0x1F8010F2u) {
        uint32_t sh = (p - 0x1F8010F0u) * 8u;
        g_dpcr = (g_dpcr & ~(0xFFFFu << sh)) | ((uint32_t)val << sh);
        return;
    }
    if (p == 0x1F8010F4u) { g_dicr = (g_dicr & 0xFFFF0000u) | (uint32_t)val; return; }
    if (p == 0x1F8010F6u) {
        g_dicr = (g_dicr & 0xFF00FFFFu) | (((uint32_t)val & 0xFFu) << 16);
        g_dicr &= ~((((uint32_t)val >> 8) & 0x7Fu) << 24);
        return;
    }
    if (p == 0x1F000000u) { g_s12_rom_bank = val & 0x3Fu; return; }
    if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
    if (p == 0x1F1BFF0Eu || p == 0x1F1BFF0Cu || p == 0x1F1BFF0Au) { return; }
    if (p >= 0x1F801C00u && p < 0x1F801E00u) { psx_spu_w16(p, val); return; }
}

void psx_w32(PsxCpu *cpu, uint32_t addr, uint32_t val) {
    uint32_t p = phys_addr(addr);
    if (p + 3 < PSX_RAM_SIZE) { g_ps1_str_poll_cnt = 0u; memcpy(cpu->ram + p, &val, 4); return; }
    if (p >= 0x1F800000u && p + 3 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 4); return; }
    if (p >= 0x1F080000u && p + 3 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 4); return; }
    if (p >= 0x1F140000u && p + 3 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 4); g_arc_nvram_dirty = 1; return; }
    if (p == 0x1F8010F0u) { g_dpcr = val; return; }
    if (p == 0x1F8010F4u) {
        g_dicr = (val & 0x00FFFFFFu) | (g_dicr & ~(val & 0x7F000000u));
        return;
    }
    if (p == 0x1F801820u || p == 0x1F801824u) {
        psx_mdec_w32(cpu, p, val);
        return;
    }
    if (p >= 0x1F801080u && p <= 0x1F80108Cu) {
        psx_mdec_dma0_w32(cpu, p, val, g_dicr, g_dma_cb[0]);
        return;
    }
    if (p >= 0x1F801090u && p <= 0x1F80109Cu) {
        psx_mdec_dma1_w32(cpu, p, val, g_dicr, g_dma_cb[1]);
        return;
    }
    if (p >= 0x1F8010B0u && p <= 0x1F8010BCu) {
        if (p == 0x1F8010B0u) { g_cd_dma3_madr = val; return; }
        if (p == 0x1F8010B4u) { g_cd_dma3_bcr = val; return; }
        if (p == 0x1F8010B8u && (val & 0x01000000u)) {
            uint32_t sync_mode = (val >> 9) & 3u;
            uint32_t bs = g_cd_dma3_bcr & 0xFFFFu;
            uint32_t ba = (sync_mode == 1u) ? (g_cd_dma3_bcr >> 16) : 1u;
            if (bs == 0u) bs = 0x10000u;
            if (ba == 0u) ba = 1u;
            uint32_t bytes = bs * ba * 4u;
            uint32_t dst = g_cd_dma3_madr & PSX_RAM_MASK;
            for (uint32_t i = 0; i < bytes; i++) {
                uint8_t b = (g_cd_dma_pos < sizeof(g_cd_dma_buf)) ? g_cd_dma_buf[g_cd_dma_pos++] : 0u;
                if (dst + i < PSX_RAM_SIZE) cpu->ram[dst + i] = b;
            }
            if (g_dma_cb[3] != 0u && (g_dicr & (1u << 19))) {
                if (g_in_cd_pump) {
                    g_dma3_cb_pending = 1;
                } else {
                    uint32_t saved_r[32];
                    uint32_t saved_hi = cpu->hi, saved_lo = cpu->lo;
                    memcpy(saved_r, cpu->r, sizeof(saved_r));
                    psx_call(cpu, g_dma_cb[3]);
                    memcpy(cpu->r, saved_r, sizeof(saved_r));
                    cpu->hi = saved_hi;
                    cpu->lo = saved_lo;
                }
            }
        }
        return;
    }
    if (p == 0x1F801110u) { psx_write_timer1((uint16_t)val); return; }
    if (p >= 0x1F8010C0u && p <= 0x1F8010CCu) {
        psx_spu_dma4_w32(cpu, p, val);
        return;
    }
    if (p >= 0x1F801C00u && p < 0x1F801E00u) {
        psx_spu_w16(p, (uint16_t)(val & 0xFFFFu));
        psx_spu_w16(p + 2u, (uint16_t)(val >> 16));
        return;
    }
    if ((p >= 0x1F8010A0u && p <= 0x1F8010ACu) ||
        (p >= 0x1F8010E0u && p <= 0x1F8010ECu) ||
        p == 0x1F801810u || p == 0x1F801814u) {
        psx_gpu_mmio_w32(cpu, p, val);
    }
}

uint32_t psx_lwl(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t aligned = psx_r32(cpu, addr & ~3u);
    switch (addr & 3u) {
        case 0: return (rt & 0x00FFFFFFu) | (aligned << 24);
        case 1: return (rt & 0x0000FFFFu) | (aligned << 16);
        case 2: return (rt & 0x000000FFu) | (aligned << 8);
        default: return aligned;
    }
}

uint32_t psx_lwr(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t aligned = psx_r32(cpu, addr & ~3u);
    switch (addr & 3u) {
        case 0: return aligned;
        case 1: return (rt & 0xFF000000u) | (aligned >> 8);
        case 2: return (rt & 0xFFFF0000u) | (aligned >> 16);
        default: return (rt & 0xFFFFFF00u) | (aligned >> 24);
    }
}

void psx_swl(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t a = addr & ~3u;
    uint32_t mem = psx_r32(cpu, a);
    switch (addr & 3u) {
        case 0: mem = (mem & 0xFFFFFF00u) | (rt >> 24); break;
        case 1: mem = (mem & 0xFFFF0000u) | (rt >> 16); break;
        case 2: mem = (mem & 0xFF000000u) | (rt >> 8);  break;
        default: mem = rt; break;
    }
    psx_w32(cpu, a, mem);
}

void psx_swr(PsxCpu *cpu, uint32_t addr, uint32_t rt) {
    uint32_t a = addr & ~3u;
    uint32_t mem = psx_r32(cpu, a);
    switch (addr & 3u) {
        case 0: mem = rt; break;
        case 1: mem = (mem & 0x000000FFu) | (rt << 8);  break;
        case 2: mem = (mem & 0x0000FFFFu) | (rt << 16); break;
        default: mem = (mem & 0x00FFFFFFu) | (rt << 24); break;
    }
    psx_w32(cpu, a, mem);
}
