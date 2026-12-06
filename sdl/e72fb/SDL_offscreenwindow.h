/* SPDX-License-Identifier: Zlib (as SDL) -- e72fb */
#include "../../SDL_internal.h"
#ifndef _SDL_offscreenwindow_h
#define _SDL_offscreenwindow_h
#include "SDL_offscreenvideo.h"
typedef struct { SDL_Window *sdl_window; } OFFSCREEN_Window;
extern int OFFSCREEN_CreateWindow(_THIS, SDL_Window *window);
extern void OFFSCREEN_DestroyWindow(_THIS, SDL_Window *window);
extern void OFFSCREEN_SetWindowSize(_THIS, SDL_Window *window);
extern void OFFSCREEN_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display, SDL_bool fullscreen);
#endif
