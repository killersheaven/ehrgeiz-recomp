#ifndef PSX_TWEEN_GUARD_H
#define PSX_TWEEN_GUARD_H
/* A synthetic frame must use the exact native display viewport.
   Fall back to the original frame rather than alternate crops. */
static inline int psx_tween_viewport_matches(int x, int y, int w, int h,
                                           int dx1, int dy1, int dx2, int dy2,
                                           int vram_h) {
    if (x < 0 || y < 0 || x >= 1024 || y >= vram_h ||
        w <= 0 || h <= 0 || w > 1024 - x || h > vram_h - y)
        return 0;
    return dx1 == x && dy1 == y &&
           dx2 == x + w - 1 && dy2 == y + h - 1;
}
#endif
