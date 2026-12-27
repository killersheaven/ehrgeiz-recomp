#ifndef PSX_WIN32_H
#define PSX_WIN32_H

#include <stdint.h>

typedef struct {
    int scale;          /* 1..4 internal resolution multiplier */
    int win_w;          /* initial window width */
    int win_h;          /* initial window height */
    int fullscreen;     /* 1 = start borderless fullscreen */
    int aspect_mode;    /* 0 = 4:3, 1 = 16:9, 2 = stretch */
    int filter_linear;  /* 0 = nearest, 1 = linear/halftone */
    int fps_cap;        /* 1 = pace to 59.94006 Hz, 0 = uncapped */
    int show_fps;       /* 1 = show live FPS/res in window title */
    const char *title;  /* base window title */
} PsxDisplayCfg;

void     psx_win32_configure(const PsxDisplayCfg *cfg);
int      psx_win32_init(int width, int height);
void     psx_win32_present(const uint16_t *vram, int dx, int dy, int dw, int dh);
uint16_t psx_win32_poll_pad1(void);
uint16_t psx_win32_poll_pad2(void);
int      psx_win32_poll_arcade_coin(void);
int      psx_win32_should_quit(void);

#endif /* PSX_WIN32_H */
