/* SPDX-License-Identifier: Zlib (as SDL) -- e72fb: one full-screen window that has the input */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_OFFSCREEN

#include "../SDL_sysvideo.h"
#include "../../events/SDL_keyboard_c.h"
#include "../../events/SDL_mouse_c.h"
#include "../../events/SDL_windowevents_c.h"
#include "SDL_offscreenwindow.h"

static void scale_for(SDL_Window *window)
{
    /* mouse: screen pixels -> window pixels, as the framebuffer scaling */
    int w = window->w, h = window->h;
    e72fb.sx = w > e72fb.w ? (float)w / e72fb.w : 1.0f;
    e72fb.sy = h > e72fb.h ? (float)h / e72fb.h : 1.0f;
    if (e72fb.sx < e72fb.sy) e72fb.sx = e72fb.sy;
    if (e72fb.sy < e72fb.sx) e72fb.sy = e72fb.sx;
}

int OFFSCREEN_CreateWindow(_THIS, SDL_Window *window)
{
    OFFSCREEN_Window *w = SDL_calloc(1, sizeof(OFFSCREEN_Window));
    if (!w) {
        return SDL_OutOfMemory();
    }
    window->driverdata = w;
    window->x = 0;
    window->y = 0;
    w->sdl_window = window;
    e72fb.window = window;
    scale_for(window);
    SDL_SendWindowEvent(window, SDL_WINDOWEVENT_SHOWN, 0, 0);
    SDL_SetMouseFocus(window);
    SDL_SetKeyboardFocus(window);
    return 0;
}

void OFFSCREEN_SetWindowSize(_THIS, SDL_Window *window)
{
    scale_for(window);
}

void OFFSCREEN_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display, SDL_bool fullscreen)
{
    scale_for(window);
}

void OFFSCREEN_DestroyWindow(_THIS, SDL_Window *window)
{
    if (e72fb.window == window) {
        e72fb.window = NULL;
    }
    SDL_free(window->driverdata);
    window->driverdata = NULL;
}

#endif
