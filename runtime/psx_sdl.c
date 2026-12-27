#ifdef PSX_USE_SDL
#include "psx_win32.h"
#include "psx_gpu.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SDL_Window   *g_win = NULL;
static SDL_Renderer *g_ren = NULL;
static SDL_Texture  *g_tex = NULL;
static int g_tex_w = 0, g_tex_h = 0;
static uint32_t *g_fb32 = NULL;
static int g_fb_w = 0, g_fb_h = 0;
static int g_quit = 0;

static SDL_GameController *g_pad[2] = { NULL, NULL };
static uint64_t g_qpf = 0, g_next_frame = 0, g_fps_t0 = 0;
static int g_fps_frames = 0;
static double g_last_fps = 0.0;
static int g_is_fullscreen = 0;
static int g_coin_edge = 0;

#ifdef __ANDROID__
#define MAX_TOUCH 10
typedef struct { SDL_FingerID id; float x, y; int active; } TouchPt;
static TouchPt g_touches[MAX_TOUCH];
static uint16_t g_touch_pad = 0;
static int g_touch_scale_prev = 0;
#endif

static PsxDisplayCfg g_cfg = {
    2, 960, 720, 0, 0, 1, 1, 1,
    "Killers' Heaven PS1 Static Recomp"
};

void psx_win32_configure(const PsxDisplayCfg *cfg) {
    if (!cfg) return;
    g_cfg = *cfg;
    if (g_cfg.scale < 1) g_cfg.scale = 1;
    if (g_cfg.scale > 4) g_cfg.scale = 4;
    if (!g_cfg.title || !g_cfg.title[0]) g_cfg.title = "Killers' Heaven PS1 Static Recomp";
    psx_gpu_set_scale(g_cfg.scale);
}

static void open_controllers(void) {
    int n = SDL_NumJoysticks();
    int slot = 0;
    for (int i = 0; i < n && slot < 2; i++) {
        if (SDL_IsGameController(i) && !g_pad[slot]) {
            g_pad[slot] = SDL_GameControllerOpen(i);
            slot++;
        }
    }
}

static void apply_filter_hint(void) {
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, g_cfg.filter_linear ? "linear" : "nearest");
    if (g_tex) {
        SDL_DestroyTexture(g_tex);
        g_tex = NULL;
        g_tex_w = g_tex_h = 0;
    }
}

int psx_win32_init(int width, int height) {
    if (g_cfg.win_w > 0 && g_cfg.win_h > 0) {
        width = g_cfg.win_w;
        height = g_cfg.win_h;
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "[PSX-SDL] SDL_Init failed: %s\n", SDL_GetError());
        return -1;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, g_cfg.filter_linear ? "linear" : "nearest");
    psx_gpu_set_scale(g_cfg.scale);

    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
#ifdef __ANDROID__
    flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    g_is_fullscreen = 1;
#else
    if (g_cfg.fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        g_is_fullscreen = 1;
    }
#endif
    g_win = SDL_CreateWindow(g_cfg.title,
                             SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             width, height, flags);
    if (!g_win) {
        fprintf(stderr, "[PSX-SDL] SDL_CreateWindow failed: %s\n", SDL_GetError());
        return -1;
    }
    g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_ACCELERATED);
    if (!g_ren) g_ren = SDL_CreateRenderer(g_win, -1, SDL_RENDERER_SOFTWARE);
    if (!g_ren) {
        fprintf(stderr, "[PSX-SDL] SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return -1;
    }
    open_controllers();
    g_qpf = SDL_GetPerformanceFrequency();
    g_next_frame = SDL_GetPerformanceCounter();
    g_fps_t0 = g_next_frame;
    printf("[PSX-SDL] Display ready: %dx%d, scale=%dx, fps_cap=%s\n",
           width, height, psx_gpu_get_scale(), g_cfg.fps_cap ? "59.94Hz" : "Uncapped");
    fflush(stdout);
    return 0;
}

#ifdef __ANDROID__
static void update_touch_pad(void) {
    uint16_t pad = 0;
    int scale_btn = 0;
    for (int i = 0; i < MAX_TOUCH; i++) {
        if (!g_touches[i].active) continue;
        float x = g_touches[i].x, y = g_touches[i].y;
        /* Left D-Pad zone */
        if (x < 0.30f && y > 0.45f) {
            float dx = x - 0.14f, dy = y - 0.72f;
            if (dy < -0.05f) pad |= 0x1000u; /* Up */
            if (dx >  0.05f) pad |= 0x2000u; /* Right */
            if (dy >  0.05f) pad |= 0x4000u; /* Down */
            if (dx < -0.05f) pad |= 0x8000u; /* Left */
        }
        /* Right face buttons (Cross/Circle/Square/Triangle diamond) */
        if (x > 0.70f && y > 0.45f) {
            float dx = x - 0.85f, dy = y - 0.72f;
            if (dy >  0.05f) pad |= 0x0040u; /* Cross */
            if (dx >  0.05f) pad |= 0x0020u; /* Circle */
            if (dx < -0.05f) pad |= 0x0080u; /* Square */
            if (dy < -0.05f) pad |= 0x0010u; /* Triangle */
        }
        /* Shoulders + Start/Select + Res scale button */
        if (y < 0.18f) {
            if (x < 0.20f) pad |= 0x0004u; /* L1 */
            else if (x > 0.80f && x < 0.92f) pad |= 0x0008u; /* R1 */
            else if (x >= 0.92f) scale_btn = 1; /* Cycle 1x-4x */
            else if (x >= 0.38f && x <= 0.49f) pad |= 0x0100u; /* Select */
            else if (x >= 0.51f && x <= 0.62f) pad |= 0x0800u; /* Start */
        }
    }
    if (scale_btn && !g_touch_scale_prev) {
        int next = (psx_gpu_get_scale() % 4) + 1;
        g_cfg.scale = next;
        psx_gpu_set_scale(next);
    }
    g_touch_scale_prev = scale_btn;
    g_touch_pad = pad;
}

static void draw_touch_overlay(int cw, int ch) {
    SDL_SetRenderDrawBlendMode(g_ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(g_ren, 255, 255, 255, 55);
    SDL_Rect dpad = { (int)(cw * 0.05f), (int)(ch * 0.54f), (int)(cw * 0.18f), (int)(ch * 0.36f) };
    SDL_Rect face = { (int)(cw * 0.76f), (int)(ch * 0.54f), (int)(cw * 0.18f), (int)(ch * 0.36f) };
    SDL_Rect l1   = { (int)(cw * 0.02f), (int)(ch * 0.02f), (int)(cw * 0.16f), (int)(ch * 0.11f) };
    SDL_Rect r1   = { (int)(cw * 0.80f), (int)(ch * 0.02f), (int)(cw * 0.11f), (int)(ch * 0.11f) };
    SDL_Rect resb = { (int)(cw * 0.92f), (int)(ch * 0.02f), (int)(cw * 0.07f), (int)(ch * 0.11f) };
    SDL_Rect sel  = { (int)(cw * 0.38f), (int)(ch * 0.03f), (int)(cw * 0.10f), (int)(ch * 0.09f) };
    SDL_Rect sta  = { (int)(cw * 0.52f), (int)(ch * 0.03f), (int)(cw * 0.10f), (int)(ch * 0.09f) };
    SDL_RenderDrawRect(g_ren, &dpad);
    SDL_RenderDrawRect(g_ren, &face);
    SDL_RenderDrawRect(g_ren, &l1);
    SDL_RenderDrawRect(g_ren, &r1);
    SDL_RenderDrawRect(g_ren, &resb);
    SDL_RenderDrawRect(g_ren, &sel);
    SDL_RenderDrawRect(g_ren, &sta);
}
#endif

static void pump_events(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) g_quit = 1;
        else if (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            for (int i = 0; i < 2; i++) {
                if (g_pad[i] && !SDL_GameControllerGetAttached(g_pad[i])) {
                    SDL_GameControllerClose(g_pad[i]);
                    g_pad[i] = NULL;
                }
            }
            open_controllers();
        } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
            SDL_Keycode k = ev.key.keysym.sym;
            if (k == SDLK_ESCAPE) g_quit = 1;
            else if (k == SDLK_F1) {
                int next = (psx_gpu_get_scale() % 4) + 1;
                g_cfg.scale = next;
                psx_gpu_set_scale(next);
            } else if (k == SDLK_F2) {
                g_cfg.aspect_mode = (g_cfg.aspect_mode + 1) % 3;
            } else if (k == SDLK_F3) {
                g_cfg.filter_linear = !g_cfg.filter_linear;
                apply_filter_hint();
            } else if (k == SDLK_F11 || (k == SDLK_RETURN && (ev.key.keysym.mod & KMOD_ALT))) {
                g_is_fullscreen = !g_is_fullscreen;
                SDL_SetWindowFullscreen(g_win, g_is_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
            } else if (k == SDLK_F12) {
                psx_gpu_dump_ppm("vram_live.ppm", "screenshot.ppm");
            } else if (k == SDLK_5 || k == SDLK_6) {
                g_coin_edge = 1;
            }
        }
#ifdef __ANDROID__
        else if (ev.type == SDL_FINGERDOWN || ev.type == SDL_FINGERMOTION) {
            int idx = -1;
            for (int i = 0; i < MAX_TOUCH; i++) {
                if (g_touches[i].active && g_touches[i].id == ev.tfinger.fingerId) { idx = i; break; }
            }
            if (idx < 0) {
                for (int i = 0; i < MAX_TOUCH; i++) if (!g_touches[i].active) { idx = i; break; }
            }
            if (idx >= 0) {
                g_touches[idx].id = ev.tfinger.fingerId;
                g_touches[idx].x = ev.tfinger.x;
                g_touches[idx].y = ev.tfinger.y;
                g_touches[idx].active = 1;
            }
            update_touch_pad();
        } else if (ev.type == SDL_FINGERUP) {
            for (int i = 0; i < MAX_TOUCH; i++) {
                if (g_touches[i].active && g_touches[i].id == ev.tfinger.fingerId) {
                    g_touches[i].active = 0;
                }
            }
            update_touch_pad();
        }
#endif
    }
}

static void pace_frame(void) {
    if (!g_cfg.fps_cap || g_qpf == 0) return;
    uint64_t period = (uint64_t)((double)g_qpf / 59.94005994);
    g_next_frame += period;
    uint64_t now = SDL_GetPerformanceCounter();
    if (now > g_next_frame + period * 4) {
        g_next_frame = now;
        return;
    }
    if (now >= g_next_frame) return;
    double rem_ms = (double)(g_next_frame - now) * 1000.0 / (double)g_qpf;
    if (rem_ms > 1.5) SDL_Delay((Uint32)(rem_ms - 1.0));
    while (SDL_GetPerformanceCounter() < g_next_frame) {}
}

void psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh) {
    if (!g_ren || !vram || dw <= 0 || dh <= 0) return;
    pump_events();
    if (g_quit) return;

    const uint32_t *hi_bgra = NULL;
    int hi_w = 0, hi_h = 0, hi_stride = 0, hi_ox = 0, hi_oy = 0;
    int use_hires = psx_gpu_get_hires_display(&hi_bgra, &hi_w, &hi_h, &hi_stride, &hi_ox, &hi_oy);

    int src_w = use_hires ? hi_w : dw;
    int src_h = use_hires ? hi_h : dh;
    if (src_w != g_fb_w || src_h != g_fb_h) {
        free(g_fb32);
        g_fb32 = (uint32_t *)malloc((size_t)src_w * (size_t)src_h * 4u);
        g_fb_w = src_w; g_fb_h = src_h;
    }
    if (!g_fb32) return;

    if (use_hires && hi_bgra) {
        int max_h = 512 * psx_gpu_get_scale();
        for (int y = 0; y < hi_h; y++) {
            int vy = (hi_oy + y) % max_h;
            const uint32_t *srow = hi_bgra + (size_t)vy * (size_t)hi_stride;
            uint32_t *drow = g_fb32 + (size_t)y * (size_t)hi_w;
            if (hi_ox + hi_w <= hi_stride) memcpy(drow, srow + hi_ox, (size_t)hi_w * 4u);
            else for (int x = 0; x < hi_w; x++) drow[x] = srow[(hi_ox + x) % hi_stride];
        }
    } else {
        for (int y = 0; y < dh; y++) {
            int vy = (dy + y) & 511;
            uint32_t *drow = g_fb32 + (size_t)y * (size_t)dw;
            for (int x = 0; x < dw; x++) {
                uint16_t p = vram[vy * 1024 + ((dx + x) & 1023)];
                uint32_t r = (p & 31u) * 255u / 31u;
                uint32_t g = ((p >> 5) & 31u) * 255u / 31u;
                uint32_t b = ((p >> 10) & 31u) * 255u / 31u;
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }

    if (!g_tex || g_tex_w != src_w || g_tex_h != src_h) {
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, src_w, src_h);
        g_tex_w = src_w; g_tex_h = src_h;
    }
    SDL_UpdateTexture(g_tex, NULL, g_fb32, src_w * 4);

    int cw = 0, ch = 0;
    SDL_GetRendererOutputSize(g_ren, &cw, &ch);
    SDL_Rect dst = { 0, 0, cw, ch };
    if (cw > 0 && ch > 0 && g_cfg.aspect_mode != 2) {
        int an = (g_cfg.aspect_mode == 1) ? 16 : 4;
        int ad = (g_cfg.aspect_mode == 1) ? 9  : 3;
        if (cw * ad > ch * an) {
            dst.w = (ch * an) / ad;
            dst.x = (cw - dst.w) / 2;
        } else {
            dst.h = (cw * ad) / an;
            dst.y = (ch - dst.h) / 2;
        }
    }

    SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
    SDL_RenderClear(g_ren);
    SDL_RenderCopy(g_ren, g_tex, NULL, &dst);
#ifdef __ANDROID__
    draw_touch_overlay(cw, ch);
#endif
    SDL_RenderPresent(g_ren);

    pace_frame();

    g_fps_frames++;
    uint64_t now = SDL_GetPerformanceCounter();
    double dt = (double)(now - g_fps_t0) / (double)g_qpf;
    if (dt >= 0.5) {
        g_last_fps = (double)g_fps_frames / dt;
        g_fps_frames = 0;
        g_fps_t0 = now;
        const char *asp = (g_cfg.aspect_mode == 1) ? "16:9" : (g_cfg.aspect_mode == 2 ? "Stretch" : "4:3");
        char title[256];
        snprintf(title, sizeof(title), "%s | %.1f FPS | %dx (%dx%d) | %s",
                 g_cfg.title, g_last_fps, psx_gpu_get_scale(), src_w, src_h, asp);
        SDL_SetWindowTitle(g_win, title);
    }
}

static uint16_t poll_sdl_pad(int slot) {
    SDL_GameController *c = g_pad[slot];
    if (!c) return 0;
    uint16_t pad = 0;
    int lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    int ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_UP)    || ly < -12000) pad |= 0x1000u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || lx >  12000) pad |= 0x2000u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_DOWN)  || ly >  12000) pad |= 0x4000u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_DPAD_LEFT)  || lx < -12000) pad |= 0x8000u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START))         pad |= 0x0800u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))          pad |= 0x0100u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_A))             pad |= 0x0040u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_B))             pad |= 0x0020u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_X))             pad |= 0x0080u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_Y))             pad |= 0x0010u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  pad |= 0x0004u;
    if (SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) pad |= 0x0008u;
    if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT)  > 8000) pad |= 0x0001u;
    if (SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000) pad |= 0x0002u;
    return pad;
}

uint16_t psx_win32_poll_pad1(void) {
    pump_events();
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    uint16_t pad = 0;
    if (k[SDL_SCANCODE_UP]    || k[SDL_SCANCODE_W]) pad |= 0x1000u;
    if (k[SDL_SCANCODE_RIGHT] || k[SDL_SCANCODE_D]) pad |= 0x2000u;
    if (k[SDL_SCANCODE_DOWN]  || k[SDL_SCANCODE_S]) pad |= 0x4000u;
    if (k[SDL_SCANCODE_LEFT]  || k[SDL_SCANCODE_A]) pad |= 0x8000u;
    if (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_1]) pad |= 0x0800u;
    if (k[SDL_SCANCODE_SPACE] || k[SDL_SCANCODE_BACKSPACE]) pad |= 0x0100u;
    if (k[SDL_SCANCODE_Z] || k[SDL_SCANCODE_J]) pad |= 0x0040u;
    if (k[SDL_SCANCODE_X] || k[SDL_SCANCODE_K]) pad |= 0x0020u;
    if (k[SDL_SCANCODE_C] || k[SDL_SCANCODE_L]) pad |= 0x0080u;
    if (k[SDL_SCANCODE_V] || k[SDL_SCANCODE_I]) pad |= 0x0010u;
    if (k[SDL_SCANCODE_Q]) pad |= 0x0004u;
    if (k[SDL_SCANCODE_E]) pad |= 0x0008u;
    if (k[SDL_SCANCODE_2]) pad |= 0x0002u;
    pad |= poll_sdl_pad(0);
#ifdef __ANDROID__
    pad |= g_touch_pad;
#endif
    return pad;
}

uint16_t psx_win32_poll_pad2(void) {
    return poll_sdl_pad(1);
}

int psx_win32_poll_arcade_coin(void) {
    int e = g_coin_edge;
    g_coin_edge = 0;
    return e;
}

int psx_win32_should_quit(void) {
    return g_quit;
}
#endif /* PSX_USE_SDL */
