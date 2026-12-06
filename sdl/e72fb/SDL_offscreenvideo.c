/* SPDX-License-Identifier: Zlib (as SDL) */
/* e72fb: SDL2's "offscreen" driver turned into a Nokia E72 framebuffer driver.
 * The window is drawn in software (SDL's framebuffer path) and scaled onto
 * /dev/fb0 (320x240 XRGB8888, the DRM fbdev emulation pushes it to the panel);
 * input comes from evdev (E72 keypad + the "E72 optical navi" uinput mouse of
 * e72shell). No GL. Files replace src/video/offscreen/ (see sdl/build.sh). */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_OFFSCREEN

#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "SDL_video.h"
#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"

#include "SDL_offscreenvideo.h"
#include "SDL_offscreenevents_c.h"
#include "SDL_offscreenframebuffer_c.h"
#include "SDL_offscreenwindow.h"

#define OFFSCREENVID_DRIVER_NAME "offscreen"

E72FB_State e72fb = {.fd = -1};

static int OFFSCREEN_VideoInit(_THIS);
static int OFFSCREEN_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode);
static void OFFSCREEN_VideoQuit(_THIS);

/* no GL on the E72. DOSBox Staging (built with GL) always makes a probe window +
 * context just to read GL_VENDOR, even for output=texture: give it a dummy
 * context (glGetString then returns NULL = "unknown vendor"); real GL output
 * is not available, apps must use SDL_Renderer (software) */
static char e72_dummy_ctx;
/* only with E72FB_FAKE_GL=1 (DOSBox's shortcut): others must see "no GL" and
 * use their software path (ScummVM picks OpenGL as soon as the library loads) */
static int E72_GL_LoadLibrary(_THIS, const char *path)
{
    const char *f = SDL_getenv("E72FB_FAKE_GL");
    return (f && *f == '1') ? 0 : SDL_SetError("e72fb: no OpenGL on the E72");
}
static void *E72_GL_GetProcAddress(_THIS, const char *proc) { return NULL; }
static void E72_GL_UnloadLibrary(_THIS) { }
static SDL_GLContext E72_GL_CreateContext(_THIS, SDL_Window *window)
{
    return (SDL_GLContext)&e72_dummy_ctx;
}
static int E72_GL_MakeCurrent(_THIS, SDL_Window *window, SDL_GLContext context)
{
    return 0;
}
static int E72_GL_SwapWindow(_THIS, SDL_Window *window) { return SDL_SetError("e72fb: no OpenGL"); }
static void E72_GL_DeleteContext(_THIS, SDL_GLContext context) { }

static void OFFSCREEN_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

static SDL_VideoDevice *OFFSCREEN_CreateDevice(void)
{
    SDL_VideoDevice *device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return 0;
    }
    device->VideoInit = OFFSCREEN_VideoInit;
    device->VideoQuit = OFFSCREEN_VideoQuit;
    device->SetDisplayMode = OFFSCREEN_SetDisplayMode;
    device->PumpEvents = OFFSCREEN_PumpEvents;
    device->CreateWindowFramebuffer = SDL_OFFSCREEN_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = SDL_OFFSCREEN_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = SDL_OFFSCREEN_DestroyWindowFramebuffer;
    device->CreateSDLWindow = OFFSCREEN_CreateWindow;
    device->DestroyWindow = OFFSCREEN_DestroyWindow;
    device->SetWindowSize = OFFSCREEN_SetWindowSize;
    device->SetWindowFullscreen = OFFSCREEN_SetWindowFullscreen;
    device->GL_LoadLibrary = E72_GL_LoadLibrary;
    device->GL_GetProcAddress = E72_GL_GetProcAddress;
    device->GL_UnloadLibrary = E72_GL_UnloadLibrary;
    device->GL_CreateContext = E72_GL_CreateContext;
    device->GL_MakeCurrent = E72_GL_MakeCurrent;
    device->GL_SwapWindow = E72_GL_SwapWindow;
    device->GL_DeleteContext = E72_GL_DeleteContext;
    device->free = OFFSCREEN_DeleteDevice;
    return device;
}

VideoBootStrap OFFSCREEN_bootstrap = {
    OFFSCREENVID_DRIVER_NAME, "Nokia E72 framebuffer (e72fb)",
    OFFSCREEN_CreateDevice,
    NULL
};

static int OFFSCREEN_VideoInit(_THIS)
{
    SDL_DisplayMode mode;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    const char *dev = SDL_getenv("SDL_FBDEV");

    e72fb.fd = open(dev ? dev : "/dev/fb0", O_RDWR | O_CLOEXEC);
    if (e72fb.fd < 0) {
        return SDL_SetError("e72fb: can't open the framebuffer");
    }
    if (ioctl(e72fb.fd, FBIOGET_VSCREENINFO, &v) < 0 || ioctl(e72fb.fd, FBIOGET_FSCREENINFO, &f) < 0 ||
        v.bits_per_pixel != 32) {
        close(e72fb.fd);
        e72fb.fd = -1;
        return SDL_SetError("e72fb: need a 32 bpp framebuffer");
    }
    e72fb.w = (int)v.xres;
    e72fb.h = (int)v.yres;
    e72fb.stride = (int)(f.line_length / 4);
    e72fb.size = f.line_length * v.yres_virtual;
    e72fb.mem = mmap(NULL, e72fb.size, PROT_READ | PROT_WRITE, MAP_SHARED, e72fb.fd, 0);
    if (e72fb.mem == MAP_FAILED) {
        close(e72fb.fd);
        e72fb.fd = -1;
        return SDL_SetError("e72fb: mmap failed");
    }
    SDL_memset(e72fb.mem, 0, e72fb.size);

    /* the desktop is 640x480 (2:1 onto the 320x240 panel): DOSBox Staging asserts
     * desktop >= 640x480; 320x240 and the classic game sizes are listed too */
    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_RGB888;
    mode.w = 2 * e72fb.w;
    mode.h = 2 * e72fb.h;
    mode.refresh_rate = 60;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    /* the usual game sizes are offered too: they are scaled onto the screen */
    {
        static const int sizes[][2] = { { 320, 200 }, { 320, 240 }, { 640, 400 } };
        int i;
        for (i = 0; i < 3; i++) {
            SDL_DisplayMode m = mode;
            m.w = sizes[i][0];
            m.h = sizes[i][1];
            SDL_AddDisplayMode(&_this->displays[0], &m);
        }
    }
    OFFSCREEN_InitInput();
    return 0;
}

static int OFFSCREEN_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode)
{
    return 0;   /* every mode is scaled onto the 320x240 panel */
}

void OFFSCREEN_VideoQuit(_THIS)
{
    OFFSCREEN_QuitInput();
    if (e72fb.mem && e72fb.mem != MAP_FAILED) {
        SDL_memset(e72fb.mem, 0, e72fb.size);
        munmap(e72fb.mem, e72fb.size);
    }
    e72fb.mem = NULL;
    if (e72fb.fd >= 0) {
        close(e72fb.fd);
    }
    e72fb.fd = -1;
}

#endif /* SDL_VIDEO_DRIVER_OFFSCREEN */
