#include "kh_game_folder.h"
#include "psx_h8.h"
#include "psx_c352.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Clean-room Hitachi H8/3002 (H8/300H) interpreter for Namco System 12 (Killers' Heaven, 2026). */

#define H8_CCR_C  0x01u
#define H8_CCR_V  0x02u
#define H8_CCR_Z  0x04u
#define H8_CCR_N  0x08u
#define H8_CCR_U  0x10u
#define H8_CCR_H  0x20u
#define H8_CCR_UI 0x40u
#define H8_CCR_I  0x80u

#define H8_ROM_SIZE   0x080000u
#define H8_RAM_BASE   0xFFFD00u
#define H8_RAM_SIZE   0x000300u /* 0xFFFD00..0xFFFFFF (internal RAM + on-chip I/O) */

static uint8_t   g_rom[H8_ROM_SIZE];
static uint8_t   g_int_ram[H8_RAM_SIZE];
static uint8_t  *g_shared_ram = NULL;
static uint32_t  g_er[8];
static uint32_t  g_pc = 0;
static uint8_t   g_ccr = H8_CCR_I;
static int       g_active = 0;
static int       g_sleeping = 0;

/* Pending interrupts */
static int       g_irq1_pending = 0;
static uint8_t   g_irq_pending_mask = 0; /* IMIA0/1/2 (vec 24/28/32) */
static uint8_t   g_irq_ovi_mask = 0;     /* OVI0/1/2  (vec 26/30/34) */

/* ITU Timer state (channels 0..4) */
typedef struct ItuCh {
    uint8_t  tcr;
    uint8_t  tmdr;
    uint8_t  tior;
    uint8_t  tier;
    uint8_t  tsr;
    uint16_t tcnt;
    uint16_t gra;
    uint16_t grb;
    uint32_t prescale_acc;
} ItuCh;

static uint8_t   g_itu_tstr = 0;
static uint8_t   g_itu_tsnc = 0;
static uint8_t   g_itu_tmdr = 0;
static uint8_t   g_itu_tfcr = 0;
static uint8_t   g_itu_tocr = 0;
static ItuCh     g_itu[5];

/* Telemetry */
static uint64_t  g_insns = 0;
static uint32_t  g_c352_writes = 0;
static uint32_t  g_unimpl = 0;
static uint32_t  g_unimpl_logged = 0;

/* ---- On-chip register map helpers (0xFFFF60..0xFFFF95) ---- */
static const uint16_t k_itu_base[5] = { 0xFF64u, 0xFF6Eu, 0xFF78u, 0xFF82u, 0xFF92u };

static int find_itu(uint16_t lo, int *out_off) {
    for (int i = 0; i < 5; i++) {
        uint16_t b = k_itu_base[i];
        int span = (i == 4) ? 10 : 10;
        if (lo >= b && lo < b + span) {
            *out_off = (int)(lo - b);
            return i;
        }
    }
    return -1;
}

static uint8_t h8_io_r8(uint16_t lo) {
    if (lo == 0xFF60u) return g_itu_tstr;
    if (lo == 0xFF61u) return g_itu_tsnc;
    if (lo == 0xFF62u) return g_itu_tmdr;
    if (lo == 0xFF63u) return g_itu_tfcr;
    if (lo == 0xFF90u) return g_itu_tocr;
    if (lo == 0xFFB4u || lo == 0xFFBCu) return 0x84u; /* SCI0/SCI1 SSR: TDRE=1, TEND=1 */
    if (lo == 0xFFC6u) return g_irq1_pending ? 0x02u : 0x00u; /* ISR */
    int off = 0;
    int ch = find_itu(lo, &off);
    if (ch >= 0) {
        ItuCh *t = &g_itu[ch];
        switch (off) {
            case 0: return t->tcr;
            case 1: return t->tior;
            case 2: return t->tier;
            case 3: return t->tsr;
            case 4: return (uint8_t)(t->tcnt >> 8);
            case 5: return (uint8_t)(t->tcnt & 0xFFu);
            case 6: return (uint8_t)(t->gra >> 8);
            case 7: return (uint8_t)(t->gra & 0xFFu);
            case 8: return (uint8_t)(t->grb >> 8);
            case 9: return (uint8_t)(t->grb & 0xFFu);
        }
    }
    return g_int_ram[lo - (uint16_t)H8_RAM_BASE];
}

static void h8_io_w8(uint16_t lo, uint8_t val) {
    g_int_ram[lo - (uint16_t)H8_RAM_BASE] = val;
    if (lo == 0xFF60u) { g_itu_tstr = val; return; }
    if (lo == 0xFF61u) { g_itu_tsnc = val; return; }
    if (lo == 0xFF62u) { g_itu_tmdr = val; return; }
    if (lo == 0xFF63u) { g_itu_tfcr = val; return; }
    if (lo == 0xFF90u) { g_itu_tocr = val; return; }
    if (lo == 0xFFC6u) { if (!(val & 0x02u)) g_irq1_pending = 0; return; }
    int off = 0;
    int ch = find_itu(lo, &off);
    if (ch >= 0) {
        ItuCh *t = &g_itu[ch];
        switch (off) {
            case 0: t->tcr = val; break;
            case 1: t->tior = val; break;
            case 2: t->tier = val; break;
            case 3: t->tsr &= val; break; /* clear-by-write-0 */
            case 4: t->tcnt = (uint16_t)((t->tcnt & 0x00FFu) | ((uint16_t)val << 8)); break;
            case 5: t->tcnt = (uint16_t)((t->tcnt & 0xFF00u) | val); break;
            case 6: t->gra  = (uint16_t)((t->gra  & 0x00FFu) | ((uint16_t)val << 8)); break;
            case 7: t->gra  = (uint16_t)((t->gra  & 0xFF00u) | val); break;
            case 8: t->grb  = (uint16_t)((t->grb  & 0x00FFu) | ((uint16_t)val << 8)); break;
            case 9: t->grb  = (uint16_t)((t->grb  & 0xFF00u) | val); break;
        }
    }
}

/* ---- Big-endian Bus ---- */
static uint8_t r8(uint32_t addr) {
    addr &= 0x00FFFFFFu;
    if (addr < H8_ROM_SIZE) return g_rom[addr];
    if (addr >= 0x080000u && addr < 0x090000u) {
        return g_shared_ram ? g_shared_ram[(addr - 0x080000u) ^ 1u] : 0u;
    }
    if (addr >= 0x280000u && addr < 0x288000u) {
        uint16_t v = psx_c352_r16((addr & 0x7FFu) >> 1);
        return (addr & 1u) ? (uint8_t)(v & 0xFFu) : (uint8_t)(v >> 8);
    }
    if (addr >= 0x300000u && addr < 0x300040u) return 0xFFu;
    if (addr >= H8_RAM_BASE && addr <= 0xFFFFFFu) {
        uint16_t lo = (uint16_t)(addr & 0xFFFFu);
        if (lo >= 0xFF60u && lo <= 0xFFCAu) return h8_io_r8(lo);
        return g_int_ram[addr - H8_RAM_BASE];
    }
    return 0u;
}

static void w8(uint32_t addr, uint8_t val) {
    addr &= 0x00FFFFFFu;
    if (addr >= 0x080000u && addr < 0x090000u) {
        if (g_shared_ram) g_shared_ram[(addr - 0x080000u) ^ 1u] = val;
        return;
    }
    if (addr >= 0x280000u && addr < 0x288000u) {
        uint32_t reg = (addr & 0x7FFu) >> 1;
        uint16_t cur = psx_c352_r16(reg);
        uint16_t nv = (addr & 1u) ? (uint16_t)((cur & 0xFF00u) | val) : (uint16_t)((cur & 0x00FFu) | ((uint16_t)val << 8));
        psx_c352_w16(reg, nv);
        g_c352_writes++;
        return;
    }
    if (addr >= 0x300000u && addr < 0x300040u) return;
    if (addr >= H8_RAM_BASE && addr <= 0xFFFFFFu) {
        uint16_t lo = (uint16_t)(addr & 0xFFFFu);
        if (lo >= 0xFF60u && lo <= 0xFFCAu) { h8_io_w8(lo, val); return; }
        g_int_ram[addr - H8_RAM_BASE] = val;
    }
}

static uint16_t r16(uint32_t addr) {
    addr &= 0x00FFFFFEu;
    if (addr >= 0x280000u && addr < 0x288000u) {
        return psx_c352_r16((addr & 0x7FFu) >> 1);
    }
    return (uint16_t)(((uint16_t)r8(addr) << 8) | r8(addr + 1u));
}

static void w16(uint32_t addr, uint16_t val) {
    addr &= 0x00FFFFFEu;
    if (addr >= 0x280000u && addr < 0x288000u) {
        psx_c352_w16((addr & 0x7FFu) >> 1, val);
        g_c352_writes++;
        return;
    }
    w8(addr, (uint8_t)(val >> 8));
    w8(addr + 1u, (uint8_t)(val & 0xFFu));
}

static uint32_t r32(uint32_t addr) {
    addr &= 0x00FFFFFEu;
    return ((uint32_t)r16(addr) << 16) | (uint32_t)r16(addr + 2u);
}

static void w32(uint32_t addr, uint32_t val) {
    addr &= 0x00FFFFFEu;
    w16(addr, (uint16_t)(val >> 16));
    w16(addr + 2u, (uint16_t)(val & 0xFFFFu));
}

/* ---- Register Accessors ---- */
static uint8_t rb(int idx) {
    return (idx < 8) ? (uint8_t)((g_er[idx] >> 8) & 0xFFu) : (uint8_t)(g_er[idx - 8] & 0xFFu);
}
static void wb(int idx, uint8_t v) {
    if (idx < 8) g_er[idx] = (g_er[idx] & 0xFFFF00FFu) | ((uint32_t)v << 8);
    else         g_er[idx - 8] = (g_er[idx - 8] & 0xFFFFFF00u) | v;
}
static uint16_t rw(int idx) {
    return (idx < 8) ? (uint16_t)(g_er[idx] & 0xFFFFu) : (uint16_t)((g_er[idx - 8] >> 16) & 0xFFFFu);
}
static void ww(int idx, uint16_t v) {
    if (idx < 8) g_er[idx] = (g_er[idx] & 0xFFFF0000u) | v;
    else         g_er[idx - 8] = (g_er[idx - 8] & 0x0000FFFFu) | ((uint32_t)v << 16);
}
static uint32_t rl(int idx) { return g_er[idx & 7]; }
static void wl(int idx, uint32_t v) { g_er[idx & 7] = v; }

static uint16_t fetch16(void) {
    uint16_t w = r16(g_pc);
    g_pc = (g_pc + 2u) & 0x00FFFFFFu;
    return w;
}
static uint32_t fetch32(void) {
    uint32_t hi = fetch16();
    uint32_t lo = fetch16();
    return (hi << 16) | lo;
}
static void push32(uint32_t v) { g_er[7] = (g_er[7] - 4u) & 0x00FFFFFFu; w32(g_er[7], v); }
static uint32_t pop32(void) { uint32_t v = r32(g_er[7]); g_er[7] = (g_er[7] + 4u) & 0x00FFFFFFu; return v; }

/* ---- CCR Flag Helpers ---- */
static void set_nzv0_b(uint8_t v) {
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x80u) g_ccr |= H8_CCR_N;
}
static void set_nzv0_w(uint16_t v) {
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x8000u) g_ccr |= H8_CCR_N;
}
static void set_nzv0_l(uint32_t v) {
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x80000000u) g_ccr |= H8_CCR_N;
}
static uint8_t add_b(uint8_t a, uint8_t b, uint8_t cin) {
    uint32_t r = (uint32_t)a + b + cin;
    uint8_t res = (uint8_t)r;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (((a & 0x0F) + (b & 0x0F) + cin) > 0x0F) g_ccr |= H8_CCR_H;
    if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x80u) g_ccr |= H8_CCR_N;
    if (((~(a ^ b)) & (a ^ res)) & 0x80u) g_ccr |= H8_CCR_V;
    if (r > 0xFFu) g_ccr |= H8_CCR_C;
    return res;
}
static uint8_t sub_b(uint8_t a, uint8_t b, uint8_t cin, int keep_z) {
    uint32_t r = (uint32_t)a - b - cin;
    uint8_t res = (uint8_t)r;
    uint8_t old_z = g_ccr & H8_CCR_Z;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if ((int)(a & 0x0F) - (int)(b & 0x0F) - (int)cin < 0) g_ccr |= H8_CCR_H;
    if (keep_z) { if (res == 0 && old_z) g_ccr |= H8_CCR_Z; }
    else if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x80u) g_ccr |= H8_CCR_N;
    if (((a ^ b) & (a ^ res)) & 0x80u) g_ccr |= H8_CCR_V;
    if (r > 0xFFu) g_ccr |= H8_CCR_C;
    return res;
}
static uint16_t add_w(uint16_t a, uint16_t b) {
    uint32_t r = (uint32_t)a + b;
    uint16_t res = (uint16_t)r;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (((a & 0x0FFFu) + (b & 0x0FFFu)) > 0x0FFFu) g_ccr |= H8_CCR_H;
    if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x8000u) g_ccr |= H8_CCR_N;
    if (((~(a ^ b)) & (a ^ res)) & 0x8000u) g_ccr |= H8_CCR_V;
    if (r > 0xFFFFu) g_ccr |= H8_CCR_C;
    return res;
}
static uint16_t sub_w(uint16_t a, uint16_t b) {
    uint32_t r = (uint32_t)a - b;
    uint16_t res = (uint16_t)r;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if ((a & 0x0FFFu) < (b & 0x0FFFu)) g_ccr |= H8_CCR_H;
    if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x8000u) g_ccr |= H8_CCR_N;
    if (((a ^ b) & (a ^ res)) & 0x8000u) g_ccr |= H8_CCR_V;
    if (r > 0xFFFFu) g_ccr |= H8_CCR_C;
    return res;
}
static uint32_t add_l(uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a + b;
    uint32_t res = (uint32_t)r;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (((a & 0x0FFFFFFFu) + (b & 0x0FFFFFFFu)) > 0x0FFFFFFFu) g_ccr |= H8_CCR_H;
    if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x80000000u) g_ccr |= H8_CCR_N;
    if (((~(a ^ b)) & (a ^ res)) & 0x80000000u) g_ccr |= H8_CCR_V;
    if (r > 0xFFFFFFFFull) g_ccr |= H8_CCR_C;
    return res;
}
static uint32_t sub_l(uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a - b;
    uint32_t res = (uint32_t)r;
    g_ccr &= (uint8_t)~(H8_CCR_H | H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if ((a & 0x0FFFFFFFu) < (b & 0x0FFFFFFFu)) g_ccr |= H8_CCR_H;
    if (res == 0) g_ccr |= H8_CCR_Z;
    if (res & 0x80000000u) g_ccr |= H8_CCR_N;
    if (((a ^ b) & (a ^ res)) & 0x80000000u) g_ccr |= H8_CCR_V;
    if (r > 0xFFFFFFFFull) g_ccr |= H8_CCR_C;
    return res;
}

static int cond_ok(int c) {
    int N = (g_ccr & H8_CCR_N) != 0;
    int Z = (g_ccr & H8_CCR_Z) != 0;
    int V = (g_ccr & H8_CCR_V) != 0;
    int C = (g_ccr & H8_CCR_C) != 0;
    switch (c & 15) {
        case 0: return 1;
        case 1: return 0;
        case 2: return !(C || Z);
        case 3: return (C || Z);
        case 4: return !C;
        case 5: return C;
        case 6: return !Z;
        case 7: return Z;
        case 8: return !V;
        case 9: return V;
        case 10: return !N;
        case 11: return N;
        case 12: return !(N ^ V);
        case 13: return (N ^ V);
        case 14: return !(Z || (N ^ V));
        case 15: return (Z || (N ^ V));
    }
    return 0;
}

static uint32_t g_prev_pc = 0;

static void log_unimpl(uint32_t pc, uint16_t w0, uint16_t w1) {
    g_unimpl++;
    if (++g_unimpl_logged <= 10u) {
        printf("[H8-UNIMPL] pc=0x%06X prev=0x%06X w0=0x%04X w1=0x%04X sp=0x%06X ccr=0x%02X\n",
               pc, g_prev_pc, w0, w1, g_er[7], g_ccr);
        fflush(stdout);
    }
}

static void service_irq(uint32_t vec_num) {
    uint32_t saved = (g_pc & 0x00FFFFFFu) | ((uint32_t)g_ccr << 24);
    push32(saved);
    g_ccr |= H8_CCR_I;
    g_pc = r32(vec_num * 4u) & 0x00FFFFFFu;
    g_sleeping = 0;
}

static uint32_t shift_b(uint8_t op, uint8_t v, int by2) {
    int count = by2 ? 2 : 1;
    uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
    uint8_t ov = 0u;
    for (int i = 0; i < count; i++) {
        switch (op) {
            case 0: c = (v >> 7) & 1u; ov = 0; v = (uint8_t)(v << 1); break; /* SHLL */
            case 1: c = (v >> 7) & 1u; ov = ((v >> 7) ^ (v >> 6)) & 1u; v = (uint8_t)(v << 1); break; /* SHAL */
            case 2: c = v & 1u; ov = 0; v = (uint8_t)(v >> 1); break; /* SHLR */
            case 3: c = v & 1u; ov = 0; v = (uint8_t)((int8_t)v >> 1); break; /* SHAR */
            case 4: { uint8_t nc = (v >> 7) & 1u; v = (uint8_t)((v << 1) | c); c = nc; ov = 0; break; } /* ROTXL */
            case 5: c = (v >> 7) & 1u; v = (uint8_t)((v << 1) | c); ov = 0; break; /* ROTL */
            case 6: { uint8_t nc = v & 1u; v = (uint8_t)((v >> 1) | (c << 7)); c = nc; ov = 0; break; } /* ROTXR */
            case 7: c = v & 1u; v = (uint8_t)((v >> 1) | (c << 7)); ov = 0; break; /* ROTR */
        }
    }
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x80u) g_ccr |= H8_CCR_N;
    if (ov) g_ccr |= H8_CCR_V;
    if (c) g_ccr |= H8_CCR_C;
    return v;
}

static uint16_t shift_w(uint8_t op, uint16_t v, int by2) {
    int count = by2 ? 2 : 1;
    uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
    uint8_t ov = 0u;
    for (int i = 0; i < count; i++) {
        switch (op) {
            case 0: c = (v >> 15) & 1u; ov = 0; v = (uint16_t)(v << 1); break;
            case 1: c = (v >> 15) & 1u; ov = ((v >> 15) ^ (v >> 14)) & 1u; v = (uint16_t)(v << 1); break;
            case 2: c = v & 1u; ov = 0; v = (uint16_t)(v >> 1); break;
            case 3: c = v & 1u; ov = 0; v = (uint16_t)((int16_t)v >> 1); break;
            case 4: { uint8_t nc = (v >> 15) & 1u; v = (uint16_t)((v << 1) | c); c = nc; ov = 0; break; }
            case 5: c = (v >> 15) & 1u; v = (uint16_t)((v << 1) | c); ov = 0; break;
            case 6: { uint8_t nc = v & 1u; v = (uint16_t)((v >> 1) | (c << 15)); c = nc; ov = 0; break; }
            case 7: c = v & 1u; v = (uint16_t)((v >> 1) | (c << 15)); ov = 0; break;
        }
    }
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x8000u) g_ccr |= H8_CCR_N;
    if (ov) g_ccr |= H8_CCR_V;
    if (c) g_ccr |= H8_CCR_C;
    return v;
}

static uint32_t shift_l(uint8_t op, uint32_t v, int by2) {
    int count = by2 ? 2 : 1;
    uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
    uint8_t ov = 0u;
    for (int i = 0; i < count; i++) {
        switch (op) {
            case 0: c = (v >> 31) & 1u; ov = 0; v = v << 1; break;
            case 1: c = (v >> 31) & 1u; ov = ((v >> 31) ^ (v >> 30)) & 1u; v = v << 1; break;
            case 2: c = v & 1u; ov = 0; v = v >> 1; break;
            case 3: c = v & 1u; ov = 0; v = (uint32_t)((int32_t)v >> 1); break;
            case 4: { uint8_t nc = (v >> 31) & 1u; v = (v << 1) | c; c = nc; ov = 0; break; }
            case 5: c = (v >> 31) & 1u; v = (v << 1) | c; ov = 0; break;
            case 6: { uint8_t nc = v & 1u; v = (v >> 1) | ((uint32_t)c << 31); c = nc; ov = 0; break; }
            case 7: c = v & 1u; v = (v >> 1) | ((uint32_t)c << 31); ov = 0; break;
        }
    }
    g_ccr &= (uint8_t)~(H8_CCR_N | H8_CCR_Z | H8_CCR_V | H8_CCR_C);
    if (v == 0) g_ccr |= H8_CCR_Z;
    if (v & 0x80000000u) g_ccr |= H8_CCR_N;
    if (ov) g_ccr |= H8_CCR_V;
    if (c) g_ccr |= H8_CCR_C;
    return v;
}

static uint8_t exec_bitop(uint8_t bop, uint8_t val, int bit, int is_write_out, int *wrote) {
    bit &= 7;
    uint8_t mask = (uint8_t)(1u << bit);
    uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
    uint8_t b = (val & mask) ? 1u : 0u;
    *wrote = 0;
    switch (bop) {
        case 0x60: case 0x70: /* BSET */ val |= mask; *wrote = is_write_out; break;
        case 0x61: case 0x71: /* BNOT */ val ^= mask; *wrote = is_write_out; break;
        case 0x62: case 0x72: /* BCLR */ val &= (uint8_t)~mask; *wrote = is_write_out; break;
        case 0x63: case 0x73: /* BTST */ g_ccr = (uint8_t)((g_ccr & ~H8_CCR_Z) | (b ? 0u : H8_CCR_Z)); break;
        case 0x74: /* BOR/BIOR */ g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | ((c | b) ? H8_CCR_C : 0u)); break;
        case 0x75: /* BXOR/BIXOR */ g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | ((c ^ b) ? H8_CCR_C : 0u)); break;
        case 0x76: /* BAND/BIAND */ g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | ((c & b) ? H8_CCR_C : 0u)); break;
        case 0x77: /* BLD/BILD */ g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | (b ? H8_CCR_C : 0u)); break;
        case 0x67: /* BST/BIST */ val = c ? (uint8_t)(val | mask) : (uint8_t)(val & ~mask); *wrote = is_write_out; break;
    }
    return val;
}

static void exec_bit_mem(uint32_t addr, uint16_t w1) {
    uint8_t op = (uint8_t)(w1 >> 8);
    int bnum = (w1 >> 4) & 7;
    int inv = (w1 >> 7) & 1;
    uint8_t v = r8(addr);
    int wrote = 0;
    if (op >= 0x70 && op <= 0x73) {
        v = exec_bitop(op, v, bnum, 1, &wrote);
    } else if (op >= 0x60 && op <= 0x63) {
        v = exec_bitop(op, v, rb((w1 >> 4) & 15), 1, &wrote);
    } else if (op == 0x67) {
        uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
        if (inv) c ^= 1u;
        v = c ? (uint8_t)(v | (1u << bnum)) : (uint8_t)(v & ~(1u << bnum));
        wrote = 1;
    } else if (op >= 0x74 && op <= 0x77) {
        uint8_t bit = ((v >> bnum) & 1u) ^ (uint8_t)inv;
        uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
        uint8_t nc = c;
        if (op == 0x74) nc = c | bit;
        else if (op == 0x75) nc = c ^ bit;
        else if (op == 0x76) nc = c & bit;
        else nc = bit;
        g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | (nc ? H8_CCR_C : 0u));
    }
    if (wrote) w8(addr, v);
}

static int h8_step_one(void) {
    uint32_t pc0 = g_pc;
    uint16_t w0 = fetch16();
    g_prev_pc = pc0;
    uint8_t op = (uint8_t)(w0 >> 8);
    uint8_t lo = (uint8_t)(w0 & 0xFFu);
    int hi_n = (lo >> 4) & 15;
    int lo_n = lo & 15;
    g_insns++;

    if (op >= 0x80) {
        uint8_t imm = lo;
        int r = op & 15;
        uint8_t v = rb(r);
        switch (op >> 4) {
            case 0x8: wb(r, add_b(v, imm, 0)); break;
            case 0x9: wb(r, add_b(v, imm, (g_ccr & H8_CCR_C) ? 1u : 0u)); break;
            case 0xA: sub_b(v, imm, 0, 0); break;
            case 0xB: wb(r, sub_b(v, imm, (g_ccr & H8_CCR_C) ? 1u : 0u, 1)); break;
            case 0xC: v |= imm; wb(r, v); set_nzv0_b(v); break;
            case 0xD: v ^= imm; wb(r, v); set_nzv0_b(v); break;
            case 0xE: v &= imm; wb(r, v); set_nzv0_b(v); break;
            case 0xF: wb(r, imm); set_nzv0_b(imm); break;
        }
        return 2;
    }

    if (op >= 0x20 && op <= 0x2F) { uint8_t v = r8(0xFFFF00u | lo); wb(op & 15, v); set_nzv0_b(v); return 4; }
    if (op >= 0x30 && op <= 0x3F) { uint8_t v = rb(op & 15); w8(0xFFFF00u | lo, v); set_nzv0_b(v); return 4; }
    if (op >= 0x40 && op <= 0x4F) {
        if (cond_ok(op & 15)) g_pc = (g_pc + (int32_t)(int8_t)lo) & 0x00FFFFFFu;
        return 4;
    }

    switch (op) {
        case 0x00: return 2; /* NOP */
        case 0x01: {
            if (lo == 0x00) {
                uint16_t w1 = fetch16();
                uint8_t o1 = (uint8_t)(w1 >> 8);
                int s = (w1 >> 4) & 7;
                int d = w1 & 15;
                if (o1 == 0x69) {
                    int er = (w1 >> 4) & 7;
                    if (w1 & 0x80) { uint32_t v = rl(d & 7); w32(rl(er), v); set_nzv0_l(v); }
                    else           { uint32_t v = r32(rl(er)); wl(d & 7, v); set_nzv0_l(v); }
                } else if (o1 == 0x6B) {
                    int to_mem = (w1 & 0x80) != 0;
                    int mode = (w1 >> 4) & 7;
                    uint32_t a = (mode == 0) ? ((uint32_t)(int32_t)(int16_t)fetch16() & 0x00FFFFFFu) : (fetch32() & 0x00FFFFFFu);
                    if (to_mem) { uint32_t v = rl(d & 7); w32(a, v); set_nzv0_l(v); }
                    else        { uint32_t v = r32(a); wl(d & 7, v); set_nzv0_l(v); }
                } else if (o1 == 0x6D) {
                    int er = (w1 >> 4) & 7;
                    if (w1 & 0x80) { uint32_t v = rl(d & 7); g_er[er] = (g_er[er] - 4u) & 0x00FFFFFFu; w32(g_er[er], v); set_nzv0_l(v); }
                    else           { uint32_t v = r32(g_er[er]); g_er[er] = (g_er[er] + 4u) & 0x00FFFFFFu; wl(d & 7, v); set_nzv0_l(v); }
                } else if (o1 == 0x6F) {
                    int er = (w1 >> 4) & 7;
                    int32_t disp = (int32_t)(int16_t)fetch16();
                    uint32_t a = (rl(er) + (uint32_t)disp) & 0x00FFFFFFu;
                    if (w1 & 0x80) { uint32_t v = rl(d & 7); w32(a, v); set_nzv0_l(v); }
                    else           { uint32_t v = r32(a); wl(d & 7, v); set_nzv0_l(v); }
                } else if (o1 == 0x78) {
                    uint16_t w2 = fetch16();
                    int32_t disp = (int32_t)(int32_t)(fetch32() & 0x00FFFFFFu);
                    if (disp & 0x00800000) disp |= (int32_t)0xFF000000u;
                    uint32_t a = (rl(s) + (uint32_t)disp) & 0x00FFFFFFu;
                    int rd = w2 & 7;
                    if (w2 & 0x80) { uint32_t v = rl(rd); w32(a, v); set_nzv0_l(v); }
                    else           { uint32_t v = r32(a); wl(rd, v); set_nzv0_l(v); }
                } else {
                    log_unimpl(pc0, w0, w1);
                }
                return 6;
            } else if (lo == 0x40) {
                uint16_t w1 = fetch16();
                (void)w1; /* LDC/STC EXR or extended */
                return 4;
            } else if (lo == 0x80) {
                g_sleeping = 1;
                return 4;
            } else if (lo == 0xC0) {
                uint16_t w1 = fetch16();
                int s = (w1 >> 4) & 15, d = w1 & 7;
                if ((w1 >> 8) == 0x50) { int16_t r = (int16_t)(int8_t)rb(s) * (int16_t)(int8_t)(rw(d) & 0xFF); ww(d, (uint16_t)r); set_nzv0_w((uint16_t)r); }
                else if ((w1 >> 8) == 0x52) { int32_t r = (int32_t)(int16_t)rw(s) * (int32_t)(int16_t)(rl(d) & 0xFFFFu); wl(d, (uint32_t)r); set_nzv0_l((uint32_t)r); }
                else log_unimpl(pc0, w0, w1);
                return 14;
            } else if (lo == 0xD0) {
                uint16_t w1 = fetch16();
                int s = (w1 >> 4) & 15, d = w1 & 7;
                if ((w1 >> 8) == 0x51) {
                    int8_t dv = (int8_t)rb(s); int16_t nm = (int16_t)rw(d);
                    if (dv) { int q = nm / dv, rm = nm % dv; ww(d, (uint16_t)(((uint16_t)(uint8_t)rm << 8) | (uint8_t)q)); }
                } else if ((w1 >> 8) == 0x53) {
                    int16_t dv = (int16_t)rw(s); int32_t nm = (int32_t)rl(d);
                    if (dv) { int32_t q = nm / dv, rm = nm % dv; wl(d, ((uint32_t)(uint16_t)rm << 16) | (uint16_t)q); }
                } else log_unimpl(pc0, w0, w1);
                return 14;
            } else if (lo == 0xF0) {
                uint16_t w1 = fetch16();
                uint8_t o1 = (uint8_t)(w1 >> 8);
                int s = (w1 >> 4) & 7, d = w1 & 7;
                uint32_t res = 0;
                if (o1 == 0x64) res = rl(d) | rl(s);
                else if (o1 == 0x65) res = rl(d) ^ rl(s);
                else if (o1 == 0x66) res = rl(d) & rl(s);
                else { log_unimpl(pc0, w0, w1); return 4; }
                wl(d, res); set_nzv0_l(res);
                return 4;
            }
            log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x02: wb(lo_n, g_ccr); return 2; /* STC CCR, Rd */
        case 0x03: g_ccr = rb(lo_n); return 2; /* LDC Rs, CCR */
        case 0x04: g_ccr |= lo; return 2; /* ORC */
        case 0x05: g_ccr ^= lo; return 2; /* XORC */
        case 0x06: g_ccr &= lo; return 2; /* ANDC */
        case 0x07: g_ccr = lo; return 2;  /* LDC #imm, CCR */
        case 0x08: wb(lo_n, add_b(rb(lo_n), rb(hi_n), 0)); return 2;
        case 0x09: ww(lo_n, add_w(rw(lo_n), rw(hi_n))); return 2;
        case 0x0A: {
            if (hi_n == 0) { uint8_t v = (uint8_t)(rb(lo_n) + 1u); wb(lo_n, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x80) g_ccr |= H8_CCR_N; if (v==0x80) g_ccr |= H8_CCR_V; }
            else if (hi_n >= 8) wl(lo_n & 7, add_l(rl(lo_n & 7), rl(hi_n & 7)));
            else log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x0B: {
            uint32_t inc = (hi_n == 0) ? 1u : (hi_n == 8) ? 2u : 4u;
            if (hi_n == 5 || hi_n == 7) { uint16_t v = (uint16_t)(rw(lo_n) + (hi_n == 5 ? 1u : 2u)); ww(lo_n, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x8000) g_ccr |= H8_CCR_N; if (v == (hi_n==5?0x8000:0x8000)) { if ((hi_n==5 && v==0x8000) || (hi_n==7 && (v==0x8000||v==0x8001))) g_ccr |= H8_CCR_V; } }
            else if (hi_n == 0xD || hi_n == 0xF) { uint32_t d = (hi_n == 0xD) ? 1u : 2u; uint32_t v = rl(lo_n & 7) + d; wl(lo_n & 7, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x80000000u) g_ccr |= H8_CCR_N; }
            else wl(lo_n & 7, (rl(lo_n & 7) + inc)); /* ADDS */
            return 2;
        }
        case 0x0C: { uint8_t v = rb(hi_n); wb(lo_n, v); set_nzv0_b(v); return 2; }
        case 0x0D: { uint16_t v = rw(hi_n); ww(lo_n, v); set_nzv0_w(v); return 2; }
        case 0x0E: wb(lo_n, add_b(rb(lo_n), rb(hi_n), (g_ccr & H8_CCR_C) ? 1u : 0u)); return 2;
        case 0x0F: {
            if (hi_n >= 8) { uint32_t v = rl(hi_n & 7); wl(lo_n & 7, v); set_nzv0_l(v); }
            else log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x10: {
            if (hi_n == 0) wb(lo_n, (uint8_t)shift_b(0, rb(lo_n), 0));
            else if (hi_n == 1) ww(lo_n, shift_w(0, rw(lo_n), 0));
            else if (hi_n == 3) wl(lo_n & 7, shift_l(0, rl(lo_n & 7), 0));
            else if (hi_n == 4) wb(lo_n, (uint8_t)shift_b(0, rb(lo_n), 1));
            else if (hi_n == 5) ww(lo_n, shift_w(0, rw(lo_n), 1));
            else if (hi_n == 7) wl(lo_n & 7, shift_l(0, rl(lo_n & 7), 1));
            else if (hi_n == 8) wb(lo_n, (uint8_t)shift_b(1, rb(lo_n), 0));
            else if (hi_n == 9) ww(lo_n, shift_w(1, rw(lo_n), 0));
            else if (hi_n == 0xB) wl(lo_n & 7, shift_l(1, rl(lo_n & 7), 0));
            else if (hi_n == 0xC) wb(lo_n, (uint8_t)shift_b(1, rb(lo_n), 1));
            else if (hi_n == 0xD) ww(lo_n, shift_w(1, rw(lo_n), 1));
            else if (hi_n == 0xF) wl(lo_n & 7, shift_l(1, rl(lo_n & 7), 1));
            return 2;
        }
        case 0x11: {
            int sub = (hi_n & 8) ? 3 : 2;
            if ((hi_n & 3) == 0) wb(lo_n, (uint8_t)shift_b(sub, rb(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 1) ww(lo_n, shift_w(sub, rw(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 3) wl(lo_n & 7, shift_l(sub, rl(lo_n & 7), (hi_n & 4) != 0));
            return 2;
        }
        case 0x12: {
            int sub = (hi_n & 8) ? 5 : 4;
            if ((hi_n & 3) == 0) wb(lo_n, (uint8_t)shift_b(sub, rb(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 1) ww(lo_n, shift_w(sub, rw(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 3) wl(lo_n & 7, shift_l(sub, rl(lo_n & 7), (hi_n & 4) != 0));
            return 2;
        }
        case 0x13: {
            int sub = (hi_n & 8) ? 7 : 6;
            if ((hi_n & 3) == 0) wb(lo_n, (uint8_t)shift_b(sub, rb(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 1) ww(lo_n, shift_w(sub, rw(lo_n), (hi_n & 4) != 0));
            else if ((hi_n & 3) == 3) wl(lo_n & 7, shift_l(sub, rl(lo_n & 7), (hi_n & 4) != 0));
            return 2;
        }
        case 0x14: { uint8_t v = rb(lo_n) | rb(hi_n); wb(lo_n, v); set_nzv0_b(v); return 2; }
        case 0x15: { uint8_t v = rb(lo_n) ^ rb(hi_n); wb(lo_n, v); set_nzv0_b(v); return 2; }
        case 0x16: { uint8_t v = rb(lo_n) & rb(hi_n); wb(lo_n, v); set_nzv0_b(v); return 2; }
        case 0x17: {
            if (hi_n == 0) { uint8_t v = (uint8_t)~rb(lo_n); wb(lo_n, v); set_nzv0_b(v); }
            else if (hi_n == 1) { uint16_t v = (uint16_t)~rw(lo_n); ww(lo_n, v); set_nzv0_w(v); }
            else if (hi_n == 3) { uint32_t v = ~rl(lo_n & 7); wl(lo_n & 7, v); set_nzv0_l(v); }
            else if (hi_n == 5) { uint16_t v = (uint16_t)(rw(lo_n) & 0x00FFu); ww(lo_n, v); set_nzv0_w(v); } /* EXTU.W */
            else if (hi_n == 7) { uint32_t v = rl(lo_n & 7) & 0x0000FFFFu; wl(lo_n & 7, v); set_nzv0_l(v); } /* EXTU.L */
            else if (hi_n == 8) { uint8_t v = sub_b(0, rb(lo_n), 0, 0); wb(lo_n, v); } /* NEG.B */
            else if (hi_n == 9) { uint16_t v = sub_w(0, rw(lo_n)); ww(lo_n, v); } /* NEG.W */
            else if (hi_n == 0xB) { uint32_t v = sub_l(0, rl(lo_n & 7)); wl(lo_n & 7, v); } /* NEG.L */
            else if (hi_n == 0xD) { uint16_t v = (uint16_t)(int16_t)(int8_t)(rw(lo_n) & 0xFFu); ww(lo_n, v); set_nzv0_w(v); } /* EXTS.W */
            else if (hi_n == 0xF) { uint32_t v = (uint32_t)(int32_t)(int16_t)(rl(lo_n & 7) & 0xFFFFu); wl(lo_n & 7, v); set_nzv0_l(v); } /* EXTS.L */
            else log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x18: wb(lo_n, sub_b(rb(lo_n), rb(hi_n), 0, 0)); return 2;
        case 0x19: ww(lo_n, sub_w(rw(lo_n), rw(hi_n))); return 2;
        case 0x1A: {
            if (hi_n == 0) { uint8_t o = rb(lo_n); uint8_t v = (uint8_t)(o - 1u); wb(lo_n, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x80) g_ccr |= H8_CCR_N; if (o==0x80) g_ccr |= H8_CCR_V; }
            else if (hi_n >= 8) wl(lo_n & 7, sub_l(rl(lo_n & 7), rl(hi_n & 7)));
            else log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x1B: {
            if (hi_n == 5 || hi_n == 7) { uint16_t d = (hi_n == 5) ? 1u : 2u; uint16_t v = (uint16_t)(rw(lo_n) - d); ww(lo_n, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x8000) g_ccr |= H8_CCR_N; }
            else if (hi_n == 0xD || hi_n == 0xF) { uint32_t d = (hi_n == 0xD) ? 1u : 2u; uint32_t v = rl(lo_n & 7) - d; wl(lo_n & 7, v); g_ccr &= ~(H8_CCR_N|H8_CCR_Z|H8_CCR_V); if (!v) g_ccr |= H8_CCR_Z; if (v&0x80000000u) g_ccr |= H8_CCR_N; }
            else { uint32_t dec = (hi_n == 0) ? 1u : (hi_n == 8) ? 2u : 4u; wl(lo_n & 7, rl(lo_n & 7) - dec); } /* SUBS */
            return 2;
        }
        case 0x1C: sub_b(rb(lo_n), rb(hi_n), 0, 0); return 2;
        case 0x1D: sub_w(rw(lo_n), rw(hi_n)); return 2;
        case 0x1E: wb(lo_n, sub_b(rb(lo_n), rb(hi_n), (g_ccr & H8_CCR_C) ? 1u : 0u, 1)); return 2;
        case 0x1F: {
            if (hi_n >= 8) sub_l(rl(lo_n & 7), rl(hi_n & 7));
            else log_unimpl(pc0, w0, 0);
            return 2;
        }
        case 0x50: { uint16_t r = (uint16_t)rb(hi_n) * (uint16_t)(rw(lo_n) & 0xFFu); ww(lo_n, r); return 14; }
        case 0x51: { uint8_t d = rb(hi_n); uint16_t n = rw(lo_n); g_ccr &= ~(H8_CCR_N|H8_CCR_Z); if (!d) g_ccr |= H8_CCR_Z; else { uint8_t q = (uint8_t)(n / d), rm = (uint8_t)(n % d); ww(lo_n, (uint16_t)(((uint16_t)rm << 8) | q)); if (!q) g_ccr |= H8_CCR_Z; if (q & 0x80) g_ccr |= H8_CCR_N; } return 14; }
        case 0x52: { uint32_t r = (uint32_t)rw(hi_n) * (rl(lo_n & 7) & 0xFFFFu); wl(lo_n & 7, r); return 14; }
        case 0x53: { uint16_t d = rw(hi_n); uint32_t n = rl(lo_n & 7); g_ccr &= ~(H8_CCR_N|H8_CCR_Z); if (!d) g_ccr |= H8_CCR_Z; else { uint16_t q = (uint16_t)(n / d), rm = (uint16_t)(n % d); wl(lo_n & 7, ((uint32_t)rm << 16) | q); if (!q) g_ccr |= H8_CCR_Z; if (q & 0x8000) g_ccr |= H8_CCR_N; } return 14; }
        case 0x54: g_pc = pop32() & 0x00FFFFFFu; return 8; /* RTS */
        case 0x55: { uint32_t t = (g_pc + (int32_t)(int8_t)lo) & 0x00FFFFFFu; push32(g_pc); g_pc = t; return 8; } /* BSR d:8 */
        case 0x56: { uint32_t s = pop32(); g_ccr = (uint8_t)(s >> 24); g_pc = s & 0x00FFFFFFu; return 10; } /* RTE */
        case 0x57: service_irq(8u + (uint32_t)(hi_n & 3)); return 10; /* TRAPA */
        case 0x58: { int16_t d = (int16_t)fetch16(); if (cond_ok(hi_n)) g_pc = (g_pc + (int32_t)d) & 0x00FFFFFFu; return 6; } /* Bcc d:16 */
        case 0x59: g_pc = rl(hi_n & 7) & 0x00FFFFFFu; return 4; /* JMP @ERn */
        case 0x5A: { uint32_t a = ((uint32_t)lo << 16) | fetch16(); g_pc = a & 0x00FFFFFFu; return 6; } /* JMP @aa:24 */
        case 0x5B: g_pc = r32((uint32_t)lo) & 0x00FFFFFFu; return 6; /* JMP @@aa:8 */
        case 0x5C: { int16_t d = (int16_t)fetch16(); uint32_t t = (g_pc + (int32_t)d) & 0x00FFFFFFu; push32(g_pc); g_pc = t; return 8; } /* BSR d:16 */
        case 0x5D: { uint32_t t = rl(hi_n & 7) & 0x00FFFFFFu; push32(g_pc); g_pc = t; return 6; } /* JSR @ERn */
        case 0x5E: { uint32_t t = (((uint32_t)lo << 16) | fetch16()) & 0x00FFFFFFu; push32(g_pc); g_pc = t; return 8; } /* JSR @aa:24 */
        case 0x5F: { uint32_t t = r32((uint32_t)lo) & 0x00FFFFFFu; push32(g_pc); g_pc = t; return 8; } /* JSR @@aa:8 */
        case 0x60: case 0x61: case 0x62: case 0x63: {
            int wrote = 0;
            uint8_t v = exec_bitop(op, rb(lo_n), rb(hi_n), 1, &wrote);
            if (wrote) wb(lo_n, v);
            return 2;
        }
        case 0x64: { uint16_t v = rw(lo_n) | rw(hi_n); ww(lo_n, v); set_nzv0_w(v); return 2; }
        case 0x65: { uint16_t v = rw(lo_n) ^ rw(hi_n); ww(lo_n, v); set_nzv0_w(v); return 2; }
        case 0x66: { uint16_t v = rw(lo_n) & rw(hi_n); ww(lo_n, v); set_nzv0_w(v); return 2; }
        case 0x67: {
            int wrote = 0;
            uint8_t v = rb(lo_n);
            uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
            if (hi_n & 8) c ^= 1u;
            int b = hi_n & 7;
            v = c ? (uint8_t)(v | (1u << b)) : (uint8_t)(v & ~(1u << b));
            wb(lo_n, v);
            (void)wrote;
            return 2;
        }
        case 0x68: {
            int er = hi_n & 7;
            if (hi_n & 8) { uint8_t v = rb(lo_n); w8(rl(er), v); set_nzv0_b(v); }
            else          { uint8_t v = r8(rl(er)); wb(lo_n, v); set_nzv0_b(v); }
            return 4;
        }
        case 0x69: {
            int er = hi_n & 7;
            if (hi_n & 8) { uint16_t v = rw(lo_n); w16(rl(er), v); set_nzv0_w(v); }
            else          { uint16_t v = r16(rl(er)); ww(lo_n, v); set_nzv0_w(v); }
            return 4;
        }
        case 0x6A: {
            int to_mem = (hi_n & 8) != 0;
            int mode = hi_n & 7;
            if (mode == 0 || mode == 2) {
                uint32_t a = (mode == 0) ? ((uint32_t)(int32_t)(int16_t)fetch16() & 0x00FFFFFFu) : (fetch32() & 0x00FFFFFFu);
                if (to_mem) { uint8_t v = rb(lo_n); w8(a, v); set_nzv0_b(v); }
                else        { uint8_t v = r8(a); wb(lo_n, v); set_nzv0_b(v); }
            } else log_unimpl(pc0, w0, 0);
            return 6;
        }
        case 0x6B: {
            int to_mem = (hi_n & 8) != 0;
            int mode = hi_n & 7;
            if (mode == 0 || mode == 2) {
                uint32_t a = (mode == 0) ? ((uint32_t)(int32_t)(int16_t)fetch16() & 0x00FFFFFFu) : (fetch32() & 0x00FFFFFFu);
                if (to_mem) { uint16_t v = rw(lo_n); w16(a, v); set_nzv0_w(v); }
                else        { uint16_t v = r16(a); ww(lo_n, v); set_nzv0_w(v); }
            } else log_unimpl(pc0, w0, 0);
            return 6;
        }
        case 0x6C: {
            int er = hi_n & 7;
            uint32_t step = (er == 7) ? 2u : 1u;
            if (hi_n & 8) { uint8_t v = rb(lo_n); g_er[er] = (g_er[er] - step) & 0x00FFFFFFu; w8(g_er[er], v); set_nzv0_b(v); }
            else          { uint8_t v = r8(g_er[er]); g_er[er] = (g_er[er] + step) & 0x00FFFFFFu; wb(lo_n, v); set_nzv0_b(v); }
            return 4;
        }
        case 0x6D: {
            int er = hi_n & 7;
            if (hi_n & 8) { uint16_t v = rw(lo_n); g_er[er] = (g_er[er] - 2u) & 0x00FFFFFFu; w16(g_er[er], v); set_nzv0_w(v); }
            else          { uint16_t v = r16(g_er[er]); g_er[er] = (g_er[er] + 2u) & 0x00FFFFFFu; ww(lo_n, v); set_nzv0_w(v); }
            return 4;
        }
        case 0x6E: {
            int er = hi_n & 7;
            uint32_t a = (rl(er) + (int32_t)(int16_t)fetch16()) & 0x00FFFFFFu;
            if (hi_n & 8) { uint8_t v = rb(lo_n); w8(a, v); set_nzv0_b(v); }
            else          { uint8_t v = r8(a); wb(lo_n, v); set_nzv0_b(v); }
            return 6;
        }
        case 0x6F: {
            int er = hi_n & 7;
            uint32_t a = (rl(er) + (int32_t)(int16_t)fetch16()) & 0x00FFFFFFu;
            if (hi_n & 8) { uint16_t v = rw(lo_n); w16(a, v); set_nzv0_w(v); }
            else          { uint16_t v = r16(a); ww(lo_n, v); set_nzv0_w(v); }
            return 6;
        }
        case 0x70: case 0x71: case 0x72: case 0x73: {
            int wrote = 0;
            uint8_t v = exec_bitop(op, rb(lo_n), hi_n & 7, 1, &wrote);
            if (wrote) wb(lo_n, v);
            return 2;
        }
        case 0x74: case 0x75: case 0x76: case 0x77: {
            uint8_t bit = ((rb(lo_n) >> (hi_n & 7)) & 1u) ^ (uint8_t)((hi_n >> 3) & 1);
            uint8_t c = (g_ccr & H8_CCR_C) ? 1u : 0u;
            uint8_t nc = (op == 0x74) ? (c | bit) : (op == 0x75) ? (c ^ bit) : (op == 0x76) ? (c & bit) : bit;
            g_ccr = (uint8_t)((g_ccr & ~H8_CCR_C) | (nc ? H8_CCR_C : 0u));
            return 2;
        }
        case 0x78: {
            int er = hi_n & 7;
            uint16_t w1 = fetch16();
            int32_t disp = (int32_t)(fetch32() & 0x00FFFFFFu);
            if (disp & 0x00800000) disp |= (int32_t)0xFF000000u;
            uint32_t a = (rl(er) + (uint32_t)disp) & 0x00FFFFFFu;
            int r = w1 & 15;
            if ((w1 >> 8) == 0x6A) {
                if (w1 & 0x80) { uint8_t v = rb(r); w8(a, v); set_nzv0_b(v); }
                else           { uint8_t v = r8(a); wb(r, v); set_nzv0_b(v); }
            } else if ((w1 >> 8) == 0x6B) {
                if (w1 & 0x80) { uint16_t v = rw(r); w16(a, v); set_nzv0_w(v); }
                else           { uint16_t v = r16(a); ww(r, v); set_nzv0_w(v); }
            } else log_unimpl(pc0, w0, w1);
            return 8;
        }
        case 0x79: {
            uint16_t imm = fetch16();
            uint16_t v = rw(lo_n);
            switch (hi_n) {
                case 0: ww(lo_n, imm); set_nzv0_w(imm); break;
                case 1: ww(lo_n, add_w(v, imm)); break;
                case 2: sub_w(v, imm); break;
                case 3: ww(lo_n, sub_w(v, imm)); break;
                case 4: v |= imm; ww(lo_n, v); set_nzv0_w(v); break;
                case 5: v ^= imm; ww(lo_n, v); set_nzv0_w(v); break;
                case 6: v &= imm; ww(lo_n, v); set_nzv0_w(v); break;
                default: log_unimpl(pc0, w0, imm); break;
            }
            return 4;
        }
        case 0x7A: {
            uint32_t imm = fetch32();
            int r = lo_n & 7;
            uint32_t v = rl(r);
            switch (hi_n) {
                case 0: wl(r, imm); set_nzv0_l(imm); break;
                case 1: wl(r, add_l(v, imm)); break;
                case 2: sub_l(v, imm); break;
                case 3: wl(r, sub_l(v, imm)); break;
                case 4: v |= imm; wl(r, v); set_nzv0_l(v); break;
                case 5: v ^= imm; wl(r, v); set_nzv0_l(v); break;
                case 6: v &= imm; wl(r, v); set_nzv0_l(v); break;
                default: log_unimpl(pc0, w0, (uint16_t)imm); break;
            }
            return 6;
        }
        case 0x7B: {
            uint16_t w1 = fetch16();
            (void)w1;
            uint32_t cnt = (lo == 0x5C) ? (uint32_t)(rw(4) & 0xFFu) : (uint32_t)rw(4);
            while (cnt-- > 0) {
                w8(g_er[6], r8(g_er[5]));
                g_er[5] = (g_er[5] + 1u) & 0x00FFFFFFu;
                g_er[6] = (g_er[6] + 1u) & 0x00FFFFFFu;
            }
            if (lo == 0x5C) ww(4, (uint16_t)(rw(4) & 0xFF00u));
            else ww(4, 0u);
            return 8;
        }
        case 0x7C: case 0x7D: exec_bit_mem(rl(hi_n & 7), fetch16()); return 6;
        case 0x7E: case 0x7F: exec_bit_mem(0xFFFF00u | lo, fetch16()); return 6;
        default: log_unimpl(pc0, w0, 0); return 2;
    }
}

static void tick_itu(int cycles) {
    for (int ch = 0; ch < 5; ch++) {
        if (!(g_itu_tstr & (1u << ch))) continue;
        ItuCh *t = &g_itu[ch];
        int psc = t->tcr & 3;
        int div = (psc == 0) ? 1 : (psc == 1) ? 2 : (psc == 2) ? 4 : 8;
        t->prescale_acc += (uint32_t)cycles;
        while (t->prescale_acc >= (uint32_t)div) {
            t->prescale_acc -= (uint32_t)div;
            t->tcnt++;
            if (t->tcnt == 0u) {
                t->tsr |= 0x04u; /* OVF */
                if (t->tier & 0x04u) g_irq_ovi_mask |= (uint8_t)(1u << ch);
            }
            if (t->gra != 0 && t->tcnt >= t->gra) {
                t->tsr |= 0x01u;
                if (((t->tcr >> 5) & 3) == 1) t->tcnt = 0; /* clear on GRA match */
                if (t->tier & 0x01u) g_irq_pending_mask |= (uint8_t)(1u << ch);
            }
        }
    }
}

int psx_h8_init(const char *rom_path, uint8_t *shared_ram_64k) {
    FILE *f = fopen(rom_path, "rb");
    if (!f) return -1;
    uint8_t raw[H8_ROM_SIZE];
    if (fread(raw, 1, H8_ROM_SIZE, f) != H8_ROM_SIZE) {
        fclose(f);
        return -1;
    }
    fclose(f);
    /* 16-bit byte-swap (ROM_LOAD16_WORD_SWAP) */
    for (size_t i = 0; i < H8_ROM_SIZE; i += 2) {
        g_rom[i]     = raw[i + 1];
        g_rom[i + 1] = raw[i];
    }
    memset(g_int_ram, 0, sizeof(g_int_ram));
    memset(g_er, 0, sizeof(g_er));
    memset(g_itu, 0, sizeof(g_itu));
    g_itu_tstr = g_itu_tsnc = g_itu_tmdr = g_itu_tfcr = g_itu_tocr = 0;
    g_shared_ram = shared_ram_64k;
    g_pc = r32(0x000000u) & 0x00FFFFFFu;
    g_ccr = H8_CCR_I;
    g_irq1_pending = 0;
    g_irq_pending_mask = 0;
    g_sleeping = 0;
    g_insns = 0;
    g_c352_writes = 0;
    g_unimpl = 0;
    g_unimpl_logged = 0;
    g_active = 1;
    printf("[SYS12-H8] Loaded %s (reset PC=0x%06X)\n", rom_path, g_pc);
    fflush(stdout);
    return 0;
}

void psx_h8_vblank_irq(void) {
    if (!g_active) return;
    g_irq1_pending = 1;
    g_sleeping = 0;
}

void psx_h8_step_cycles(int cycles) {
    if (!g_active) return;
    int done = 0;
    while (done < cycles) {
        if (!(g_ccr & H8_CCR_I)) {
            if (g_irq1_pending) {
                g_irq1_pending = 0;
                service_irq(13u);
            } else if (g_irq_pending_mask & 1u) {
                g_irq_pending_mask &= ~1u;
                service_irq(24u); /* IMIA0 */
            } else if (g_irq_ovi_mask & 1u) {
                g_irq_ovi_mask &= ~1u;
                service_irq(26u); /* OVI0 */
            } else if (g_irq_pending_mask & 2u) {
                g_irq_pending_mask &= ~2u;
                service_irq(28u); /* IMIA1 */
            } else if (g_irq_ovi_mask & 2u) {
                g_irq_ovi_mask &= ~2u;
                service_irq(30u); /* OVI1 */
            } else if (g_irq_pending_mask & 4u) {
                g_irq_pending_mask &= ~4u;
                service_irq(32u); /* IMIA2 */
            } else if (g_irq_ovi_mask & 4u) {
                g_irq_ovi_mask &= ~4u;
                service_irq(34u); /* OVI2 */
            }
        }
        int step = g_sleeping ? 16 : h8_step_one();
        if (step <= 0) step = 2;
        tick_itu(step);
        done += step;
    }
}

void psx_h8_get_stats(uint64_t *insns, uint32_t *c352_writes, uint32_t *unimpl_count) {
    if (insns) *insns = g_insns;
    if (c352_writes) *c352_writes = g_c352_writes;
    if (unimpl_count) *unimpl_count = g_unimpl;
}

uint32_t psx_h8_get_pc(void) { return g_pc; }
int psx_h8_is_active(void) { return g_active; }

void psx_h8_shutdown(void) {
    g_active = 0;
    g_shared_ram = NULL;
}
