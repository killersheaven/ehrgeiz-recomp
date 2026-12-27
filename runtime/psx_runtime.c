#include "psx_runtime.h"
#include "psx_gpu.h"
#include "psx_win32.h"
#include "psx_audio.h"
#include "psx_memcard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
static uint32_t g_next_event_id = 0xF1000001u;
static uint32_t g_vblank_counter = 0;
static uint32_t g_call_count = 0;
static uint16_t g_vram[1024 * 512]; /* 1 MB PSX VRAM (1024x512x16bpp) */
static uint32_t g_gpu_otag_count = 0;
static uint32_t g_gpu_loadimg_count = 0;
static uint32_t g_gpu_cb_log = 0;
static uint32_t g_drawsync_cb = 0;
static int      g_headless = 0;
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
static int      g_is_ps1_jpn      = 0;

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
    g_call_count = 0;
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

int psx_mount_s12_roms(const char *prog_rom_path, const char *data_rom_path) {
    memset(g_s12_h8_ram, 0, sizeof(g_s12_h8_ram));
    memset(g_s12_nvram, 0, sizeof(g_s12_nvram));
    /* Namco System 12 H8/3002 JVS I/O Ready handshake @ 0x1F083002 = 0x7601, 0x1F083004 = 1 JVS board */
    g_s12_h8_ram[0x3002] = 0x01; g_s12_h8_ram[0x3003] = 0x76;
    g_s12_h8_ram[0x3004] = 0x01; g_s12_h8_ram[0x3005] = 0x00;
    memcpy(g_s12_h8_ram + 0x2076, "NAMCO LTD.;I/O PCB-1000;ver1.0", 31);
    memcpy(g_s12_h8_ram + 0x20F6, "NAMCO LTD.;JVS I/O;ver1.0", 26);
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
    if (pc0 == 0x8001C938u) {
        /* Ehrgeiz PS1 Japan Retail (SLPS-01750 EZ00.EXE) */
        g_is_ps1_jpn      = 1;
        g_ps1_allbin_tbl  = 0x800E4EF0u;
        g_ps1_allbin_id   = 0x80100EB0u;
        g_ps1_allbin_pos  = 0x80100EB4u;
        g_ps1_lzss_gp_off = 0x0500u;
        g_ps1_lzss_read   = 0x8006D980u;
        g_ps1_pad_raw     = 0x801F9380u;
        g_ps1_pad_gp0     = 0x0A54u;
        g_ps1_pad_gp1     = 0x0A5Cu;
        g_ps1_pad_gp2     = 0x0A60u;
        g_ps1_gpu_cb      = 0x800ECBB8u;
        printf("[PSX] Detected JPN Retail (SLPS-01750) runtime profile.\n");
    }
    printf("[PSX] Loaded %s: PC=0x%08X TEXT=0x%08X (0x%X bytes) SP=0x%08X\n",
           exe_path, pc0, t_addr, t_size, cpu->r[29]);
    return 0;
}

void psx_register_dispatch(const PsxFuncEntry *table, size_t count) {
    g_dispatch_table = table;
    g_dispatch_count = count;
}

static void psx_bios_hle(PsxCpu *cpu, uint32_t vector) {
    uint32_t fn = cpu->r[9]; /* $t1 */
    if (vector == 0xA0) {
        switch (fn) {
            case 0x19: { /* strcpy(dst, src) */
                uint32_t d = cpu->r[4], s = cpu->r[5];
                for (uint32_t i = 0; i < 4096; i++) {
                    uint8_t c = psx_r8(cpu, s + i);
                    psx_w8(cpu, d + i, c);
                    if (c == 0) break;
                }
                cpu->r[2] = d; return;
            }
            case 0x1B: { /* strlen(s) */
                uint32_t s = cpu->r[4], n = 0;
                while (n < 4096 && psx_r8(cpu, s + n) != 0) n++;
                cpu->r[2] = n; return;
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
            case 0x17: /* ReturnFromException */
            case 0x18: /* SetDefaultExitFromException */
            case 0x19: /* SetCustomExitFromException */
                cpu->r[2] = 0; return;
            case 0x32: { /* open(filename, mode) */
                const char *p = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_is_bu_path(p) ? psx_mc_open(p, cpu->r[5]) : 0xFFFFFFFFu;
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
                return;
            case 0x36: /* close(fd) */
                cpu->r[2] = psx_mc_close(cpu->r[4]);
                return;
            case 0x3F: { /* puts */
                const char *s = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                printf("[PSX puts] %s\n", s); fflush(stdout);
                cpu->r[2] = 0; return;
            }
            case 0x41: { /* format(dev) */
                const char *d = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_bios_format(d); return;
            }
            case 0x42: { /* firstfile(pattern, dirent) */
                const char *pat = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_firstfile(cpu, pat, cpu->r[5]); return;
            }
            case 0x43: /* nextfile(dirent) */
                cpu->r[2] = psx_mc_nextfile(cpu, cpu->r[4]); return;
            case 0x45: { /* erase(filename) */
                const char *p = (const char *)&cpu->ram[cpu->r[4] & PSX_RAM_MASK];
                cpu->r[2] = psx_mc_erase(p); return;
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

void psx_call(PsxCpu *cpu, uint32_t addr) {
    if (cpu->halted) return;
    g_call_count++;
    uint32_t masked = addr & 0x1FFFFFFFu;
    if (masked == 0xA0 || masked == 0xB0 || masked == 0xC0) {
        psx_bios_hle(cpu, masked);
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
        if (slot == 4) { /* +16: DrawOTag */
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
static uint32_t g_cd_cur_lba = 0;
static uint32_t g_allbin_stream_id = 0;
static uint32_t g_allbin_stream_lba = 0;
static uint32_t g_allbin_stream_size = 0;
static uint32_t g_allbin_stream_pos = 0;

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

static uint32_t g_cd_sync_cb = 0;

void psx_hle_CdSyncCallback(PsxCpu *cpu) {
    uint32_t old = g_cd_sync_cb;
    g_cd_sync_cb = cpu->r[4];
    cpu->r[2] = old;
}

void psx_hle_CdControl(PsxCpu *cpu) {
    uint32_t com = cpu->r[4] & 0xFFu;
    uint32_t param = cpu->r[5];
    uint32_t result = cpu->r[6];
    if ((com == 0x02u || com == 0x06u || com == 0x15u || com == 0x16u || com == 0x1Bu) && param != 0) {
        uint32_t m = from_bcd(psx_r8(cpu, param + 0));
        uint32_t s = from_bcd(psx_r8(cpu, param + 1));
        uint32_t f = from_bcd(psx_r8(cpu, param + 2));
        uint32_t total = (m * 60u + s) * 75u + f;
        g_cd_cur_lba = (total >= 150u) ? (total - 150u) : 0u;
    } else if (com == 0x0Du && param != 0) { /* CdlSetfilter */
        psx_xa_set_filter(psx_r8(cpu, param + 0), psx_r8(cpu, param + 1));
    } else if (com == 0x0Eu && param != 0) { /* CdlSetmode */
        psx_xa_set_mode(psx_r8(cpu, param + 0));
    } else if (com == 0x09u || com == 0x08u) { /* CdlPause / CdlStop */
        psx_xa_stop();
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
    if ((com == 0x06u || com == 0x1Bu) && psx_xa_is_mode_enabled()) {
        psx_xa_start(g_cd_cur_lba);
    }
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
        if (g_is_ps1_jpn) {
            psx_w16(cpu, 0x800ECE5Cu, 1024u); /* libgpu GPU_MAX_W */
            psx_w16(cpu, 0x800ECE5Eu, 512u);  /* libgpu GPU_MAX_H */
        } else {
            psx_w16(cpu, 0x800ED1E8u, 1024u); /* libgpu GPU_MAX_W */
            psx_w16(cpu, 0x800ED1EAu, 512u);  /* libgpu GPU_MAX_H */
        }
    }
    (void)g_vram;
    cpu->r[2] = 0;
}

static uint32_t g_vsync_cb = 0;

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
    if (g_drawsync_cb != 0) {
        uint32_t saved_ra = cpu->r[31];
        uint32_t saved_a0 = cpu->r[4];
        psx_call(cpu, g_drawsync_cb);
        cpu->r[31] = saved_ra;
        cpu->r[4] = saved_a0;
    }
}

void psx_hle_VSync(PsxCpu *cpu) {
    int mode = (int)cpu->r[4];
    g_vblank_counter++;
    if (mode >= 0) {
        uint32_t ot_f = psx_gpu_get_ot_count();
        uint16_t pad1 = g_pad1_override;
        if (!g_headless) {
            const uint16_t *vram = NULL;
            int dx = 0, dy = 0, dw = 360, dh = 480;
            psx_gpu_get_display(&vram, &dx, &dy, &dw, &dh);
            psx_win32_present(vram, dx, dy, dw, dh);
            pad1 = psx_win32_poll_pad1();
            if (psx_win32_should_quit()) {
                psx_audio_shutdown();
                printf("[PSX-Win32] Window closed cleanly after %u frames.\n", ot_f);
                fflush(stdout);
                exit(0);
            }
        }
        if (g_s12_prog_rom != NULL) {
            /* Namco System 12 (Arcade EG3/Ver.A) JVS Coin + P1 Input Injection */
            static uint16_t s12_coin_count = 0;
            static uint32_t s12_last_ot = 0xFFFFFFFFu;
            static uint16_t s12_prev_pad1 = 0;
            int new_frame = (ot_f != s12_last_ot);
            s12_last_ot = ot_f;
            if (!g_headless) {
                if (psx_win32_poll_arcade_coin()) {
                    s12_coin_count++;
                }
            } else {
                if (new_frame && ot_f == 660) s12_coin_count += 2; /* Insert 2 coins */
                if (ot_f >= 680 && ot_f <= 688) pad1 |= 0x0800u; /* P1 Start */
                if (new_frame && ot_f == 760) {
                    psx_gpu_dump_ppm("recomp/build/vram_arcade_cs.ppm", "recomp/build/frame_arcade_cs.ppm");
                }
                if (ot_f >= 780 && ot_f <= 788) pad1 |= 0x0040u; /* Button 1 (Confirm Fighter) */
            }
            /* Translate standard PsyQ pad1 bitmask -> Namco System 12 JVS 0x1F083140 */
            uint16_t jvs_p1 = 0;
            if (pad1 & 0x1000u) jvs_p1 |= 0x2000u; /* Up */
            if (pad1 & 0x4000u) jvs_p1 |= 0x1000u; /* Down */
            if (pad1 & 0x8000u) jvs_p1 |= 0x0800u; /* Left */
            if (pad1 & 0x2000u) jvs_p1 |= 0x0400u; /* Right */
            if (pad1 & 0x0040u) jvs_p1 |= 0x0200u; /* Btn1 / Cross / Low */
            if (pad1 & 0x0010u) jvs_p1 |= 0x0100u; /* Btn2 / Triangle / High */
            if (pad1 & 0x0080u) jvs_p1 |= 0x0080u; /* Btn3 / Square / Special */
            if (pad1 & 0x0008u) jvs_p1 |= 0x0040u; /* Btn4 / R1 / Guard */
            if (pad1 & 0x0100u) jvs_p1 |= 0x0020u; /* Select */
            if (pad1 & 0x0001u) jvs_p1 |= 0x0010u; /* L2 */
            if (pad1 & 0x0004u) jvs_p1 |= 0x0008u; /* L1 */
            if (pad1 & 0x0002u) jvs_p1 |= 0x0004u; /* R2 */
            if (pad1 & 0x0800u) jvs_p1 |= 0x8000u; /* P1 Start */
            g_s12_h8_ram[0x3140] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3141] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3382] = (uint8_t)(jvs_p1 & 0xFFu);
            g_s12_h8_ram[0x3383] = (uint8_t)(jvs_p1 >> 8);
            g_s12_h8_ram[0x3900] = (uint8_t)(s12_coin_count & 0xFFu);
            g_s12_h8_ram[0x3901] = (uint8_t)(s12_coin_count >> 8);
            /* Also inject directly into Arcade EG3 processed P1 pad struct (0x80155410 / 0x801B16F8) */
            if (new_frame) {
                uint16_t trig1 = pad1 & (uint16_t)(~s12_prev_pad1);
                s12_prev_pad1 = pad1;
                psx_w16(cpu, 0x80155410u, pad1);
                psx_w16(cpu, 0x801B16F8u, pad1);
                psx_w16(cpu, 0x801B16FAu, trig1);
                psx_w16(cpu, 0x801B1700u, pad1);
            }
        } else {
            if (g_headless) {
                /* Headless test script: Start on Title -> clean Character Select dump -> Cross to enter 3D Fight! */
                if (ot_f >= 130 && ot_f <= 136) pad1 |= 0x0800u; /* Start */
                if (ot_f == 195) {
                    psx_gpu_dump_ppm("recomp/build/vram_charselect.ppm", "recomp/build/frame_charselect.ppm");
                }
                if (ot_f >= 210 && ot_f <= 216) pad1 |= 0x0040u; /* Cross (pick Godhand & enter 3D Arena!) */
            }
            /* Inject P1 controller state into EZ00.EXE's raw pad buffer */
            psx_w16(cpu, g_ps1_pad_raw, pad1);
            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp0, 0u);
            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp1, 1u);
            psx_w32(cpu, cpu->r[28] + g_ps1_pad_gp2, 0u);
            psx_audio_step_frame();
        }

        if (g_vsync_cb != 0) {
            uint32_t saved_ra = cpu->r[31];
            uint32_t saved_a0 = cpu->r[4];
            psx_call(cpu, g_vsync_cb);
            cpu->r[31] = saved_ra;
            cpu->r[4] = saved_a0;
        }
        if (g_headless && g_headless_max_frames > 0 && ot_f >= g_headless_max_frames) {
            psx_audio_shutdown();
            uint32_t fc_addr = g_is_ps1_jpn ? 0x800F4640u : 0x800F49ECu;
            printf("[PsyQ VSync] Reached %u rendered DrawOTag frames (0x%08X=%u) — dumping VRAM & Display framebuffer!\n",
                   ot_f, fc_addr, psx_r32(cpu, fc_addr));
            fflush(stdout);
            psx_gpu_dump_ppm("recomp/build/vram_dump.ppm", "recomp/build/frame_dump.ppm");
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
    if (p == 0x1F801800u) return 0x18u; /* CD-ROM status: PRMWRDY | PRMEMPT */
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
    if (p == 0x1F801110u) return (uint16_t)(++g_vblank_counter); /* Timer 1 (HBlank/VBlank) */
    if (p >= 0x1F801C00u && p < 0x1F801E00u) return psx_spu_r16(p);
    return 0;
}

static uint32_t g_dpcr = 0x07654321u;

uint32_t psx_r32(PsxCpu *cpu, uint32_t addr) {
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
    if (p == 0x1F801810u) return psx_gpu_mmio_r32(p);
    if (p == 0x1F801814u) {
        /* GPUSTAT: ready for cmd/VRAM/DMA, toggle even/odd interlace bit */
        return 0x1C000000u | ((++g_vblank_counter & 1u) << 31);
    }
    if (p == 0x1F801070u) return 0x0001u; /* I_STAT: VBLANK pending */
    if (p == 0x1F8010F0u) return g_dpcr;  /* DPCR */
    if (p >= 0x1F801080u && p <= 0x1F8010ECu) return 0u; /* DMA CHCR: transfer complete */
    return 0;
}

void psx_w8(PsxCpu *cpu, uint32_t addr, uint8_t val) {
    uint32_t p = phys_addr(addr);
    if (p < PSX_RAM_SIZE) { cpu->ram[p] = val; return; }
    if (p >= 0x1F800000u && p < 0x1F800400u) { cpu->scratch[p - 0x1F800000u] = val; return; }
    if (p >= 0x1F080000u && p < 0x1F0A0000u) { g_s12_h8_ram[p - 0x1F080000u] = val; return; }
    if (p >= 0x1F140000u && p < 0x1F150000u) { g_s12_nvram[p - 0x1F140000u] = val; return; }
}

void psx_w16(PsxCpu *cpu, uint32_t addr, uint16_t val) {
    uint32_t p = phys_addr(addr);
    if (p + 1 < PSX_RAM_SIZE) { memcpy(cpu->ram + p, &val, 2); return; }
    if (p >= 0x1F800000u && p + 1 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 2); return; }
    if (p >= 0x1F080000u && p + 1 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 2); return; }
    if (p >= 0x1F140000u && p + 1 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 2); return; }
    if (p == 0x1F000000u) { g_s12_rom_bank = val & 0x3Fu; return; }
    if (p == 0x1F1BFF0Eu || p == 0x1F1BFF0Cu || p == 0x1F1BFF0Au) { return; }
    if (p >= 0x1F801C00u && p < 0x1F801E00u) { psx_spu_w16(p, val); return; }
}

void psx_w32(PsxCpu *cpu, uint32_t addr, uint32_t val) {
    uint32_t p = phys_addr(addr);
    if (p + 3 < PSX_RAM_SIZE) { memcpy(cpu->ram + p, &val, 4); return; }
    if (p >= 0x1F800000u && p + 3 < 0x1F800400u) { memcpy(cpu->scratch + (p - 0x1F800000u), &val, 4); return; }
    if (p >= 0x1F080000u && p + 3 < 0x1F0A0000u) { memcpy(g_s12_h8_ram + (p - 0x1F080000u), &val, 4); return; }
    if (p >= 0x1F140000u && p + 3 < 0x1F150000u) { memcpy(g_s12_nvram + (p - 0x1F140000u), &val, 4); return; }
    if (p == 0x1F8010F0u) { g_dpcr = val; return; }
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
