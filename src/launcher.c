#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IDC_LIST_VERSIONS 101
#define IDC_EDIT_DETAILS  102
#define IDC_BTN_LAUNCH    103
#define IDC_BTN_FOLDER    104
#define IDC_BTN_COPYCMD   105
#define IDC_BTN_EXIT      106

typedef enum {
    PLAT_ARCADE = 0,
    PLAT_PS1    = 1
} PlatformKind;

typedef struct {
    const char  *id;
    const char  *title;
    const char  *region;
    const char  *build_info;
    PlatformKind platform;
    const char  *exe_rel;
    const char  *arg1;
    const char  *arg2;
    const char  *arg3;
    const char  *notes;
} EhrgeizVersion;

#define SCRATCH_DIR "%USERPROFILE%\\.gemini\\antigravity\\brain\\1f2e0f9c-3f26-4962-b061-083ebc16345a\\scratch\\extracted\\"

static const EhrgeizVersion g_versions[] = {
    {
        "arcade_eg1",
        "[Arcade] EG1 (Japan Rev.A)",
        "Japan (System 12)",
        "98/02/13 14:01:10 | 0x05 | Key 0000FFFF",
        PLAT_ARCADE,
        "recomp\\build\\ehrgeiz_arcade.exe",
        SCRATCH_DIR "arcade_eg3_main.exe",
        SCRATCH_DIR "arcade_eg1_jpn.bin",
        SCRATCH_DIR "arcade_data.bin",
        "Original Japanese arcade revision (ehrgeizja.zip: eg1vera.2l/2p).\r\n"
        "Displays the Japanese \"FOR USE EXCLUSIVELY IN JAPAN\" notice before\r\n"
        "entering Attract Mode (512x480 interlaced) and JVS character select."
    },
    {
        "arcade_eg2",
        "[Arcade] EG2 (US Ver.2)",
        "USA / Export (System 12)",
        "98/02/13 14:22:48 | 0x05 | Key FF0100FE",
        PLAT_ARCADE,
        "recomp\\build\\ehrgeiz_arcade.exe",
        SCRATCH_DIR "arcade_eg3_main.exe",
        SCRATCH_DIR "arcade_eg2_v2.bin",
        SCRATCH_DIR "arcade_data.bin",
        "Second arcade revision (ehrgeiz.zip: eg2vera.2e/2j).\r\n"
        "Skips both the Japan export warning and US AAMA advisory, booting\r\n"
        "directly to the Squaresoft logo and Attract Mode."
    },
    {
        "arcade_eg3",
        "[Arcade] EG3 (US Ver.3 / Latest)",
        "USA (System 12)",
        "98/02/16 14:51:03 | 0x01 | Key FE0201FD",
        PLAT_ARCADE,
        "recomp\\build\\ehrgeiz_arcade.exe",
        SCRATCH_DIR "arcade_eg3_main.exe",
        SCRATCH_DIR "arcade_eg3_usa.bin",
        SCRATCH_DIR "arcade_data.bin",
        "Third/final US arcade revision (ehrgeizua.zip: eg3vera.2l/2p).\r\n"
        "Sets region flag 0x01 to show the AAMA \"ANIMATED VIOLENCE STRONG\"\r\n"
        "Parental Advisory Warning before Attract Mode."
    },
    {
        "ps1_usa",
        "[PS1] USA Retail (SLUS-00809)",
        "USA (NTSC-U)",
        "EZ00.EXE | ALLBIN.BIN LBA 1212 (19.2 MB)",
        PLAT_PS1,
        "recomp\\build\\ehrgeiz_ez00.exe",
        SCRATCH_DIR "usa_EZ00.EXE",
        "psx\\usa\\Ehrgeiz - God Bless the Ring (USA)\\Ehrgeiz - God Bless the Ring (USA).bin",
        NULL,
        "US PlayStation retail release (SLUS-00809).\r\n"
        "Note: 44-sector cut/repacked ALLBIN vs Japan retail (Japanese voices,\r\n"
        "opening debug/movie differences). Full-color 3D battles & menus verified."
    },
    {
        "ps1_jpn",
        "[PS1] Japan Retail (SLPS-01750)",
        "Japan (NTSC-J)",
        "EZ00.EXE | ALLBIN.BIN LBA 38 (35.0 MB)",
        PLAT_PS1,
        "recomp\\build\\ehrgeiz_jpn.exe",
        SCRATCH_DIR "jpn_EZ00.EXE",
        "psx\\jpn\\Ehrgeiz - God Bless the Ring (Japan)\\Ehrgeiz - God Bless the Ring (Japan).bin",
        NULL,
        "Japanese PlayStation retail release (SLPS-01750).\r\n"
        "Includes full 35.0 MB ALLBIN.BIN archive (original JP dialogue/text\r\n"
        "and extra ALLBIN entries compared against SLUS-00809)."
    },
    {
        "ps1_demo1",
        "[PS1] Japan Demo 1 (SLPM-80332) [Slot]",
        "Japan Demo (NTSC-J)",
        "SLPM_803.32 | Early Proto Engine",
        PLAT_PS1,
        "recomp\\build\\ehrgeiz_demo1.exe",
        SCRATCH_DIR "demo1_SLPM803.32",
        "psx\\jpn\\Ehrgeiz - God Bless the Ring (Japan) (Demo 1)\\Ehrgeiz - God Bless the Ring (Japan) (Demo 1).bin",
        NULL,
        "Framework slot reserved for PlayStation Japan Demo 1 (SLPM-80332).\r\n"
        "Executable not yet lifted — launcher framework detects readiness\r\n"
        "automatically once recomp\\build\\ehrgeiz_demo1.exe is built."
    },
    {
        "ps1_demo2",
        "[PS1] Japan Demo 2 (SLPM-80333) [Slot]",
        "Japan Demo (NTSC-J)",
        "SLPM_803.33 | Later Proto Engine",
        PLAT_PS1,
        "recomp\\build\\ehrgeiz_demo2.exe",
        SCRATCH_DIR "demo2_SLPM803.33",
        "psx\\jpn\\Ehrgeiz - God Bless the Ring (Japan) (Demo 2) (1)\\Ehrgeiz - God Bless the Ring (Japan) (Demo 2).bin",
        NULL,
        "Framework slot reserved for PlayStation Japan Demo 2 (SLPM-80333).\r\n"
        "Launcher detects binary & ISO availability automatically."
    }
};

static const int g_version_count = (int)(sizeof(g_versions) / sizeof(g_versions[0]));
static char g_root_dir[MAX_PATH];
static HWND g_hwnd_list, g_hwnd_details, g_hwnd_launch;
static HFONT g_font_ui, g_font_title;

static void detect_root_dir(void) {
    GetModuleFileNameA(NULL, g_root_dir, MAX_PATH);
    char *slash = strrchr(g_root_dir, '\\');
    if (slash) *slash = '\0';
    /* If launched from recomp\, step up one directory if needed so recomp\build\ works */
    char test[MAX_PATH];
    snprintf(test, sizeof(test), "%s\\build\\ehrgeiz_ez00.exe", g_root_dir);
    if (GetFileAttributesA(test) != INVALID_FILE_ATTRIBUTES) {
        char *p2 = strrchr(g_root_dir, '\\');
        if (p2) *p2 = '\0';
    }
}

static int file_exists_rel(const char *path) {
    char full[MAX_PATH];
    if (path[1] == ':') snprintf(full, sizeof(full), "%s", path);
    else snprintf(full, sizeof(full), "%s\\%s", g_root_dir, path);
    return GetFileAttributesA(full) != INVALID_FILE_ATTRIBUTES;
}

static void build_cmdline(const EhrgeizVersion *v, char *out, size_t out_sz) {
    if (v->arg3) {
        snprintf(out, out_sz, "\"%s\\%s\" \"%s\" \"%s\" \"%s\"",
                 g_root_dir, v->exe_rel, v->arg1, v->arg2, v->arg3);
    } else if (v->arg2) {
        snprintf(out, out_sz, "\"%s\\%s\" \"%s\" \"%s\\%s\"",
                 g_root_dir, v->exe_rel, v->arg1, g_root_dir, v->arg2);
    } else {
        snprintf(out, out_sz, "\"%s\\%s\" \"%s\"",
                 g_root_dir, v->exe_rel, v->arg1);
    }
}

static void update_details(int idx) {
    if (idx < 0 || idx >= g_version_count) return;
    const EhrgeizVersion *v = &g_versions[idx];
    int exe_ok  = file_exists_rel(v->exe_rel);
    int arg1_ok = file_exists_rel(v->arg1);
    int arg2_ok = v->arg2 ? file_exists_rel(v->arg2) : 1;
    int ready   = exe_ok && arg1_ok && arg2_ok;

    const char *controls = (v->platform == PLAT_ARCADE)
        ? "ARCADE (NAMCO SYSTEM 12 JVS) CONTROLS:\r\n"
          "  Insert Coin   : 5 or 6\r\n"
          "  P1 Start      : 1 or Enter\r\n"
          "  Joystick      : Arrow Keys or W / A / S / D\r\n"
          "  Btn 1 (Low)   : Z or J\r\n"
          "  Btn 2 (High)  : V or I\r\n"
          "  Btn 3 (Spec.) : C or L\r\n"
          "  Btn 4 (Guard) : E   (Circle / K also mapped to Cancel/Alt)\r\n"
          "  Utility       : F12 = Save Screenshot   |   Esc = Quit"
        : "PLAYSTATION (DUALSHOCK / DIGITAL PAD) CONTROLS:\r\n"
          "  D-Pad         : Arrow Keys or W / A / S / D\r\n"
          "  Start / Sel   : Enter (or 1) = Start   |   Space / Backspace = Select\r\n"
          "  Cross (X)     : Z or J   (Confirm / Low)\r\n"
          "  Circle (O)    : X or K   (Cancel / Side-Step)\r\n"
          "  Square ([])   : C or L   (Special Attack)\r\n"
          "  Triangle (/\\) : V or I   (High Attack)\r\n"
          "  Shoulders     : Q = L1  |  E = R1 (Guard)  |  2 = R2\r\n"
          "  Utility       : F12 = Save Screenshot   |   Esc = Quit";

    char buf[4096];
    snprintf(buf, sizeof(buf),
             "TITLE   : %s\r\n"
             "REGION  : %s\r\n"
             "BUILD   : %s\r\n"
             "STATUS  : %s  (EXE: %s | Code: %s | Data/ISO: %s)\r\n"
             "\r\nNOTES:\r\n%s\r\n"
             "\r\n%s",
             v->title, v->region, v->build_info,
             ready ? "READY TO PLAY (60 FPS Native x86-64)" : "NOT YET BUILT / MISSING FILES",
             exe_ok ? "OK" : "Missing",
             arg1_ok ? "OK" : "Missing",
             arg2_ok ? "OK" : "Missing",
             v->notes, controls);
    SetWindowTextA(g_hwnd_details, buf);
    EnableWindow(g_hwnd_launch, ready ? TRUE : FALSE);
}

static void launch_selected(HWND hwnd) {
    int idx = (int)SendMessageA(g_hwnd_list, LB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= g_version_count) return;
    const EhrgeizVersion *v = &g_versions[idx];
    char cmd[2048];
    build_cmdline(v, cmd, sizeof(cmd));

    STARTUPINFOA si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, g_root_dir, &si, &pi)) {
        char err[512];
        snprintf(err, sizeof(err), "Failed to launch:\r\n%s\r\n\r\nError code: %lu", cmd, GetLastError());
        MessageBoxA(hwnd, err, "Ehrgeiz Launcher", MB_ICONERROR);
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

static void copy_selected_cmd(HWND hwnd) {
    int idx = (int)SendMessageA(g_hwnd_list, LB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= g_version_count) return;
    char cmd[2048];
    build_cmdline(&g_versions[idx], cmd, sizeof(cmd));
    if (OpenClipboard(hwnd)) {
        EmptyClipboard();
        size_t len = strlen(cmd) + 1;
        HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, len);
        if (hg) {
            memcpy(GlobalLock(hg), cmd, len);
            GlobalUnlock(hg);
            SetClipboardData(CF_TEXT, hg);
        }
        CloseClipboard();
    }
}

static LRESULT CALLBACK launcher_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_font_title = CreateFontA(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            g_font_ui = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Consolas");

            HWND lbl = CreateWindowA("STATIC", "EHRGEIZ: GOD BLESS THE RING — Native x86-64 Preservation Suite",
                                     WS_CHILD | WS_VISIBLE, 16, 12, 760, 28, hwnd, NULL, NULL, NULL);
            SendMessageA(lbl, WM_SETFONT, (WPARAM)g_font_title, TRUE);

            g_hwnd_list = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", "",
                                          WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY,
                                          16, 48, 280, 340, hwnd, (HMENU)IDC_LIST_VERSIONS, NULL, NULL);
            SendMessageA(g_hwnd_list, WM_SETFONT, (WPARAM)g_font_ui, TRUE);

            for (int i = 0; i < g_version_count; i++) {
                SendMessageA(g_hwnd_list, LB_ADDSTRING, 0, (LPARAM)g_versions[i].title);
            }

            g_hwnd_details = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "",
                                             WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY,
                                             310, 48, 474, 340, hwnd, (HMENU)IDC_EDIT_DETAILS, NULL, NULL);
            SendMessageA(g_hwnd_details, WM_SETFONT, (WPARAM)g_font_ui, TRUE);

            g_hwnd_launch = CreateWindowA("BUTTON", "Launch Selected",
                                          WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                          16, 400, 175, 34, hwnd, (HMENU)IDC_BTN_LAUNCH, NULL, NULL);
            HWND b2 = CreateWindowA("BUTTON", "Open Build Folder",
                                    WS_CHILD | WS_VISIBLE,
                                    202, 400, 165, 34, hwnd, (HMENU)IDC_BTN_FOLDER, NULL, NULL);
            HWND b3 = CreateWindowA("BUTTON", "Copy Command",
                                    WS_CHILD | WS_VISIBLE,
                                    378, 400, 145, 34, hwnd, (HMENU)IDC_BTN_COPYCMD, NULL, NULL);
            HWND b4 = CreateWindowA("BUTTON", "Exit",
                                    WS_CHILD | WS_VISIBLE,
                                    684, 400, 100, 34, hwnd, (HMENU)IDC_BTN_EXIT, NULL, NULL);
            SendMessageA(g_hwnd_launch, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            SendMessageA(b2, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            SendMessageA(b3, WM_SETFONT, (WPARAM)g_font_ui, TRUE);
            SendMessageA(b4, WM_SETFONT, (WPARAM)g_font_ui, TRUE);

            SendMessageA(g_hwnd_list, LB_SETCURSEL, 2, 0); /* Default to Arcade EG3 */
            update_details(2);
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (id == IDC_LIST_VERSIONS && code == LBN_SELCHANGE) {
                int idx = (int)SendMessageA(g_hwnd_list, LB_GETCURSEL, 0, 0);
                update_details(idx);
            } else if ((id == IDC_LIST_VERSIONS && code == LBN_DBLCLK) || id == IDC_BTN_LAUNCH) {
                launch_selected(hwnd);
            } else if (id == IDC_BTN_FOLDER) {
                char dir[MAX_PATH];
                snprintf(dir, sizeof(dir), "%s\\recomp\\build", g_root_dir);
                ShellExecuteA(hwnd, "open", dir, NULL, NULL, SW_SHOWNORMAL);
            } else if (id == IDC_BTN_COPYCMD) {
                copy_selected_cmd(hwnd);
            } else if (id == IDC_BTN_EXIT) {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_DESTROY:
            DeleteObject(g_font_title);
            DeleteObject(g_font_ui);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrev; (void)lpCmdLine;
    detect_root_dir();
    WNDCLASSA wc = {0};
    wc.lpfnWndProc   = launcher_proc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "EhrgeizMultiLauncher";
    RegisterClassA(&wc);

    RECT rc = {0, 0, 800, 452};
    AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    HWND hwnd = CreateWindowA(
        "EhrgeizMultiLauncher",
        "Ehrgeiz Multi-Version Launcher",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, hInst, NULL
    );
    ShowWindow(hwnd, nCmdShow);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
