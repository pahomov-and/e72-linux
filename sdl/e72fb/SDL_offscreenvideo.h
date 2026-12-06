/* SPDX-License-Identifier: Zlib (as SDL) -- e72fb, see SDL_offscreenvideo.c */
#include "../../SDL_internal.h"
#ifndef _SDL_offscreenvideo_h
#define _SDL_offscreenvideo_h
#include "../SDL_sysvideo.h"

typedef struct {
    int fd;
    Uint32 *mem;           /* the mmap'ed framebuffer */
    size_t size;
    int w, h, stride;      /* stride in pixels */
    SDL_Window *window;    /* the one window that gets input */
    float sx, sy;          /* window pixels per screen pixel (mouse) */
} E72FB_State;
extern E72FB_State e72fb;

extern void OFFSCREEN_InitInput(void);
extern void OFFSCREEN_QuitInput(void);
#endif
