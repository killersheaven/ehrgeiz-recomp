#include "psx_win32.h"
#include "psx_gpu.h"
#include "splash_kit.h"
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static HWND g_hwnd = NULL;
static HDC  g_hdc  = NULL;
static int  g_quit = 0;
static uint32_t *g_fb32 = NULL;
static int g_fb_w = 0, g_fb_h = 0;

static LARGE_INTEGER g_qpf, g_vblank_epoch, g_fps_t0;
static HANDLE g_hi_timer = NULL;
static int g_fps_frames = 0;
static double g_last_fps = 0.0;

static int g_f1_prev = 0, g_f2_prev = 0, g_f3_prev = 0, g_f11_prev = 0, g_f12_prev = 0;
static int g_is_fullscreen = 0;
static WINDOWPLACEMENT g_prev_wp = { sizeof(WINDOWPLACEMENT) };

/* Dynamic OpenGL 1.1 presenter (zero CMake link changes; GDI COLORONCOLOR fallback) */
typedef unsigned int   KH_GLenum;
typedef int            KH_GLint;
typedef unsigned int   KH_GLuint;
typedef int            KH_GLsizei;
typedef float          KH_GLfloat;
typedef float          KH_GLclampf;
typedef unsigned int   KH_GLbitfield;

#define KH_GL_COLOR_BUFFER_BIT 0x00004000u
#define KH_GL_TEXTURE_2D       0x0DE1u
#define KH_GL_BLEND            0x0BE2u
#define KH_GL_DEPTH_TEST       0x0B71u
#define KH_GL_CULL_FACE        0x0B44u
#define KH_GL_LIGHTING         0x0B50u
#define KH_GL_PROJECTION       0x1701u
#define KH_GL_MODELVIEW        0x1700u
#define KH_GL_TEXTURE_MIN_FLT  0x2801u
#define KH_GL_TEXTURE_MAG_FLT  0x2800u
#define KH_GL_TEXTURE_WRAP_S   0x2802u
#define KH_GL_TEXTURE_WRAP_T   0x2803u
#define KH_GL_NEAREST          0x2600
#define KH_GL_LINEAR           0x2601
#define KH_GL_CLAMP_TO_EDGE    0x812F
#define KH_GL_UNPACK_ALIGNMENT 0x0CF5u
#define KH_GL_RGBA             0x1908
#define KH_GL_BGRA_EXT         0x80E1u
#define KH_GL_UNSIGNED_BYTE    0x1401u
#define KH_GL_QUADS            0x0007u

typedef struct {
    HMODULE dll;
    HGLRC   ctx;
    KH_GLuint tex;
    int     tex_w;
    int     tex_h;
    int     ready;
    int     atexit_set;
    HGLRC (WINAPI *wglCreateContext)(HDC);
    BOOL  (WINAPI *wglDeleteContext)(HGLRC);
    BOOL  (WINAPI *wglMakeCurrent)(HDC, HGLRC);
    PROC  (WINAPI *wglGetProcAddress)(LPCSTR);
    BOOL  (WINAPI *wglSwapIntervalEXT)(int);
    void  (APIENTRY *glViewport)(KH_GLint, KH_GLint, KH_GLsizei, KH_GLsizei);
    void  (APIENTRY *glClearColor)(KH_GLclampf, KH_GLclampf, KH_GLclampf, KH_GLclampf);
    void  (APIENTRY *glClear)(KH_GLbitfield);
    void  (APIENTRY *glMatrixMode)(KH_GLenum);
    void  (APIENTRY *glLoadIdentity)(void);
    void  (APIENTRY *glOrtho)(double, double, double, double, double, double);
    void  (APIENTRY *glEnable)(KH_GLenum);
    void  (APIENTRY *glDisable)(KH_GLenum);
    void  (APIENTRY *glGenTextures)(KH_GLsizei, KH_GLuint *);
    void  (APIENTRY *glDeleteTextures)(KH_GLsizei, const KH_GLuint *);
    void  (APIENTRY *glBindTexture)(KH_GLenum, KH_GLuint);
    void  (APIENTRY *glTexParameteri)(KH_GLenum, KH_GLenum, KH_GLint);
    void  (APIENTRY *glPixelStorei)(KH_GLenum, KH_GLint);
    void  (APIENTRY *glTexImage2D)(KH_GLenum, KH_GLint, KH_GLint, KH_GLsizei, KH_GLsizei, KH_GLint, KH_GLenum, KH_GLenum, const void *);
    void  (APIENTRY *glTexSubImage2D)(KH_GLenum, KH_GLint, KH_GLint, KH_GLint, KH_GLsizei, KH_GLsizei, KH_GLenum, KH_GLenum, const void *);
    void  (APIENTRY *glBegin)(KH_GLenum);
    void  (APIENTRY *glEnd)(void);
    void  (APIENTRY *glTexCoord2f)(KH_GLfloat, KH_GLfloat);
    void  (APIENTRY *glVertex2f)(KH_GLfloat, KH_GLfloat);
    void  (APIENTRY *glColor4f)(KH_GLfloat, KH_GLfloat, KH_GLfloat, KH_GLfloat);
} KhGlState;

static KhGlState g_gl;

static int next_pow2(int v) {
    int p = 1;
    while (p < v && p < 16384) p <<= 1;
    return p;
}

static void gl_cleanup(void) {
    if (g_gl.ready && g_gl.wglMakeCurrent && g_gl.ctx && g_hdc) {
        g_gl.wglMakeCurrent(g_hdc, g_gl.ctx);
        if (g_gl.tex && g_gl.glDeleteTextures) {
            g_gl.glDeleteTextures(1, &g_gl.tex);
            g_gl.tex = 0;
        }
        g_gl.wglMakeCurrent(NULL, NULL);
    }
    if (g_gl.ctx && g_gl.wglDeleteContext) {
        g_gl.wglDeleteContext(g_gl.ctx);
        g_gl.ctx = NULL;
    }
    if (g_gl.dll) {
        FreeLibrary(g_gl.dll);
        g_gl.dll = NULL;
    }
    g_gl.tex_w = 0;
    g_gl.tex_h = 0;
    g_gl.ready = 0;
}

static int gl_load_sym(void *dst_fn, const char *name) {
    FARPROC p = GetProcAddress(g_gl.dll, name);
    if (!p) return 0;
    memcpy(dst_fn, &p, sizeof(p));
    return 1;
}

static int gl_init(void) {
    if (!g_hdc) return 0;
    g_gl.dll = LoadLibraryA("opengl32.dll");
    if (!g_gl.dll) return 0;

    int ok = 1;
    ok = ok && gl_load_sym(&g_gl.wglCreateContext, "wglCreateContext");
    ok = ok && gl_load_sym(&g_gl.wglDeleteContext, "wglDeleteContext");
    ok = ok && gl_load_sym(&g_gl.wglMakeCurrent, "wglMakeCurrent");
    ok = ok && gl_load_sym(&g_gl.wglGetProcAddress, "wglGetProcAddress");
    ok = ok && gl_load_sym(&g_gl.glViewport, "glViewport");
    ok = ok && gl_load_sym(&g_gl.glClearColor, "glClearColor");
    ok = ok && gl_load_sym(&g_gl.glClear, "glClear");
    ok = ok && gl_load_sym(&g_gl.glMatrixMode, "glMatrixMode");
    ok = ok && gl_load_sym(&g_gl.glLoadIdentity, "glLoadIdentity");
    ok = ok && gl_load_sym(&g_gl.glOrtho, "glOrtho");
    ok = ok && gl_load_sym(&g_gl.glEnable, "glEnable");
    ok = ok && gl_load_sym(&g_gl.glDisable, "glDisable");
    ok = ok && gl_load_sym(&g_gl.glGenTextures, "glGenTextures");
    ok = ok && gl_load_sym(&g_gl.glDeleteTextures, "glDeleteTextures");
    ok = ok && gl_load_sym(&g_gl.glBindTexture, "glBindTexture");
    ok = ok && gl_load_sym(&g_gl.glTexParameteri, "glTexParameteri");
    ok = ok && gl_load_sym(&g_gl.glPixelStorei, "glPixelStorei");
    ok = ok && gl_load_sym(&g_gl.glTexImage2D, "glTexImage2D");
    ok = ok && gl_load_sym(&g_gl.glTexSubImage2D, "glTexSubImage2D");
    ok = ok && gl_load_sym(&g_gl.glBegin, "glBegin");
    ok = ok && gl_load_sym(&g_gl.glEnd, "glEnd");
    ok = ok && gl_load_sym(&g_gl.glTexCoord2f, "glTexCoord2f");
    ok = ok && gl_load_sym(&g_gl.glVertex2f, "glVertex2f");
    ok = ok && gl_load_sym(&g_gl.glColor4f, "glColor4f");
    if (!ok) {
        gl_cleanup();
        return 0;
    }

    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(g_hdc, &pfd);
    if (!pf || !SetPixelFormat(g_hdc, pf, &pfd)) {
        gl_cleanup();
        return 0;
    }

    g_gl.ctx = g_gl.wglCreateContext(g_hdc);
    if (!g_gl.ctx || !g_gl.wglMakeCurrent(g_hdc, g_gl.ctx)) {
        gl_cleanup();
        return 0;
    }

    PROC si = g_gl.wglGetProcAddress("wglSwapIntervalEXT");
    if (si && si != (PROC)1 && si != (PROC)2 && si != (PROC)3 && si != (PROC)-1) {
        memcpy(&g_gl.wglSwapIntervalEXT, &si, sizeof(si));
        g_gl.wglSwapIntervalEXT(0); /* Keep pace_frame() 59.94 Hz authoritative */
    }

    g_gl.glDisable(KH_GL_DEPTH_TEST);
    g_gl.glDisable(KH_GL_BLEND);
    g_gl.glDisable(KH_GL_CULL_FACE);
    g_gl.glDisable(KH_GL_LIGHTING);
    g_gl.glEnable(KH_GL_TEXTURE_2D);
    g_gl.glPixelStorei(KH_GL_UNPACK_ALIGNMENT, 4);

    g_gl.glGenTextures(1, &g_gl.tex);
    if (!g_gl.tex) {
        gl_cleanup();
        return 0;
    }
    g_gl.glBindTexture(KH_GL_TEXTURE_2D, g_gl.tex);
    g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_S, KH_GL_CLAMP_TO_EDGE);
    g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_T, KH_GL_CLAMP_TO_EDGE);

    g_gl.ready = 1;
    if (!g_gl.atexit_set) {
        atexit(gl_cleanup);
        g_gl.atexit_set = 1;
    }
    return 1;
}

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
    const char *flt = (g_gl.ready && g_cfg.filter_linear) ? "Linear" : "Nearest";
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
        if (msg == WM_DESTROY) gl_cleanup();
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
    QueryPerformanceCounter(&g_vblank_epoch);
    g_fps_t0 = g_vblank_epoch;
    g_hi_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_hi_timer) g_hi_timer = CreateWaitableTimerW(NULL, FALSE, NULL);

    psx_gpu_set_scale(g_cfg.scale);

    WNDCLASSA wc = {0};
    wc.style         = CS_OWNDC;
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
    if (!gl_init()) {
        /* Never fall back to CPU HALFTONE smoothing */
        g_cfg.filter_linear = 0;
    }
    if (g_cfg.fullscreen) toggle_fullscreen();
    printf("[PSX-Win32] Display ready: %dx%d, scale=%dx, backend=%s, fps_cap=%s (F1=Scale F2=Aspect F3=Filter F11=Fullscreen F12=Shot)\n",
           width, height, psx_gpu_get_scale(), g_gl.ready ? "OpenGL" : "GDI",
           g_cfg.fps_cap ? "59.94Hz" : "Uncapped");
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

void psx_win32_show_splash(const uint8_t *png16, size_t n16,
                           const uint8_t *png4,  size_t n4) {
    if (!g_hwnd || !png16 || !n16 || !png4 || !n4) return;
    int w16 = 0, h16 = 0, w4 = 0, h4 = 0;
    uint32_t *pic16 = kh_png_read(png16, n16, &w16, &h16);
    uint32_t *pic4  = kh_png_read(png4,  n4,  &w4,  &h4);
    if (!pic16 || !pic4 || w16 <= 0 || h16 <= 0 || w4 <= 0 || h4 <= 0) {
        free(pic16);
        free(pic4);
        return;
    }

    KH_GLuint tex16 = 0, tex4 = 0;
    int tw16 = 0, th16 = 0, tw4 = 0, th4 = 0;
    if (g_gl.ready) {
        g_gl.wglMakeCurrent(g_hdc, g_gl.ctx);
        g_gl.glPixelStorei(KH_GL_UNPACK_ALIGNMENT, 4);
        tw16 = next_pow2(w16); th16 = next_pow2(h16);
        tw4  = next_pow2(w4);  th4  = next_pow2(h4);

        g_gl.glGenTextures(1, &tex16);
        g_gl.glBindTexture(KH_GL_TEXTURE_2D, tex16);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_S, KH_GL_CLAMP_TO_EDGE);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_T, KH_GL_CLAMP_TO_EDGE);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MIN_FLT, KH_GL_LINEAR);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MAG_FLT, KH_GL_LINEAR);
        g_gl.glTexImage2D(KH_GL_TEXTURE_2D, 0, KH_GL_RGBA, tw16, th16, 0,
                          KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, NULL);
        g_gl.glTexSubImage2D(KH_GL_TEXTURE_2D, 0, 0, 0, w16, h16,
                             KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, pic16);

        g_gl.glGenTextures(1, &tex4);
        g_gl.glBindTexture(KH_GL_TEXTURE_2D, tex4);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_S, KH_GL_CLAMP_TO_EDGE);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_WRAP_T, KH_GL_CLAMP_TO_EDGE);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MIN_FLT, KH_GL_LINEAR);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MAG_FLT, KH_GL_LINEAR);
        g_gl.glTexImage2D(KH_GL_TEXTURE_2D, 0, KH_GL_RGBA, tw4, th4, 0,
                          KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, NULL);
        g_gl.glTexSubImage2D(KH_GL_TEXTURE_2D, 0, 0, 0, w4, h4,
                             KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, pic4);
    }

    uint32_t *gdi_buf = NULL;
    size_t gdi_cap = 0;
    LARGE_INTEGER t0, now;
    QueryPerformanceCounter(&t0);

    for (;;) {
        pump_messages();
        if (g_quit) break;
        QueryPerformanceCounter(&now);
        int ms = (int)((now.QuadPart - t0.QuadPart) * 1000LL / (g_qpf.QuadPart > 0 ? g_qpf.QuadPart : 1LL));
        int level = kh_splash_level(ms);
        if (level < 0) break;

        RECT client;
        GetClientRect(g_hwnd, &client);
        int cw = client.right - client.left;
        int ch = client.bottom - client.top;
        if (cw > 0 && ch > 0) {
            int is16 = kh_splash_pick(cw, ch);
            int pw = is16 ? w16 : w4;
            int ph = is16 ? h16 : h4;
            int r[4];
            kh_splash_place(pw, ph, cw, ch, r);
            uint32_t edge = kh_splash_fade(KH_SPLASH_EDGE, level);
            float er = (float)((edge >> 16) & 255u) / 255.0f;
            float eg = (float)((edge >>  8) & 255u) / 255.0f;
            float eb = (float)( edge        & 255u) / 255.0f;

            if (g_gl.ready && tex16 && tex4) {
                float fl = (float)(level > 256 ? 256 : level) / 256.0f;
                KH_GLuint tex = is16 ? tex16 : tex4;
                int tw = is16 ? tw16 : tw4;
                int th = is16 ? th16 : th4;
                g_gl.wglMakeCurrent(g_hdc, g_gl.ctx);
                g_gl.glViewport(0, 0, cw, ch);
                g_gl.glClearColor(er, eg, eb, 1.0f);
                g_gl.glClear(KH_GL_COLOR_BUFFER_BIT);
                g_gl.glMatrixMode(KH_GL_PROJECTION);
                g_gl.glLoadIdentity();
                g_gl.glOrtho(0.0, (double)cw, (double)ch, 0.0, -1.0, 1.0);
                g_gl.glMatrixMode(KH_GL_MODELVIEW);
                g_gl.glLoadIdentity();
                g_gl.glBindTexture(KH_GL_TEXTURE_2D, tex);
                KH_GLfloat u1 = (KH_GLfloat)pw / (KH_GLfloat)tw;
                KH_GLfloat v1 = (KH_GLfloat)ph / (KH_GLfloat)th;
                g_gl.glColor4f(fl, fl, fl, 1.0f);
                g_gl.glBegin(KH_GL_QUADS);
                g_gl.glTexCoord2f(0.0f, 0.0f); g_gl.glVertex2f((KH_GLfloat)r[0], (KH_GLfloat)r[1]);
                g_gl.glTexCoord2f(u1,   0.0f); g_gl.glVertex2f((KH_GLfloat)(r[0] + r[2]), (KH_GLfloat)r[1]);
                g_gl.glTexCoord2f(u1,   v1);   g_gl.glVertex2f((KH_GLfloat)(r[0] + r[2]), (KH_GLfloat)(r[1] + r[3]));
                g_gl.glTexCoord2f(0.0f, v1);   g_gl.glVertex2f((KH_GLfloat)r[0], (KH_GLfloat)(r[1] + r[3]));
                g_gl.glEnd();
                SwapBuffers(g_hdc);
            } else {
                const uint32_t *src = is16 ? pic16 : pic4;
                size_t cnt = (size_t)pw * (size_t)ph;
                if (cnt > gdi_cap) {
                    free(gdi_buf);
                    gdi_buf = (uint32_t *)malloc(cnt * 4u);
                    gdi_cap = gdi_buf ? cnt : 0;
                }
                HBRUSH br = CreateSolidBrush(RGB((edge >> 16) & 255u, (edge >> 8) & 255u, edge & 255u));
                if (r[0] > 0) {
                    RECT rL = { 0, 0, r[0], ch };
                    RECT rR = { r[0] + r[2], 0, cw, ch };
                    FillRect(g_hdc, &rL, br);
                    FillRect(g_hdc, &rR, br);
                }
                if (r[1] + r[3] < ch) {
                    RECT rB = { 0, r[1] + r[3], cw, ch };
                    FillRect(g_hdc, &rB, br);
                }
                DeleteObject(br);
                if (gdi_buf) {
                    const uint32_t *draw = src;
                    if (level < 256) {
                        for (size_t i = 0; i < cnt; i++) gdi_buf[i] = kh_splash_fade(src[i], level);
                        draw = gdi_buf;
                    }
                    BITMAPINFO bmi = {0};
                    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth       = pw;
                    bmi.bmiHeader.biHeight      = -ph;
                    bmi.bmiHeader.biPlanes      = 1;
                    bmi.bmiHeader.biBitCount    = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    SetStretchBltMode(g_hdc, COLORONCOLOR);
                    StretchDIBits(g_hdc, r[0], r[1], r[2], r[3], 0, 0, pw, ph, draw, &bmi, DIB_RGB_COLORS, SRCCOPY);
                }
            }
        }
        Sleep(8);
    }

    if (g_gl.ready) {
        g_gl.wglMakeCurrent(g_hdc, g_gl.ctx);
        if (tex16) g_gl.glDeleteTextures(1, &tex16);
        if (tex4)  g_gl.glDeleteTextures(1, &tex4);
    }
    free(gdi_buf);
    free(pic16);
    free(pic4);
    psx_win32_reset_vblank_clock();
}

int psx_win32_is_fps_capped(void) {
    return g_cfg.fps_cap ? 1 : 0;
}

void psx_win32_reset_vblank_clock(void) {
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_vblank_epoch);
    g_fps_t0 = g_vblank_epoch;
    g_fps_frames = 0;
}

uint64_t psx_win32_now_us(void) {
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
    if (g_vblank_epoch.QuadPart == 0) QueryPerformanceCounter(&g_vblank_epoch);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart <= g_vblank_epoch.QuadPart) return 0;
    return (uint64_t)((double)(now.QuadPart - g_vblank_epoch.QuadPart) * 1000000.0 / (double)g_qpf.QuadPart);
}

uint64_t psx_win32_vblank_tick(void) {
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
    if (g_vblank_epoch.QuadPart == 0) QueryPerformanceCounter(&g_vblank_epoch);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart <= g_vblank_epoch.QuadPart) return 0;
    return (uint64_t)((double)(now.QuadPart - g_vblank_epoch.QuadPart) * 59.94005994 / (double)g_qpf.QuadPart);
}

void psx_win32_sleep_ms(int ms) {
    if (ms > 0) Sleep((DWORD)ms);
}

uint64_t psx_win32_wait_vblank(uint64_t target_tick) {
    if (!g_cfg.fps_cap || g_qpf.QuadPart == 0) return target_tick;
    if (g_vblank_epoch.QuadPart == 0) QueryPerformanceCounter(&g_vblank_epoch);
    int64_t target_cnt = g_vblank_epoch.QuadPart +
        (int64_t)((double)target_tick * (double)g_qpf.QuadPart / 59.94005994);
    LARGE_INTEGER now;
    for (;;) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= target_cnt || g_quit) break;
        double rem_ms = (double)(target_cnt - now.QuadPart) * 1000.0 / (double)g_qpf.QuadPart;
        if (rem_ms > 2.0) {
            double sl_ms = rem_ms - 1.5;
            if (sl_ms > 10.0) sl_ms = 10.0;
            if (g_hi_timer) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(sl_ms * 10000.0);
                SetWaitableTimer(g_hi_timer, &due, 0, NULL, NULL, FALSE);
                WaitForSingleObject(g_hi_timer, 20);
            } else {
                Sleep((DWORD)sl_ms);
            }
            pump_messages();
        } else {
            break;
        }
    }
    do {
        QueryPerformanceCounter(&now);
    } while (!g_quit && now.QuadPart < target_cnt);
    return psx_win32_vblank_tick();
}

void psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh) {
    if (!g_hwnd || !vram || dw <= 0 || dh <= 0) return;
    pump_messages();
    if (g_quit) return;

    const uint32_t *hi_bgra = NULL;
    int hi_w = 0, hi_h = 0, hi_stride = 0, hi_ox = 0, hi_oy = 0;
    int disp_off = psx_gpu_is_disp_disabled();
    int is_rgb24 = psx_gpu_is_rgb24();
    int vram_h = psx_gpu_get_vram_h();
    if (vram_h <= 0) vram_h = 512;
    int vram_ymask = vram_h - 1;
    int use_hires = (!disp_off && !is_rgb24)
        ? psx_gpu_get_hires_display(&hi_bgra, &hi_w, &hi_h, &hi_stride, &hi_ox, &hi_oy) : 0;

    const uint32_t *src_bits = NULL;
    int src_w = dw, src_h = dh;

    if (disp_off) {
        if (dw != g_fb_w || dh != g_fb_h) {
            free(g_fb32);
            g_fb32 = (uint32_t *)malloc((size_t)dw * (size_t)dh * 4u);
            g_fb_w = dw; g_fb_h = dh;
        }
        if (!g_fb32) return;
        memset(g_fb32, 0, (size_t)dw * (size_t)dh * 4u);
        src_bits = g_fb32;
        src_w = dw;
        src_h = dh;
    } else if (is_rgb24) {
        if (dw != g_fb_w || dh != g_fb_h) {
            free(g_fb32);
            g_fb32 = (uint32_t *)malloc((size_t)dw * (size_t)dh * 4u);
            g_fb_w = dw; g_fb_h = dh;
        }
        if (!g_fb32) return;
        const uint8_t *vbytes = (const uint8_t *)vram;
        int bx0 = (dx & 1023) * 2;
        for (int y = 0; y < dh; y++) {
            int vy = (dy + y) & vram_ymask;
            const uint8_t *srow = vbytes + (size_t)vy * 2048u;
            uint32_t *dst = g_fb32 + (size_t)y * (size_t)dw;
            for (int x = 0; x < dw; x++) {
                int bx = bx0 + x * 3;
                uint32_t r = srow[(bx + 0) & 2047];
                uint32_t g = srow[(bx + 1) & 2047];
                uint32_t b = srow[(bx + 2) & 2047];
                dst[x] = (r << 16) | (g << 8) | b;
            }
        }
        src_bits = g_fb32;
        src_w = dw;
        src_h = dh;
    } else if (use_hires && hi_bgra && hi_w > 0 && hi_h > 0) {
        if (hi_w != g_fb_w || hi_h != g_fb_h) {
            free(g_fb32);
            g_fb32 = (uint32_t *)malloc((size_t)hi_w * (size_t)hi_h * 4u);
            g_fb_w = hi_w; g_fb_h = hi_h;
        }
        if (g_fb32) {
            int max_h = vram_h * psx_gpu_get_present_scale();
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
            int vy = (dy + y) & vram_ymask;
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
    }

    if (g_gl.ready && cw > 0 && ch > 0) {
        g_gl.wglMakeCurrent(g_hdc, g_gl.ctx);
        g_gl.glBindTexture(KH_GL_TEXTURE_2D, g_gl.tex);
        if (src_w > g_gl.tex_w || src_h > g_gl.tex_h) {
            int nw = next_pow2(src_w > g_gl.tex_w ? src_w : g_gl.tex_w);
            int nh = next_pow2(src_h > g_gl.tex_h ? src_h : g_gl.tex_h);
            g_gl.glTexImage2D(KH_GL_TEXTURE_2D, 0, KH_GL_RGBA, nw, nh, 0,
                              KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, NULL);
            g_gl.tex_w = nw;
            g_gl.tex_h = nh;
        }
        g_gl.glPixelStorei(KH_GL_UNPACK_ALIGNMENT, 4);
        g_gl.glTexSubImage2D(KH_GL_TEXTURE_2D, 0, 0, 0, src_w, src_h,
                             KH_GL_BGRA_EXT, KH_GL_UNSIGNED_BYTE, src_bits);
        KH_GLint flt = g_cfg.filter_linear ? KH_GL_LINEAR : KH_GL_NEAREST;
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MIN_FLT, flt);
        g_gl.glTexParameteri(KH_GL_TEXTURE_2D, KH_GL_TEXTURE_MAG_FLT, flt);

        g_gl.glViewport(0, 0, cw, ch);
        g_gl.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        g_gl.glClear(KH_GL_COLOR_BUFFER_BIT);
        g_gl.glMatrixMode(KH_GL_PROJECTION);
        g_gl.glLoadIdentity();
        g_gl.glOrtho(0.0, (double)cw, (double)ch, 0.0, -1.0, 1.0);
        g_gl.glMatrixMode(KH_GL_MODELVIEW);
        g_gl.glLoadIdentity();

        KH_GLfloat u1 = (KH_GLfloat)src_w / (KH_GLfloat)g_gl.tex_w;
        KH_GLfloat v1 = (KH_GLfloat)src_h / (KH_GLfloat)g_gl.tex_h;
        g_gl.glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        g_gl.glBegin(KH_GL_QUADS);
        g_gl.glTexCoord2f(0.0f, 0.0f); g_gl.glVertex2f((KH_GLfloat)dst_x, (KH_GLfloat)dst_y);
        g_gl.glTexCoord2f(u1,   0.0f); g_gl.glVertex2f((KH_GLfloat)(dst_x + dst_w), (KH_GLfloat)dst_y);
        g_gl.glTexCoord2f(u1,   v1);   g_gl.glVertex2f((KH_GLfloat)(dst_x + dst_w), (KH_GLfloat)(dst_y + dst_h));
        g_gl.glTexCoord2f(0.0f, v1);   g_gl.glVertex2f((KH_GLfloat)dst_x, (KH_GLfloat)(dst_y + dst_h));
        g_gl.glEnd();
        SwapBuffers(g_hdc);
    } else {
        if (cw > 0 && ch > 0 && g_cfg.aspect_mode != 2) {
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
        /* GDI fallback always uses COLORONCOLOR to avoid slow CPU HALFTONE stalls */
        SetStretchBltMode(g_hdc, COLORONCOLOR);
        StretchDIBits(g_hdc, dst_x, dst_y, dst_w, dst_h, 0, 0, src_w, src_h, src_bits, &bmi, DIB_RGB_COLORS, SRCCOPY);
    }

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
        g_cfg.filter_linear = g_gl.ready ? !g_cfg.filter_linear : 0;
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

int psx_win32_poll_arcade_service(void) {
    return (GetAsyncKeyState(VK_F9) & 0x8000) ? 1 : 0;
}

int psx_win32_poll_arcade_test(void) {
    return (GetAsyncKeyState(VK_F10) & 0x8000) ? 1 : 0;
}

int psx_win32_poll_menu(void) {
    static int prev_menu = 0;
    int now = (GetAsyncKeyState(VK_F1) & 0x8000) ? 1 : 0;
    int edge = (now && !prev_menu) ? 1 : 0;
    prev_menu = now;
    return edge;
}

int psx_win32_should_quit(void) {
    return g_quit;
}
