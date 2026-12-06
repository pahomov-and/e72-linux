// SPDX-License-Identifier: MIT
/* sdltest: check of the e72fb SDL2 driver. A 320x200 (or argv[1] WxH) window
 * via SDL_Renderer: a box moved by the arrows and the navi mouse; keys, text
 * and clicks are printed to stderr. Esc quits. */
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    int w = 320, h = 200, x, y, mx = 0, my = 0, run = 1, frames = 0;
    if (argc > 1) sscanf(argv[1], "%dx%d", &w, &h);
    if (SDL_Init(SDL_INIT_VIDEO) < 0) { fprintf(stderr, "init: %s\n", SDL_GetError()); return 1; }
    fprintf(stderr, "video driver: %s\n", SDL_GetCurrentVideoDriver());
    SDL_Window *win = SDL_CreateWindow("sdltest", 0, 0, w, h, 0);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE) : NULL;
    if (!r) { fprintf(stderr, "window/renderer: %s\n", SDL_GetError()); return 1; }
    SDL_StartTextInput();
    x = w / 2; y = h / 2;
    Uint32 t0 = SDL_GetTicks();
    while (run) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT: run = 0; break;
            case SDL_KEYDOWN:
                fprintf(stderr, "key %s%s\n", SDL_GetScancodeName(e.key.keysym.scancode), e.key.repeat ? " (repeat)" : "");
                if (e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) run = 0;
                if (e.key.keysym.scancode == SDL_SCANCODE_LEFT) x -= 8;
                if (e.key.keysym.scancode == SDL_SCANCODE_RIGHT) x += 8;
                if (e.key.keysym.scancode == SDL_SCANCODE_UP) y -= 8;
                if (e.key.keysym.scancode == SDL_SCANCODE_DOWN) y += 8;
                break;
            case SDL_TEXTINPUT: fprintf(stderr, "text '%s'\n", e.text.text); break;
            case SDL_MOUSEMOTION: mx = e.motion.x; my = e.motion.y; break;
            case SDL_MOUSEBUTTONDOWN: fprintf(stderr, "click %d,%d\n", e.button.x, e.button.y); x = e.button.x; y = e.button.y; break;
            }
        }
        SDL_SetRenderDrawColor(r, 16, 20, 24, 255);
        SDL_RenderClear(r);
        SDL_SetRenderDrawColor(r, 42, 127, 255, 255);
        SDL_Rect b = { x - 10, y - 10, 20, 20 };
        SDL_RenderFillRect(r, &b);
        SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
        SDL_RenderDrawLine(r, mx - 5, my, mx + 5, my);
        SDL_RenderDrawLine(r, mx, my - 5, mx, my + 5);
        SDL_RenderDrawLine(r, 0, 0, w - 1, h - 1);
        SDL_RenderPresent(r);
        frames++;
        SDL_Delay(16);
    }
    fprintf(stderr, "%d frames in %u ms\n", frames, SDL_GetTicks() - t0);
    SDL_Quit();
    return 0;
}
