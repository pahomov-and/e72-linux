/* SPDX-License-Identifier: Zlib (as SDL) */
/* e72fb input: the E72 keypad and the "E72 optical navi" mouse, from evdev.
 *
 * Keys become US PC scancodes (DOSBox emulates a PC keyboard from them):
 * letters as they are; the Fn layer (digits, * # ...) and the second symbol
 * layer (right softkey: [ ] { } ...) as the PC key + Shift that types that
 * character, e.g. Fn+R -> "1", ':' -> Shift+';'. Shift/Ctrl/Menu(Alt) go to
 * the app as real keys (games hold them) and, tapped alone, are one-shot for
 * the next key like in e72shell. The navi centre (matrix scan 60) is the
 * mouse button when the navi mouse exists (e72shell sends BTN_LEFT) and the
 * trackpad is in pointer mode, else Enter; the keyboard's own Enter is scan 42.
 * e72shell gives the mode (X-E72-Trackpad) as E72_TRACKPAD: in arrows mode the
 * slides come as arrow keys on the navi device, off: no slides, the centre is
 * still Enter. */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_OFFSCREEN

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "SDL_timer.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_keyboard_c.h"
#include "../../events/SDL_mouse_c.h"
#include "SDL_offscreenvideo.h"
#include "SDL_offscreenevents_c.h"

enum { M_SHIFT = 1, M_FN = 2, M_CTRL = 4, M_ALT = 8, M_SYM = 16 };
#define NAVI_SCAN 60   /* row 7 col 4 (e72.dts keymap, row_shift 3) */

static int kb = -1, ms = -1;
static int pointer;  /* the navi centre clicks: E72_TRACKPAD=pointer (or no E72_TRACKPAD: a program not started by e72shell) */
static Uint32 last_scan_time;
static int held, sticky, mod_alone_key, last_msc;
static int rdx, rdy;
/* what a pressed evdev key sent, for its release; when it was pressed; a release held back (below) */
static struct { SDL_Scancode sc; int wrap; Uint32 t; int late; } down_map[KEY_MAX + 1];
static int late_n;
/* A release that comes within MIN_HOLD ms of its press waits for a later pump. sdl12-compat (1.2.76, also its
 * main branch) keeps a key without text back until the next event, and on that key's own release checks its
 * key repeat before letting the press out: the press then starts the repeat and nothing stops it. A press and
 * its release in one pump (e72key; a tap while the app draws a slow frame) made Navit zoom or pan forever. */
#define MIN_HOLD 30

static const char *rows[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
static const int rowbase[3] = { 16, 30, 44 };

static char letter_of(int kc)
{
    int r;
    for (r = 0; r < 3; r++) {
        int i = kc - rowbase[r];
        if (i >= 0 && i < (int)SDL_strlen(rows[r])) return rows[r][i];
    }
    return 0;
}

static char fn_char(char c)
{
    static const char *from = "qwertyuiopasdfghjklzxcvbnm", *to = "!@|123*+=-~$%456#()<>&7890";
    const char *p = SDL_strchr(from, c);
    return p ? to[p - from] : c;
}

static char sym_char(char c)
{
    static const char *from = "qwertyuiopasdfghjklzxcvbnm", *to = "`^_[]{}_\\/\"':;?!=+-<>|&%$#";
    const char *p = SDL_strchr(from, c);
    return p ? to[p - from] : c;
}

/* a character -> the US PC key that types it (+ shift) */
static SDL_Scancode pc_key(char c, int *shift)
{
    static const char *plain = "-=[]\\;',./` ", *shifted = "_+{}|:\"<>?~";
    static const SDL_Scancode psc[] = { SDL_SCANCODE_MINUS, SDL_SCANCODE_EQUALS, SDL_SCANCODE_LEFTBRACKET,
        SDL_SCANCODE_RIGHTBRACKET, SDL_SCANCODE_BACKSLASH, SDL_SCANCODE_SEMICOLON, SDL_SCANCODE_APOSTROPHE,
        SDL_SCANCODE_COMMA, SDL_SCANCODE_PERIOD, SDL_SCANCODE_SLASH, SDL_SCANCODE_GRAVE, SDL_SCANCODE_SPACE };
    static const char *shdig = ")!@#$%^&*(";
    const char *p;
    *shift = 0;
    if (c >= 'a' && c <= 'z') return (SDL_Scancode)(SDL_SCANCODE_A + (c - 'a'));
    if (c >= 'A' && c <= 'Z') { *shift = 1; return (SDL_Scancode)(SDL_SCANCODE_A + (c - 'A')); }
    if (c >= '1' && c <= '9') return (SDL_Scancode)(SDL_SCANCODE_1 + (c - '1'));
    if (c == '0') return SDL_SCANCODE_0;
    if ((p = SDL_strchr(shdig, c))) { *shift = 1; return (p - shdig) ? (SDL_Scancode)(SDL_SCANCODE_1 + (p - shdig) - 1) : SDL_SCANCODE_0; }
    if ((p = SDL_strchr(plain, c))) return psc[p - plain];
    if ((p = SDL_strchr(shifted, c))) { *shift = 1; return psc[p - shifted]; }
    return SDL_SCANCODE_UNKNOWN;
}

static int open_by_name(const char *want)
{
    DIR *d = opendir("/dev/input");
    struct dirent *e;
    int fd = -1;
    while (d && fd < 0 && (e = readdir(d))) {
        char p[300], name[96] = "";
        int f;
        if (SDL_strncmp(e->d_name, "event", 5)) continue;
        SDL_snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
        f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (f < 0) continue;
        ioctl(f, EVIOCGNAME(sizeof(name)), name);
        if (SDL_strstr(name, want)) fd = f; else close(f);
    }
    if (d) closedir(d);
    return fd;
}

/* the navi mouse only gives relative motion anyway: relative mode is free;
 * warping just moves SDL's idea of the position */
static int e72_relative(SDL_bool enabled) { return 0; }
static void e72_warp(SDL_Window *window, int x, int y) { SDL_SendMouseMotion(window, 0, 0, x, y); }

void OFFSCREEN_InitInput(void)
{
    SDL_Mouse *mouse = SDL_GetMouse();
    mouse->SetRelativeMouseMode = e72_relative;
    mouse->WarpMouse = e72_warp;
    kb = open_by_name("keyboard");
    ms = open_by_name("optical navi");
    pointer = !SDL_getenv("E72_TRACKPAD") || !SDL_strcmp(SDL_getenv("E72_TRACKPAD"), "pointer");
    held = sticky = 0;
    late_n = 0;
    SDL_memset(down_map, 0, sizeof(down_map));
}

void OFFSCREEN_QuitInput(void)
{
    if (kb >= 0) close(kb);
    if (ms >= 0) close(ms);
    kb = ms = -1;
}

static void key(int down, SDL_Scancode sc) { SDL_SendKeyboardKey(down ? SDL_PRESSED : SDL_RELEASED, sc); }
static void wrap(int down, int w);

static void release(int kc)
{
    key(0, down_map[kc].sc);
    wrap(0, down_map[kc].wrap);
    down_map[kc].sc = SDL_SCANCODE_UNKNOWN;
    if (down_map[kc].late) {
        down_map[kc].late = 0;
        late_n--;
    }
}

static void release_late(Uint32 now)
{
    int kc;
    for (kc = 0; late_n > 0 && kc <= KEY_MAX; kc++)
        if (down_map[kc].late && now - down_map[kc].t >= MIN_HOLD) release(kc);
}

static void wrap(int down, int w)
{
    if (w & M_SHIFT) key(down, SDL_SCANCODE_LSHIFT);
    if (w & M_CTRL) key(down, SDL_SCANCODE_LCTRL);
    if (w & M_ALT) key(down, SDL_SCANCODE_LALT);
}

static int mod_of(int kc)
{
    switch (kc) {
    case KEY_LEFTSHIFT: return M_SHIFT;
    case KEY_RIGHTALT: case KEY_RIGHTCTRL: return M_FN;
    case KEY_LEFTCTRL: return M_CTRL;
    case KEY_LEFTALT: return M_ALT;      /* the menu key */
    case KEY_LEFTMETA: return M_SYM;     /* right softkey */
    }
    return 0;
}

static SDL_Scancode mod_sc(int m)
{
    return m == M_SHIFT ? SDL_SCANCODE_LSHIFT : m == M_CTRL ? SDL_SCANCODE_LCTRL : m == M_ALT ? SDL_SCANCODE_LALT : SDL_SCANCODE_UNKNOWN;
}

static void keypad_event(const struct input_event *ev)
{
    int kc = ev->code, m = mod_of(kc), mods, shift = 0, w;
    SDL_Scancode sc = SDL_SCANCODE_UNKNOWN;
    char ch = 0, l;

    if (ev->type == EV_MSC && ev->code == MSC_SCAN) { last_msc = ev->value; return; }
    if (ev->type != EV_KEY || kc > KEY_MAX) return;

    if (m) {
        if (ev->value == 1) { held |= m; mod_alone_key = kc; }
        if (mod_sc(m) != SDL_SCANCODE_UNKNOWN && ev->value != 2) key(ev->value, mod_sc(m));
        if (ev->value == 0) {
            held &= ~m;
            if (mod_alone_key == kc && kc == KEY_RIGHTALT) {
                /* Sym tapped alone: the Menu key (NetSurf: the symbol table), as e72shell's Sym;
                 * held it stays Fn. The Fn key itself still latches */
                key(1, SDL_SCANCODE_MENU);
                key(0, SDL_SCANCODE_MENU);
            } else if (mod_alone_key == kc) sticky ^= m;   /* tapped alone: one-shot */
        }
        return;
    }
    if (ev->value == 0) {   /* release what the press sent */
        if (down_map[kc].sc != SDL_SCANCODE_UNKNOWN && !down_map[kc].late) {
            if (SDL_GetTicks() - down_map[kc].t < MIN_HOLD) {
                down_map[kc].late = 1;
                late_n++;
            } else
                release(kc);
        }
        return;
    }
    if (ev->value == 1 && down_map[kc].late) release(kc);   /* pressed again before its release went out */
    mod_alone_key = 0;
    mods = held | sticky;

    switch (kc) {
    case KEY_ESC: sc = SDL_SCANCODE_ESCAPE; break;
    case KEY_TAB: sc = SDL_SCANCODE_TAB; break;              /* call key */
    case KEY_END: sc = SDL_SCANCODE_DELETE; break;            /* red key (held: e72shell closes) */
    case KEY_BACKSPACE: sc = (mods & M_FN) ? SDL_SCANCODE_DELETE : SDL_SCANCODE_BACKSPACE; break;
    case KEY_ENTER:
        if (last_msc == NAVI_SCAN && ms >= 0 && pointer) return;   /* the navi centre = mouse button */
        sc = SDL_SCANCODE_RETURN; break;
    case KEY_UP: sc = (mods & M_FN) ? SDL_SCANCODE_PAGEUP : SDL_SCANCODE_UP; break;
    case KEY_DOWN: sc = (mods & M_FN) ? SDL_SCANCODE_PAGEDOWN : SDL_SCANCODE_DOWN; break;
    case KEY_LEFT: sc = (mods & M_FN) ? SDL_SCANCODE_HOME : SDL_SCANCODE_LEFT; break;
    case KEY_RIGHT: sc = (mods & M_FN) ? SDL_SCANCODE_END : SDL_SCANCODE_RIGHT; break;
    case KEY_SPACE: ch = ' '; break;
    case KEY_SEMICOLON: ch = (mods & M_FN) ? '\\' : (mods & M_SYM) ? '|' : (mods & M_SHIFT) ? ':' : ';'; break;
    case KEY_APOSTROPHE: ch = (mods & M_FN) ? '@' : (mods & M_SYM) ? '`' : (mods & M_SHIFT) ? '"' : '\''; break;
    case KEY_COMMA: ch = (mods & M_FN) ? '/' : (mods & M_SYM) ? '[' : (mods & M_SHIFT) ? '<' : ','; break;
    case KEY_DOT: ch = (mods & M_FN) ? '?' : (mods & M_SYM) ? ']' : (mods & M_SHIFT) ? '>' : '.'; break;
    default:
        if (kc >= KEY_F1 && kc <= KEY_F8) { sc = (SDL_Scancode)(SDL_SCANCODE_F1 + (kc - KEY_F1)); break; }
        l = letter_of(kc);
        if (!l) return;
        ch = (mods & M_FN) ? fn_char(l) : (mods & M_SYM) ? sym_char(l) : (mods & M_SHIFT) ? (char)(l - 32) : l;
    }
    if (ch) sc = pc_key(ch, &shift);
    if (sc == SDL_SCANCODE_UNKNOWN) return;
    /* the wrappers the app does not see held already */
    w = 0;
    if (ch && shift && !(held & M_SHIFT)) w |= M_SHIFT;
    if (ch && !shift && (sticky & M_SHIFT) && !(held & M_SHIFT) && !(ch >= 'A' && ch <= 'Z')) w |= 0;
    /* a one-shot Shift before Space stays Shift+Space: the layout switch (e72shell, NetSurf) */
    if (ch == ' ' && (sticky & M_SHIFT) && !(held & M_SHIFT)) w |= M_SHIFT;
    if (!ch && (sticky & M_SHIFT) && !(held & M_SHIFT)) w |= M_SHIFT;   /* Shift+arrow etc. */
    if ((sticky & M_CTRL) && !(held & M_CTRL)) w |= M_CTRL;
    if ((sticky & M_ALT) && !(held & M_ALT)) w |= M_ALT;
    if (ev->value == 1) {
        wrap(1, w);
        down_map[kc].sc = sc;
        down_map[kc].wrap = w;
        down_map[kc].t = SDL_GetTicks();
        sticky = 0;
    }
    key(1, sc);   /* autorepeat (value 2) repeats the key */
    if (ch && ev->value == 1 && !(mods & (M_CTRL | M_ALT)) && SDL_EventState(SDL_TEXTINPUT, SDL_QUERY)) {
        char t[2] = { ch, 0 };
        SDL_SendKeyboardText(t);
    }
}

static void mouse_event(const struct input_event *ev)
{
    if (ev->type == EV_REL && ev->code == REL_X) rdx += ev->value;
    else if (ev->type == EV_REL && ev->code == REL_Y) rdy += ev->value;
    else if (ev->type == EV_KEY && (ev->code == KEY_UP || ev->code == KEY_DOWN || ev->code == KEY_LEFT || ev->code == KEY_RIGHT))
        keypad_event(ev);   /* arrows mode: a slide is an arrow key (with Fn held or one-shot: PgUp/PgDn...) */
    else if (ev->type == EV_KEY && ev->code == BTN_LEFT && e72fb.window)
        SDL_SendMouseButton(e72fb.window, 0, ev->value ? SDL_PRESSED : SDL_RELEASED, SDL_BUTTON_LEFT);
    else if (ev->type == EV_SYN && (rdx || rdy) && e72fb.window) {
        SDL_SendMouseMotion(e72fb.window, 0, 1, (int)(rdx * e72fb.sx), (int)(rdy * e72fb.sy));
        rdx = rdy = 0;
    }
}

void OFFSCREEN_PumpEvents(_THIS)
{
    struct input_event ev[32];
    ssize_t n;
    int i;
    Uint32 now = SDL_GetTicks();
    /* the navi mouse may show up after the app (or never: then Enter is Enter) */
    if (ms < 0 && now - last_scan_time > 2000) {
        last_scan_time = now;
        ms = open_by_name("optical navi");
    }
    if (late_n) release_late(now);
    while (kb >= 0 && (n = read(kb, ev, sizeof(ev))) > 0)
        for (i = 0; i < (int)(n / sizeof(ev[0])); i++) keypad_event(&ev[i]);
    while (ms >= 0 && (n = read(ms, ev, sizeof(ev))) > 0)
        for (i = 0; i < (int)(n / sizeof(ev[0])); i++) mouse_event(&ev[i]);
}

#endif
