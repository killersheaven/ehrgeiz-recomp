#include "psx_win32.h"
#include "psx_gpu.h"
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static HWND g_hwnd = NULL;
static HDC  g_hdc  = NULL;
static int  g_quit = 0;
static uint32_t *g_fb32 = NULL;
static int g_fb_w = 0, g_fb_h = 0;

static LARGE_INTEGER g_qpf, g_next_frame, g_fps_t0;
static HANDLE g_hi_timer = NULL;
static int g_fps_frames = 0;
static double g_last_fps = 0.0;

static int g_f1_prev = 0, g_f2_prev = 0, g_f3_prev = 0, g_f11_prev = 0, g_f12_prev = 0;
static int g_is_fullscreen = 0;
static WINDOWPLACEMENT g_prev_wp = { sizeof(WINDOWPLACEMENT) };

static PsxDisplayCfg g_cfg = {
    2, 960, 720, 0, 0, 1, 1, 1,
    "Killers' Heaven PS1 Static Recomp"
};

/* Dynamic XInput (no extra link lib needed) */
typedef struct {
    WORD  wButtons;
    BYTE  bLeftTrigger;
    BYTE  bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} KH_XINPUT_GAMEPAD;

typedef struct {
    DWORD dwPacketNumber;
    KH_XINPUT_GAMEPAD Gamepad;
} KH_XINPUT_STATE;

typedef DWORD (WINAPI *PFN_XInputGetState)(DWORD, KH_XINPUT_STATE *);
static PFN_XInputGetState g_xinput_get_state = NULL;
static int g_xinput_tried = 0;

/* Opt out of Windows 11 EcoQoS / background power throttling so 60 FPS stays rock-solid */
typedef struct {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} KH_POWER_THROTTLING_STATE;
typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, int, LPVOID, DWORD);

static void disable_power_throttling(void) {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) return;
    PFN_SetProcessInformation pSet = (PFN_SetProcessInformation)GetProcAddress(k32, "SetProcessInformation");
    if (!pSet) return;
    KH_POWER_THROTTLING_STATE st;
    st.Version = 1;
    st.ControlMask = 1; /* PROCESS_POWER_THROTTLING_EXECUTION_SPEED */
    st.StateMask = 0;
    pSet(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof(st));
}

void psx_win32_configure(const PsxDisplayCfg *cfg) {
    if (!cfg) return;
    g_cfg = *cfg;
    if (g_cfg.scale < 1) g_cfg.scale = 1;
    if (g_cfg.scale > 4) g_cfg.scale = 4;
    if (!g_cfg.title || !g_cfg.title[0]) g_cfg.title = "Killers' Heaven PS1 Static Recomp";
    psx_gpu_set_scale(g_cfg.scale);
}

static uint16_t poll_xinput_slot(DWORD slot) {
    if (!g_xinput_tried) {
        g_xinput_tried = 1;
        const char *dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
        for (int i = 0; i < 3 && !g_xinput_get_state; i++) {
            HMODULE h = LoadLibraryA(dlls[i]);
            if (h) g_xinput_get_state = (PFN_XInputGetState)GetProcAddress(h, "XInputGetState");
        }
    }
    if (!g_xinput_get_state) return 0;
    KH_XINPUT_STATE st;
    if (g_xinput_get_state(slot, &st) != 0) return 0;
    uint16_t pad = 0;
    WORD b = st.Gamepad.wButtons;
    if ((b & 0x0001) || st.Gamepad.sThumbLY >  12000) pad |= 0x1000u; /* Up */
    if ((b & 0x0008) || st.Gamepad.sThumbLX >  12000) pad |= 0x2000u; /* Right */
    if ((b & 0x0002) || st.Gamepad.sThumbLY < -12000) pad |= 0x4000u; /* Down */
    if ((b & 0x0004) || st.Gamepad.sThumbLX < -12000) pad |= 0x8000u; /* Left */
    if (b & 0x0010) pad |= 0x0800u; /* Start */
    if (b & 0x0020) pad |= 0x0100u; /* Select (Back) */
    if (b & 0x1000) pad |= 0x0040u; /* A -> Cross */
    if (b & 0x2000) pad |= 0x0020u; /* B -> Circle */
    if (b & 0x4000) pad |= 0x0080u; /* X -> Square */
    if (b & 0x8000) pad |= 0x0010u; /* Y -> Triangle */
    if (b & 0x0100) pad |= 0x0004u; /* LB -> L1 */
    if (b & 0x0200) pad |= 0x0008u; /* RB -> R1 */
    if (st.Gamepad.bLeftTrigger  > 64) pad |= 0x0001u; /* LT -> L2 */
    if (st.Gamepad.bRightTrigger > 64) pad |= 0x0002u; /* RT -> R2 */
    return pad;
}

static void toggle_fullscreen(void) {
    if (!g_hwnd) return;
    DWORD style = (DWORD)GetWindowLongPtrA(g_hwnd, GWL_STYLE);
    if (!g_is_fullscreen) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetWindowPlacement(g_hwnd, &g_prev_wp) &&
            GetMonitorInfoA(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLongPtrA(g_hwnd, GWL_STYLE, style & ~(DWORD)WS_OVERLAPPEDWINDOW);
            SetWindowPos(g_hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_is_fullscreen = 1;
        }
    } else {
        SetWindowLongPtrA(g_hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &g_prev_wp);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_is_fullscreen = 0;
    }
}

static void update_title(int rw, int rh) {
    if (!g_hwnd) return;
    const char *asp = (g_cfg.aspect_mode == 1) ? "16:9" : (g_cfg.aspect_mode == 2 ? "Stretch" : "4:3");
    const char *flt = g_cfg.filter_linear ? "Linear" : "Nearest";
    char buf[256];
    if (g_cfg.show_fps) {
        snprintf(buf, sizeof(buf), "%s | %.1f FPS | %dx (%dx%d) | %s | %s",
                 g_cfg.title, g_last_fps, psx_gpu_get_scale(), rw, rh, asp, flt);
    } else {
        snprintf(buf, sizeof(buf), "%s | %dx (%dx%d) | %s | %s",
                 g_cfg.title, psx_gpu_get_scale(), rw, rh, asp, flt);
    }
    SetWindowTextA(g_hwnd, buf);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_quit = 1;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

int psx_win32_init(int width, int height) {
    if (g_cfg.win_w > 0 && g_cfg.win_h > 0) {
        width = g_cfg.win_w;
        height = g_cfg.win_h;
    }
    timeBeginPeriod(1);
    disable_power_throttling();
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_next_frame);
    g_fps_t0 = g_next_frame;
    g_hi_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_hi_timer) g_hi_timer = CreateWaitableTimerW(NULL, FALSE, NULL);

    psx_gpu_set_scale(g_cfg.scale);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "KHPsxRecompWnd";
    RegisterClassA(&wc);

    RECT rc = { 0, 0, width, height };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowA(
        "KHPsxRecompWnd",
        g_cfg.title,
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, wc.hInstance, NULL
    );
    if (!g_hwnd) return -1;
    g_hdc = GetDC(g_hwnd);
    if (g_cfg.fullscreen) toggle_fullscreen();
    printf("[PSX-Win32] Display ready: %dx%d, scale=%dx, fps_cap=%s (F1=Scale F2=Aspect F3=Filter F11=Fullscreen F12=Shot)\n",
           width, height, psx_gpu_get_scale(), g_cfg.fps_cap ? "59.94Hz" : "Uncapped");
    fflush(stdout);
    return 0;
}

static void pump_messages(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) g_quit = 1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

static void pace_frame(void) {
    if (!g_cfg.fps_cap) return;
    /* Exact NTSC 59.94006 Hz frame period */
    int64_t period_ticks = (int64_t)((double)g_qpf.QuadPart / 59.94005994);
    g_next_frame.QuadPart += period_ticks;

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t rem = g_next_frame.QuadPart - now.QuadPart;
    if (rem < -period_ticks * 4) {
        /* Fell behind by >4 frames; re-anchor to avoid fast-forward burst */
        g_next_frame = now;
        return;
    }
    if (rem <= 0) return;

    double rem_ms = (double)rem * 1000.0 / (double)g_qpf.QuadPart;
    if (rem_ms > 1.2 && g_hi_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)((rem_ms - 1.0) * 10000.0); /* 100ns units */
        SetWaitableTimer(g_hi_timer, &due, 0, NULL, NULL, FALSE);
        WaitForSingleObject(g_hi_timer, 20);
    }
    do {
        QueryPerformanceCounter(&now);
    } while (now.QuadPart < g_next_frame.QuadPart);
}

void psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh) {
    if (!g_hwnd || !vram || dw <= 0 || dh <= 0) return;
    pump_messages();
    if (g_quit) return;

    const uint32_t *hi_bgra = NULL;
    int hi_w = 0, hi_h = 0, hi_stride = 0, hi_ox = 0, hi_oy = 0;
    int use_hires = psx_gpu_get_hires_display(&hi_bgra, &hi_w, &hi_h, &hi_stride, &hi_ox, &hi_oy);

    const uint32_t *src_bits = NULL;
    int src_w = dw, src_h = dh;

    if (use_hires && hi_bgra && hi_w > 0 && hi_h > 0) {
        if (hi_w != g_fb_w || hi_h != g_fb_h) {
            free(g_fb32);
            g_fb32 = (uint32_t *)malloc((size_t)hi_w * (size_t)hi_h * 4u);
            g_fb_w = hi_w; g_fb_h = hi_h;
        }
        if (g_fb32) {
            int max_h = 512 * psx_gpu_get_scale();
            for (int y = 0; y < hi_h; y++) {
                int vy = (hi_oy + y) % max_h;
                const uint32_t *srow = hi_bgra + (size_t)vy * (size_t)hi_stride;
                uint32_t *drow = g_fb32 + (size_t)y * (size_t)hi_w;
                if (hi_ox + hi_w <= hi_stride) {
                    memcpy(drow, srow + hi_ox, (size_t)hi_w * 4u);
                } else {
                    for (int x = 0; x < hi_w; x++) drow[x] = srow[(hi_ox + x) % hi_stride];
                }
            }
            src_bits = g_fb32;
            src_w = hi_w;
            src_h = hi_h;
        }
    }

    if (!src_bits) {
        if (dw != g_fb_w || dh != g_fb_h) {
            free(g_fb32);
            g_fb32 = (uint32_t *)malloc((size_t)dw * (size_t)dh * 4u);
            g_fb_w = dw; g_fb_h = dh;
        }
        if (!g_fb32) return;
        for (int y = 0; y < dh; y++) {
            int vy = (dy + y) & 511;
            uint32_t *dst = g_fb32 + y * dw;
            for (int x = 0; x < dw; x++) {
                uint16_t p = vram[vy * 1024 + ((dx + x) & 1023)];
                uint32_t r = (p & 31u) * 255u / 31u;
                uint32_t g = ((p >> 5) & 31u) * 255u / 31u;
                uint32_t b = ((p >> 10) & 31u) * 255u / 31u;
                dst[x] = (r << 16) | (g << 8) | b;
            }
        }
        src_bits = g_fb32;
        src_w = dw;
        src_h = dh;
    }

    RECT client;
    GetClientRect(g_hwnd, &client);
    int cw = client.right - client.left;
    int ch = client.bottom - client.top;

    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = src_w;
    bmi.bmiHeader.biHeight      = -src_h;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    int dst_x = 0, dst_y = 0, dst_w = cw, dst_h = ch;
    if (cw > 0 && ch > 0 && g_cfg.aspect_mode != 2) {
        int an = (g_cfg.aspect_mode == 1) ? 16 : 4;
        int ad = (g_cfg.aspect_mode == 1) ? 9  : 3;
        if (cw * ad > ch * an) {
            dst_w = (ch * an) / ad;
            dst_x = (cw - dst_w) / 2;
        } else {
            dst_h = (cw * ad) / an;
            dst_y = (ch - dst_h) / 2;
        }
        if (dst_x > 0) {
            RECT rL = { 0, 0, dst_x, ch };
            RECT rR = { dst_x + dst_w, 0, cw, ch };
            FillRect(g_hdc, &rL, (HBRUSH)GetStockObject(BLACK_BRUSH));
            FillRect(g_hdc, &rR, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        if (dst_y > 0) {
            RECT rT = { 0, 0, cw, dst_y };
            RECT rB = { 0, dst_y + dst_h, cw, ch };
            FillRect(g_hdc, &rT, (HBRUSH)GetStockObject(BLACK_BRUSH));
            FillRect(g_hdc, &rB, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
    }

    SetStretchBltMode(g_hdc, g_cfg.filter_linear ? HALFTONE : COLORONCOLOR);
    StretchDIBits(g_hdc, dst_x, dst_y, dst_w, dst_h, 0, 0, src_w, src_h, src_bits, &bmi, DIB_RGB_COLORS, SRCCOPY);

    pace_frame();

    g_fps_frames++;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double dt = (double)(now.QuadPart - g_fps_t0.QuadPart) / (double)g_qpf.QuadPart;
    if (dt >= 0.5) {
        g_last_fps = (double)g_fps_frames / dt;
        g_fps_frames = 0;
        g_fps_t0 = now;
        update_title(src_w, src_h);
    }
}

uint16_t psx_win32_poll_pad1(void) {
    pump_messages();
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
        g_quit = 1;
        return 0;
    }

    /* Hotkeys: F1 scale 1x-4x, F2 aspect, F3 filter, F11/Alt+Enter fullscreen, F12 screenshot */
    int f1  = (GetAsyncKeyState(VK_F1)  & 0x8000) != 0;
    int f2  = (GetAsyncKeyState(VK_F2)  & 0x8000) != 0;
    int f3  = (GetAsyncKeyState(VK_F3)  & 0x8000) != 0;
    int f11 = ((GetAsyncKeyState(VK_F11) & 0x8000) != 0) ||
              (((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) && ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0));
    int f12 = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;

    if (f1 && !g_f1_prev) {
        int next = (psx_gpu_get_scale() % 4) + 1;
        g_cfg.scale = next;
        psx_gpu_set_scale(next);
    }
    if (f2 && !g_f2_prev) {
        g_cfg.aspect_mode = (g_cfg.aspect_mode + 1) % 3;
    }
    if (f3 && !g_f3_prev) {
        g_cfg.filter_linear = !g_cfg.filter_linear;
    }
    if (f11 && !g_f11_prev) {
        toggle_fullscreen();
    }
    if (f12 && !g_f12_prev) {
        psx_gpu_dump_ppm("vram_live.ppm", "screenshot.ppm");
    }
    g_f1_prev = f1; g_f2_prev = f2; g_f3_prev = f3; g_f11_prev = f11; g_f12_prev = f12;

    uint16_t pad = 0;
    if ((GetAsyncKeyState(VK_UP)    & 0x8000) || (GetAsyncKeyState('W') & 0x8000)) pad |= 0x1000u;
    if ((GetAsyncKeyState(VK_RIGHT) & 0x8000) || (GetAsyncKeyState('D') & 0x8000)) pad |= 0x2000u;
    if ((GetAsyncKeyState(VK_DOWN)  & 0x8000) || (GetAsyncKeyState('S') & 0x8000)) pad |= 0x4000u;
    if ((GetAsyncKeyState(VK_LEFT)  & 0x8000) || (GetAsyncKeyState('A') & 0x8000)) pad |= 0x8000u;
    if ((GetAsyncKeyState(VK_RETURN) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) pad |= 0x0800u;
    if ((GetAsyncKeyState(VK_SPACE) & 0x8000) || (GetAsyncKeyState(VK_BACK) & 0x8000)) pad |= 0x0100u;
    if ((GetAsyncKeyState('Z') & 0x8000) || (GetAsyncKeyState('J') & 0x8000)) pad |= 0x0040u;
    if ((GetAsyncKeyState('X') & 0x8000) || (GetAsyncKeyState('K') & 0x8000)) pad |= 0x0020u;
    if ((GetAsyncKeyState('C') & 0x8000) || (GetAsyncKeyState('L') & 0x8000)) pad |= 0x0080u;
    if ((GetAsyncKeyState('V') & 0x8000) || (GetAsyncKeyState('I') & 0x8000)) pad |= 0x0010u;
    if (GetAsyncKeyState('Q') & 0x8000) pad |= 0x0004u;
    if (GetAsyncKeyState('E') & 0x8000) pad |= 0x0008u;
    if (GetAsyncKeyState('1') & 0x8000) pad |= 0x0800u;
    if (GetAsyncKeyState('2') & 0x8000) pad |= 0x0002u;
    pad |= poll_xinput_slot(0);
    return pad;
}

uint16_t psx_win32_poll_pad2(void) {
    return poll_xinput_slot(1);
}

int psx_win32_poll_arcade_coin(void) {
    static int prev_coin = 0;
    int now = ((GetAsyncKeyState('5') & 0x8000) || (GetAsyncKeyState('6') & 0x8000)) ? 1 : 0;
    int edge = (now && !prev_coin) ? 1 : 0;
    prev_coin = now;
    return edge;
}

int psx_win32_should_quit(void) {
    return g_quit;
}
