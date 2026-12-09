/* SPDX-License-Identifier: MIT */
/* E72 keypad over evdev: own layout (the console one is e72-kmap.py upstream),
 * one-shot ("sticky") modifiers. No EVIOCGRAB: e72-lights reads the same device
 * for the backlight; instead the tty's keyboard is set to K_OFF, so the
 * console shell on tty1 gets nothing while the shell runs. */
#include "shell.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fd = -1, tty = -1, old_kbmode = -1;
static uint8_t held, sticky;       /* MOD_* */
static bool mod_alone;             /* a modifier went down with no key after it */
static int last_mod_raw;
static double end_down;
static int last_scan;
static bool end_fired;

static const char ROWS[128] = {
	[16] = 'q', [17] = 'w', [18] = 'e', [19] = 'r', [20] = 't', [21] = 'y', [22] = 'u', [23] = 'i',
	[24] = 'o', [25] = 'p', [30] = 'a', [31] = 's', [32] = 'd', [33] = 'f', [34] = 'g', [35] = 'h',
	[36] = 'j', [37] = 'k', [38] = 'l', [44] = 'z', [45] = 'x', [46] = 'c', [47] = 'v', [48] = 'b',
	[49] = 'n', [50] = 'm',
};
static char fn_letter(char c) {
	/* as e72-kmap.py FN_L */
	switch(c) {
	case 'q': return '!'; case 'w': return '@'; case 'e': return '|'; case 'r': return '1';
	case 't': return '2'; case 'y': return '3'; case 'u': return '*'; case 'i': return '+';
	case 'o': return '='; case 'p': return '-'; case 'a': return '~'; case 's': return '$';
	case 'd': return '%'; case 'f': return '4'; case 'g': return '5'; case 'h': return '6';
	case 'j': return '#'; case 'k': return '('; case 'l': return ')'; case 'z': return '<';
	case 'x': return '>'; case 'c': return '&'; case 'v': return '7'; case 'b': return '8';
	case 'n': return '9'; case 'm': return '0';
	}
	return c;
}
static char sym2_letter(char c) {
	switch(c) {
	case 'q': return '`'; case 'w': return '^'; case 'e': return '_'; case 'r': return '[';
	case 't': return ']'; case 'y': return '{'; case 'u': return '}'; case 'i': return '_';
	case 'o': return '\\'; case 'p': return '/'; case 'a': return '"'; case 's': return '\'';
	case 'd': return ':'; case 'f': return ';'; case 'g': return '?'; case 'h': return '!';
	case 'j': return '='; case 'k': return '+'; case 'l': return '-'; case 'z': return '<';
	case 'x': return '>'; case 'c': return '|'; case 'v': return '&'; case 'b': return '%';
	case 'n': return '$'; case 'm': return '#';
	}
	return c;
}

/* for text fields with their own layout (sms.c): the letter on a key, its Fn character; 0 = none */
char kbd_letter(int raw) { return raw >= 0 && raw < 128 ? ROWS[raw] : 0; }
char kbd_fn_char(int raw) { char c = kbd_letter(raw); return c ? fn_letter(c) : 0; }

static int mod_of(int kc) {
	switch(kc) {
	case KEY_LEFTSHIFT: return MOD_SHIFT;
	case KEY_RIGHTALT: case KEY_RIGHTCTRL: return MOD_FN;
	case KEY_LEFTCTRL: return MOD_CTRL;
	case KEY_LEFTALT: return MOD_ALT;     /* the menu key */
	case KEY_LEFTMETA: return MOD_SYM2;   /* right softkey */
	}
	return 0;
}

/* the side keys: KEY_VOLUME* / KEY_VOICECOMMAND (e72.dts patch 0006); older
 * device trees report them as F1 / F3 / F8, told apart by the matrix scan */
static uint32_t side_key(int kc, int scan) {
	if(kc == KEY_VOLUMEUP || (kc == KEY_F1 && scan == 35)) return K_VOLUP;
	if(kc == KEY_VOLUMEDOWN || (kc == KEY_F3 && scan == 46)) return K_VOLDN;
	if(kc == KEY_VOICECOMMAND || (kc == KEY_F8 && scan == 62)) return K_VOICE;
	return 0;
}

/* keycode + modifiers -> code (0 = nothing) */
static uint32_t translate(int kc, uint8_t m) {
	if(m & MOD_FN) {
		switch(kc) {
		case KEY_UP: return K_PGUP;
		case KEY_DOWN: return K_PGDN;
		case KEY_LEFT: return LV_KEY_HOME;
		case KEY_RIGHT: return LV_KEY_END;
		case KEY_BACKSPACE: return LV_KEY_DEL;
		}
	}
	switch(kc) {
	case KEY_ESC: return LV_KEY_ESC;          /* left softkey */
	case KEY_TAB: return '\t';                /* call key */
	case KEY_END: return LV_KEY_DEL;          /* end key */
	case KEY_ENTER: return LV_KEY_ENTER;      /* enter + navi centre */
	case KEY_BACKSPACE: return LV_KEY_BACKSPACE;
	case KEY_UP: return LV_KEY_UP;
	case KEY_DOWN: return LV_KEY_DOWN;
	case KEY_LEFT: return LV_KEY_LEFT;
	case KEY_RIGHT: return LV_KEY_RIGHT;
	case KEY_SPACE: return (m & MOD_FN) ? '\t' : ' ';
	}
	if(kc == KEY_F7) return K_BLANK;   /* not a one-touch key: the letter key printed only with б */
	if(kc >= KEY_F1 && kc <= KEY_F8) return K_F1 + (kc - KEY_F1);
	if(kc < 128 && ROWS[kc]) {
		char c = ROWS[kc];
		if(m & MOD_FN) return (uint8_t)fn_letter(c);
		if(m & MOD_SYM2) return (uint8_t)sym2_letter(c);
		return (m & MOD_SHIFT) ? (uint32_t)(c - 32) : (uint32_t)c;
	}
	switch(kc) {   /* ; ' , . */
	case KEY_SEMICOLON: return (m & MOD_FN) ? '\\' : (m & MOD_SYM2) ? '|' : (m & MOD_SHIFT) ? ':' : ';';
	case KEY_APOSTROPHE: return (m & MOD_FN) ? '@' : (m & MOD_SYM2) ? '`' : (m & MOD_SHIFT) ? '"' : '\'';
	case KEY_COMMA: return (m & MOD_FN) ? '/' : (m & MOD_SYM2) ? '[' : (m & MOD_SHIFT) ? '<' : ',';
	case KEY_DOT: return (m & MOD_FN) ? '?' : (m & MOD_SYM2) ? ']' : (m & MOD_SHIFT) ? '>' : '.';
	}
	return 0;
}

static int find_keypad(char * path, size_t n) {
	const char * env = getenv("E72_KBD");
	if(env) { snprintf(path, n, "%s", env); return 0; }
	DIR * d = opendir("/sys/class/input");
	struct dirent * e;
	int found = -1;
	while(d && (e = readdir(d))) {
		if(strncmp(e->d_name, "event", 5)) continue;
		char p[320], name[128] = "";
		snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(!f) continue;
		if(fgets(name, sizeof(name), f) && strstr(name, "keyboard")) {
			snprintf(path, n, "/dev/input/%s", e->d_name);
			found = 0;
		}
		fclose(f);
		if(!found) break;
	}
	if(d) closedir(d);
	if(found) snprintf(path, n, "/dev/input/event1");
	return 0;
}

int kbd_open(void) {
	char path[64];
	find_keypad(path, sizeof(path));
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if(fd < 0) { fprintf(stderr, "e72shell: %s: %s\n", path, strerror(errno)); return -1; }
	held = sticky = 0;
	if(tty < 0) {
		tty = open("/dev/tty1", O_RDWR | O_CLOEXEC);
		if(tty < 0) tty = open("/dev/tty0", O_RDWR | O_CLOEXEC);
		if(tty >= 0) {
			ioctl(tty, KDGKBMODE, &old_kbmode);
			if(old_kbmode == K_OFF) old_kbmode = K_UNICODE;   /* left over by a killed shell */
			ioctl(tty, KDSKBMODE, K_OFF);      /* keys no longer reach the console */
			ioctl(tty, KDSETMODE, KD_GRAPHICS); /* fbcon stops drawing (cursor, printk) */
		}
	}
	return 0;
}

void kbd_close(void) {
	if(fd >= 0) close(fd);
	fd = -1;
}

void kbd_tty_restore(void) {
	if(tty < 0) return;
	ioctl(tty, KDSETMODE, KD_TEXT);
	if(old_kbmode >= 0) ioctl(tty, KDSKBMODE, old_kbmode);
	close(tty);
	tty = -1;
}

int kbd_fd(void) { return fd; }

bool kbd_poll(kev_t * ev) {
	struct input_event ie;
	ev->repeat = 0;
	while(fd >= 0 && read(fd, &ie, sizeof(ie)) == sizeof(ie)) {
		if(ie.type == EV_MSC && ie.code == MSC_SCAN) { last_scan = ie.value; continue; }
		if(ie.type != EV_KEY) continue;
		int kc = ie.code, m = mod_of(kc);
		if(m) {
			if(ie.value == 1) { held |= m; mod_alone = true; last_mod_raw = kc; }
			else if(ie.value == 0) {
				held &= ~m;
				if(mod_alone && last_mod_raw == kc) {
					/* tapped alone: one-shot for the next key; tap again = cancel. The Sym key
					 * (KEY_RIGHTALT) tapped alone opens the symbol table instead; held with a key
					 * it is Fn, as the Fn key (KEY_RIGHTCTRL) */
					if(kc == KEY_RIGHTALT) {
						ev->code = K_SYM; ev->mods = 0; ev->raw = kc; ev->scan = last_scan;
						return true;
					}
					sticky ^= m;
					if(kc == KEY_LEFTALT) {   /* the menu key also opens menus */
						ev->code = K_MENU; ev->mods = 0; ev->raw = kc; ev->scan = last_scan;
						return true;
					}
				}
			}
			continue;
		}
		/* the red (end) key: a short press = Delete (on release), held 0.7 s =
		 * K_CLOSE, "close this app", the same in every app (like Symbian) */
		if(kc == KEY_END && !(held & MOD_FN)) {
			double now = ie.input_event_sec + ie.input_event_usec / 1e6;
			if(ie.value == 1) { end_down = now; end_fired = false; mod_alone = false; continue; }
			if(ie.value == 2) {
				if(end_fired || now - end_down < 0.7) continue;
				end_fired = true;
				sticky = 0;
				ev->code = K_CLOSE; ev->mods = 0; ev->raw = kc; ev->scan = last_scan;
				return true;
			}
			if(end_fired) continue;   /* release after the long press */
			ev->code = LV_KEY_DEL; ev->mods = held | sticky; ev->raw = kc; ev->scan = last_scan;
			sticky = 0;
			return true;
		}
		if(ie.value == 0) continue;           /* release */
		mod_alone = false;
		uint32_t side = side_key(kc, last_scan);
		if(side) {   /* modifiers stay pending; mute only on the press */
			if(side == K_VOICE && ie.value != 1) continue;
			ev->code = side; ev->mods = 0; ev->raw = kc; ev->scan = last_scan;
			return true;
		}
		uint8_t mods = held | sticky;
		uint32_t c = translate(kc, mods);
		if(ie.value == 1) sticky = 0;         /* one-shot used (not by autorepeat) */
		if(!c) continue;
		ev->code = c; ev->mods = mods; ev->raw = kc; ev->scan = last_scan; ev->repeat = ie.value == 2;
		return true;
	}
	return false;
}

void kbd_clear_sticky(void) { sticky = 0; }

bool kbd_any_held(void) {
	uint8_t k[KEY_MAX / 8 + 1];
	memset(k, 0, sizeof(k));
	if(fd < 0 || ioctl(fd, EVIOCGKEY(sizeof(k)), k) < 0) return false;
	for(size_t i = 0; i < sizeof(k); i++) if(k[i]) return true;
	return false;
}

/* `e72shell --reset-tty`: the console back after a killed shell (text mode, keys) */
int kbd_reset_tty(void) {
	int t = open("/dev/tty1", O_RDWR | O_CLOEXEC);
	if(t < 0) return 1;
	ioctl(t, KDSKBMODE, K_UNICODE);
	ioctl(t, KDSETMODE, KD_TEXT);
	close(t);
	return 0;
}
