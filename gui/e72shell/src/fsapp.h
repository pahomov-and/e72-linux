/* SPDX-License-Identifier: MIT */
/* Full-screen programs inside e72shell (`e72shell --camera`, `--gallery`): what they share. The shell steps aside
 * while one runs (task.c); the program has an LVGL display of its own that draws straight into the framebuffer,
 * reads the keypad's evdev node itself (no grab: e72-lights reads it too) and finishes on SIGTERM (the red key
 * held). During a call the shell stops the program's process group and puts its picture back before SIGCONT. */
#ifndef E72_FSAPP_H
#define E72_FSAPP_H
#include "shell.h"
#include <linux/input.h>
#include <signal.h>

extern volatile sig_atomic_t fsapp_quit;	/* SIGTERM, SIGINT, SIGHUP, or the program's own exit key */
extern volatile sig_atomic_t fsapp_resumed;	/* SIGCONT: the shell had stopped us (a call, the background) */

/* signals, LVGL with its tick, the display, fonts, the interface language, the keypad */
void fsapp_init(void);
uint32_t fsapp_tick(void);	/* ms, monotonic */
int fsapp_keypad(void);		/* the keypad's fd for poll(), -1: none */
bool fsapp_read(struct input_event * ev);	/* the keypad's next event, without waiting */
/* the trackpad's arrow keys: the uinput device the shell makes for a shortcut with X-E72-Trackpad=arrows (it may
 * appear a moment after the start, so this is tried again while it returns -1) */
int fsapp_navi_open(void);
void fsapp_wake_lights(void);	/* the screen light stays on (it dims after 15 s without a key) */

/* a black box (no border, no padding, not scrollable) and a label */
lv_obj_t * fsapp_box(lv_obj_t * parent, int x, int y, int w, int h, lv_opa_t opa);
lv_obj_t * fsapp_label(lv_obj_t * parent, const lv_font_t * f, lv_color_t c);
/* a full-screen message (title, details, "Esc: close") until Esc, End or a signal */
void fsapp_error(const char * title, const char * msg);

/* where photos (video false) or videos go: on the card's data partition when it is mounted (p3, exFAT, /data, see
 * E:\linux\boot.sh), else on Symbian's E: (/card): "<root>/Images", "<root>/Videos" */
const char * fsapp_media_dir(bool video);

#endif
