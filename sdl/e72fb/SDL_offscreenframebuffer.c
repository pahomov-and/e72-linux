/* SPDX-License-Identifier: Zlib (as SDL) -- e72fb: the window surface, scaled onto /dev/fb0 */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_OFFSCREEN

#include "../SDL_sysvideo.h"
#include "SDL_offscreenvideo.h"
#include "SDL_offscreenframebuffer_c.h"

#define OFFSCREEN_SURFACE "_SDL_E72Surface"

int SDL_OFFSCREEN_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels, int *pitch)
{
    SDL_Surface *surface;
    const Uint32 surface_format = SDL_PIXELFORMAT_RGB888;   /* = the panel's XRGB8888 */
    int w, h;

    SDL_OFFSCREEN_DestroyWindowFramebuffer(_this, window);
    SDL_GetWindowSizeInPixels(window, &w, &h);
    surface = SDL_CreateRGBSurfaceWithFormat(0, w, h, 0, surface_format);
    if (!surface) {
        return -1;
    }
    SDL_SetWindowData(window, OFFSCREEN_SURFACE, surface);
    *format = surface_format;
    *pixels = surface->pixels;
    *pitch = surface->pitch;
    if (e72fb.mem) {
        SDL_memset(e72fb.mem, 0, e72fb.size);   /* new size: clear the borders */
    }
    return 0;
}

/* the whole window each time: a 320x240 copy is cheap, a 2:1 shrink ~ a few ms */
int SDL_OFFSCREEN_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    SDL_Surface *s = (SDL_Surface *)SDL_GetWindowData(window, OFFSCREEN_SURFACE);
    int sw, sh, sp, W = e72fb.w, H = e72fb.h, D = e72fb.stride, x, y;
    const Uint32 *src;
    Uint32 *dst = e72fb.mem;

    if (!s) {
        return SDL_SetError("e72fb: no surface for the window");
    }
    if (!dst) {
        return 0;
    }
    sw = s->w;
    sh = s->h;
    sp = s->pitch / 4;
    src = (const Uint32 *)s->pixels;

    if (sw <= W && sh <= H) {                       /* 1:1, centred (320x200: bars) */
        int ox = (W - sw) / 2, oy = (H - sh) / 2;
        for (y = 0; y < sh; y++) {
            SDL_memcpy(dst + (size_t)(oy + y) * D + ox, src + (size_t)y * sp, (size_t)sw * 4);
        }
    } else if (sw <= 2 * W && sh <= 2 * H) {       /* 2:1 box filter (640x400, 640x480) */
        int dw = sw / 2, dh = sh / 2, ox = (W - dw) / 2, oy = (H - dh) / 2;
        for (y = 0; y < dh; y++) {
            const Uint32 *a = src + (size_t)(2 * y) * sp, *b = a + sp;
            Uint32 *o = dst + (size_t)(oy + y) * D + ox;
            for (x = 0; x < dw; x++, a += 2, b += 2) {
                Uint32 p = a[0], q = a[1], r = b[0], t = b[1];
                /* average 4 pixels per channel: (sum of (c>>2)&0x3f3f3f) is exact enough */
                o[x] = ((p >> 2) & 0x3f3f3f) + ((q >> 2) & 0x3f3f3f) + ((r >> 2) & 0x3f3f3f) + ((t >> 2) & 0x3f3f3f);
            }
        }
    } else {                                        /* anything else: nearest, keep aspect */
        float k = (float)sw / W > (float)sh / H ? (float)sw / W : (float)sh / H;
        int dw = (int)(sw / k), dh = (int)(sh / k), ox = (W - dw) / 2, oy = (H - dh) / 2;
        for (y = 0; y < dh; y++) {
            const Uint32 *row = src + (size_t)(int)(y * k) * sp;
            Uint32 *o = dst + (size_t)(oy + y) * D + ox;
            for (x = 0; x < dw; x++) {
                o[x] = row[(int)(x * k)];
            }
        }
    }
    return 0;
}

void SDL_OFFSCREEN_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_Surface *surface = (SDL_Surface *)SDL_SetWindowData(window, OFFSCREEN_SURFACE, NULL);
    SDL_FreeSurface(surface);
}

#endif
