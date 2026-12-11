/* SPDX-License-Identifier: MIT */
/* e72shell: LVGL desktop for the Nokia E72 (320x240, keyboard only). */
#ifndef E72SHELL_H
#define E72SHELL_H
#include <stdint.h>
#include <stdbool.h>
#include "lvgl/lvgl.h"

/* interface language (i18n.c): wrap every user-visible English string, tr() translates */
const char * tr(const char * s) __attribute__((format_arg(1)));   /* i18n.c */
void i18n_init(void);                 /* the language from /etc/e72-lang.conf, its catalog */
const char * i18n_lang(void);         /* "en", "uk" */
const char * i18n_name(void);         /* its name in itself, from the catalog ("@language") */
void i18n_set(const char * lang);     /* switch, save; screens redraw on their next draw */
/* fonts.c: Montserrat with Cyrillic (tiny_ttf), LVGL symbols through the built-in fallback */
extern const lv_font_t * font_12, * font_14, * font_20, * font_24;
void fonts_init(void);
/* tr() for a label that may start with an LV_SYMBOL: the result is s or buf */
const char * tr_label(const char * s, char * buf, size_t n);
#define _(s) tr(s)

#define SCR_W 320
#define SCR_H 240
#define BAR_H 18   /* status bar */
#define HINT_H 16  /* bottom hint line */

/* ---- keyboard (kbd.c) ---- */
enum { MOD_SHIFT = 1, MOD_FN = 2, MOD_CTRL = 4, MOD_ALT = 8, MOD_SYM2 = 16 };
/* codes: LV_KEY_* (UP DOWN LEFT RIGHT ESC DEL BACKSPACE ENTER HOME END), '\t',
 * printable unicode, or one of these private ones */
enum {
	K_PGUP = 0xE000, K_PGDN, K_MENU,
	K_CLOSE,   /* red key held: close the current app */
	K_VOLUP, K_VOLDN, K_VOICE,   /* the side keys (voice = mute) */
	K_BLANK,   /* the key with no Latin letter on it (Cyrillic б), reported as KEY_F7 */
	K_SYM,     /* the Sym key tapped alone (KEY_RIGHTALT; held with a key it is Fn): the symbol table */
	K_F1 = 0xE010, /* .. K_F1+7: the one-touch keys */
};
typedef struct {
	uint32_t code;   /* after the layer (Shift/Fn/Sym2) is applied */
	uint8_t mods;    /* modifiers in effect (sticky or held) */
	uint16_t raw;    /* linux keycode */
	uint16_t scan;   /* keypad matrix scan code (MSC_SCAN); the navi centre is NAVI_SCAN */
	uint8_t repeat;  /* 1 = autorepeat of a held key (the first one ~250 ms after the press) */
} kev_t;
#define NAVI_SCAN 60   /* row 7 col 4 in e72.dts (row_shift 3); the keyboard's Enter is 42 */
int kbd_open(void);              /* finds the keypad, K_OFF on the tty */
void kbd_close(void);
bool kbd_poll(kev_t * ev);       /* non-blocking */
int kbd_fd(void);
void kbd_clear_sticky(void);    /* drop pending one-shot modifiers */
bool kbd_any_held(void);         /* a key of the keypad is down now (EVIOCGKEY) */
void kbd_tty_restore(void);      /* text mode + the old kbd mode, at exit */

/* ---- apps (apps.c): .desktop shortcuts ---- */
typedef struct {
	char id[64];       /* file name without .desktop */
	char name[48];
	char exec[256];
	char icon[48];
	char builtin[16];  /* X-E72-Builtin */
	char cwd[128];
	bool terminal;
	int trackpad;      /* X-E72-Trackpad: OFN_* or -1 = the desktop's */
	int font;          /* X-E72-Font (terminal apps): index, -1 = the default */
	char folder[16];   /* from Categories: "Games" for Game; "" = the top level */
	int cpu;           /* X-E72-CPU: CPU_* or -1 = the desktop's */
	bool screen_on;    /* X-E72-Screen=on: the screen does not dim while the program is in front (navigation) */
} app_t;
int apps_load(app_t ** out);     /* returns count, sorted (home.conf order, then name) */
const char * apps_symbol(const char * icon);

/* ---- status bar (status.c) ---- */
void status_create(lv_obj_t * parent);
void status_set_title(const char * t);

/* ---- volume (volume.c): side keys, /etc/e72-volume, ALSA mixer if any ---- */
void volume_init(void);
void volume_status(lv_obj_t * bar);              /* the speaker icon in the bar */
bool volume_key(const kev_t * ev, bool osd);     /* true = a side key, handled */
int volume_level(void);

/* ---- home screen (home.c) ---- */
void home_create(lv_obj_t * parent);
void home_key(const kev_t * ev);
void home_reload(void);

/* ---- pop-up menu (menu.c); '&' in a text marks its letter hotkey ---- */
#define MENU_MAX 10
typedef void (*menu_cb_t)(int index);
void menu_open(const char * const * text, int n, menu_cb_t on_select);
bool menu_active(void);
void menu_key(const kev_t * ev);
void menu_close(void);

/* ---- terminal (term.c) ---- */
#include <poll.h>
void term_init(lv_obj_t * scr);
bool term_new(const char * title, const char * cmd, const char * cwd, int trackpad, int font, int cpu); /* cmd NULL = login shell; cpu: CPU_* or -1 */
int term_font_index(const char * name);   /* "4x6" ... -> index, -1 */
void term_open(void);            /* show the terminal; a first tab if there is none */
void term_key(const kev_t * ev);
void term_show(bool on);
int term_count(void);
void term_mark_game(void);       /* the tab just made runs a game: stopped during a call */
void term_pause_games(bool on);  /* the call screen is up: stop / continue the games in tabs */
int term_current(void);          /* the shown (or last shown) tab */
const char * term_title(int i);
void term_open_tab(int i);
int term_pollfds(struct pollfd * p, int max);
void term_io(void);              /* read every pty, render the visible tab */

/* ---- main.c ---- */
enum { APP_HOME, APP_TERM, APP_WIFI, APP_SETTINGS, APP_SOUND, APP_SMS, APP_PHONE, APP_GPS };
void shell_hint(const char * text);   /* bottom line; NULL hides it */

/* ---- Wi-Fi manager (wifi.c) ---- */
#define WIFI_HINT "Enter: connect  r: scan  Call: details  Menu: more"
void wifi_init(lv_obj_t * parent);
void wifi_show(bool on);
void wifi_key(const kev_t * ev);
int wifi_pollfd(struct pollfd * p);
void wifi_io(void);
int wifi_signal(int * dbm);
bool wifi_powered(void);            /* Settings: the Wi-Fi switch */
bool wifi_power(bool on);

/* ---- optical navi / trackpad (ofn.c) ---- */
enum { OFN_ARROWS, OFN_POINTER, OFN_OFF };
void ofn_init(lv_obj_t * scr);
bool ofn_present(void);
int ofn_mode(void);
void ofn_set_mode(int m);
bool ofn_click(bool down);
int ofn_pollfd(struct pollfd * p);
int ofn_idle_ms(void);
void ofn_io(void (*key)(uint32_t code));
void ofn_set_active(int m);
int ofn_speed(void);                 /* 1..5 */
void ofn_set_speed(int s);          /* the running app's mode, -1 = desktop's */
bool ofn_uinput_open(void);          /* virtual mouse for a full-screen app */
void ofn_uinput_close(void);          /* destroys it */
void ofn_uinput_park(void);           /* keeps it for an app in the background, the trackpad to the shell */
void ofn_uinput_button(bool down);

/* ---- sound test (sound.c): the modem DSP tone generator ---- */
void sound_init(lv_obj_t * parent);
void sound_show(bool on);
void sound_key(const kev_t * ev);

/* ---- text input (input.c): layout EN/UK, holding a key for related characters, the Sym table ---- */
typedef struct {
	void (*put)(const char * utf8);   /* insert at the cursor */
	void (*back)(void);               /* delete the character before the cursor */
	bool latin;                       /* a password, an APN: Latin layout and ASCII symbols only */
} input_field_t;
bool input_key(const kev_t * ev, const input_field_t * f);   /* true = used (typed, a pop-up) */
bool input_active(void);   /* a pop-up is open */
void input_cancel(void);   /* close the pop-ups (leaving the field) */
bool input_uk(void);
void input_set_uk(bool on);
void status_layout(bool uk);   /* status.c: "UK" in the bar */

/* ---- Messages (sms.c): SMS through e72-phoned ---- */
void sms_init(lv_obj_t * parent);
void sms_show(bool on);
void sms_key(const kev_t * ev);
void sms_compose(const char * to);   /* the editor with this recipient */

/* ---- Phone (phone.c): the call screen, dial pad, call log, contacts through e72-phoned ---- */
void phone_init(lv_obj_t * parent);
void phone_show(bool on);
void phone_key(const kev_t * ev);
bool phone_call_key(const kev_t * ev);   /* the call screen's keys: true = taken */
bool phone_call_unhide(void);            /* the Call key with a hidden call screen */
bool phone_in_call(void);                /* ringing, dialing or talking */
bool phone_call_hidden(void);
int phone_missed(void);                  /* missed calls not seen yet */
void phone_open_log(void);
const char * phone_name(const char * number);   /* the contact's name, NULL */
bool phone_call_screen(void);            /* the call screen is wanted now (ringing, dialing, talking, ended) */
void phone_poll(void);                   /* the call state without LVGL's timers (a full-screen program) */
void phone_vibrate(int ms);              /* a short buzz through e72-phoned */

/* ---- the clock's source (timesrc.c): /etc/e72-time.conf, NTP, the last sync ---- */
enum { TS_AUTO, TS_NTP, TS_GPS, TS_NETWORK, TS_SYMBIAN, TS_N };
void timesrc_init(void);
int timesrc_get(void);
void timesrc_set(int s);
const char * timesrc_name(int s);    /* "auto", "NTP", "GPS", "network", "Symbian" */
void timesrc_last(char * b, size_t n);   /* "NTP 10:21", "" */
void timesrc_note(const char * src);     /* the clock was just set: "manual", "ntp" */
void timesrc_ntp(bool by_user);          /* by_user: toasts */
bool timesrc_ntp_running(void);

/* ---- GPS and location (gps.c): the screen, and the switches, through the service e72-gps -d ---- */
enum { GO_WIFI, GO_CELL, GO_ONLINE };
void gps_init(lv_obj_t * parent);    /* starts the service when location is on */
void gps_show(bool on);
void gps_key(const kev_t * ev);
bool gps_loc_enabled(void);          /* location (/etc/e72-location.conf LOCATION) */
void gps_loc_enable(bool on);
bool gps_enabled(void);              /* the GPS receiver (GPS); on turns location on */
void gps_enable(bool on);
bool gps_opt(int o);                 /* GO_*: Wi-Fi, cell, online positioning */
void gps_opt_set(int o, bool on);
int gps_interval(void);              /* seconds between reports */
void gps_set_interval(int s);
const char * gps_token(void);        /* OpenCellID */
void gps_set_token(const char * t);
void gps_web(void);                  /* opencellid.org in the browser */
int gps_netloc_db(void);             /* cells in the OpenCellID database, -1 = none */
void gps_db_update(void);            /* download it now (e72-cellpos fetch) */
bool gps_db_running(void);
void gps_learned(int * cells, int * aps);   /* what the phone located itself */
int gps_indicator(void);             /* -1 off, 0 no position, 1 GPS, 2 receiver fails, 3 Wi-Fi/online, 4 cell/estimated */
const char * gps_summary(void);      /* the position's source and accuracy, "" = off */
const char * gps_receiver_summary(void);   /* the receiver's state, "" = off */

/* ---- full-screen programs (task.c): a call over them, the background, the switcher ---- */
void task_run(const app_t * a);          /* run it (or bring it back from the background) until it leaves */
bool task_switcher(int app);             /* one-touch key on a shell screen (APP_*): go / the list; false = nowhere to go */
void task_reap(void);                    /* drop programs in the background that died */
void task_end_all(void);                 /* the shell quits */
char kbd_letter(int raw);      /* kbd.c: the letter on a key, 0 = not a letter key */
char kbd_fn_char(int raw);     /* kbd.c: its Fn character */

/* ---- CPU frequency (cpu.c): the desktop's mode and the per-program one (X-E72-CPU) ---- */
enum { CPU_KEEP, CPU_AUTO, CPU_LOW, CPU_MID, CPU_HIGH, CPU_NMODES };
void cpu_init(void);
bool cpu_present(void);
int cpu_mode_parse(const char * s);   /* -1 = unknown */
const char * cpu_mode_name(int m);
void cpu_set_active(int m);           /* -1 = the desktop's mode */
int cpu_default(void);
void cpu_set_default(int m);          /* Settings: saved to /etc/e72-cpu.conf */
int cpu_mhz(void);

/* ---- settings (settings.c) ---- */
void settings_init(lv_obj_t * parent);
void settings_show(bool on);
void settings_key(const kev_t * ev);
void shell_show(int app);
void shell_back(void);
int cell_peek(int * signal, int * gen);   /* cell.c: last values, -1 = no modem runtime */   /* Esc from a built-in screen: where it was opened from */
void home_show(bool on);
void shell_toast(const char * fmt, ...);
/* light up the screen and keyboard as a key press would (e72-lights reads the injected scan code) */
void shell_wake_lights(void);
void shell_launch(const app_t * a);
void shell_quit(void);
void shell_restart_into_linux(void);   /* home.c: autoboot-once + reboot, back in Linux */
bool shell_quitting(void);
extern lv_obj_t * g_body;   /* area between the bars */

/* colours */
#define C_BG      lv_color_hex(0x101418)
#define C_BAR     lv_color_hex(0x1c232b)
#define C_TEXT    lv_color_hex(0xe6e9ec)
#define C_DIM     lv_color_hex(0x7d8790)
#define C_ACCENT  lv_color_hex(0x2a7fff)
#define C_OK      lv_color_hex(0x3cc36a)
#define C_WARN    lv_color_hex(0xe8a33c)

#endif
