/* SPDX-License-Identifier: MIT */
/* Sketch: a tiny full-screen drawing app, `e72shell --sketch`. It is the test
 * of the trackpad-as-mouse path: e72shell runs it like any other program and
 * hands it the optical navi as a uinput mouse ("E72 optical navi"); this reads
 * that evdev device like a normal app would.
 *   navi centre / mouse button: pen down / up     c: clear     Esc: quit */
#include "shell.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static uint32_t * buf;
static lv_obj_t * canvas, * cur, * info;
static int x = SCR_W / 2, y = SCR_H / 2, lx, ly;
static bool pen;
static uint32_t color = 0xffffff;

static uint32_t tick(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static int find_mouse(void) {
	DIR * d = opendir("/dev/input");
	struct dirent * e;
	int fd = -1;
	while(d && fd < 0 && (e = readdir(d))) {
		if(strncmp(e->d_name, "event", 5)) continue;
		char p[64], name[64] = "";
		snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
		int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if(f < 0) continue;
		ioctl(f, EVIOCGNAME(sizeof(name)), name);
		if(strstr(name, "optical navi")) fd = f; else close(f);
	}
	if(d) closedir(d);
	return fd;
}

static void dot(int cx, int cy) {
	for(int j = -1; j <= 1; j++)
		for(int i = -1; i <= 1; i++) {
			int px = cx + i, py = cy + j;
			if(px >= 0 && px < SCR_W && py >= 0 && py < SCR_H) buf[py * SCR_W + px] = 0xff000000u | color;
		}
}

static void line(int x0, int y0, int x1, int y1) {
	int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx + dy;
	for(;;) {
		dot(x0, y0);
		if(x0 == x1 && y0 == y1) break;
		int e2 = 2 * err;
		if(e2 >= dy) { err += dy; x0 += sx; }
		if(e2 <= dx) { err += dx; y0 += sy; }
	}
	lv_obj_invalidate(canvas);
}

static void clear(void) {
	for(int i = 0; i < SCR_W * SCR_H; i++) buf[i] = 0xff000000u | 0x101418;
	lv_obj_invalidate(canvas);
}

static void status(void) {
	lv_label_set_text_fmt(info, _("Sketch  pen %s   Navi: pen  c: clear  r g b w: colour  Esc: quit"), pen ? _("DOWN") : _("up"));
}

int sketch_main(void) {
	lv_init();
	lv_tick_set_cb(tick);
	lv_display_t * disp = lv_linux_fbdev_create();
	lv_linux_fbdev_set_file(disp, getenv("LV_FB") ? getenv("LV_FB") : "/dev/fb0");
	int mouse = find_mouse();
	int kbd = -1;
	{   /* keys: read the keypad directly (no tty changes: the shell owns them) */
		DIR * d = opendir("/sys/class/input");
		struct dirent * e;
		while(d && (e = readdir(d))) {
			char p[300], n[64] = "";
			snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", e->d_name);
			FILE * f = strncmp(e->d_name, "event", 5) ? NULL : fopen(p, "r");
			if(f) { if(fgets(n, sizeof(n), f) && strstr(n, "keyboard")) { snprintf(p, sizeof(p), "/dev/input/%s", e->d_name); kbd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC); } fclose(f); }
		}
		if(d) closedir(d);
	}
	buf = malloc(SCR_W * SCR_H * 4);
	canvas = lv_canvas_create(lv_screen_active());
	lv_canvas_set_buffer(canvas, buf, SCR_W, SCR_H, LV_COLOR_FORMAT_XRGB8888);
	clear();
	info = lv_label_create(lv_screen_active());
	lv_obj_set_style_text_color(info, lv_color_hex(0x7d8790), 0);
	lv_obj_set_style_text_font(info, font_12, 0);
	lv_obj_set_pos(info, 2, 2);
	cur = lv_label_create(lv_layer_top());
	lv_label_set_text(cur, "+");
	lv_obj_set_style_text_color(cur, lv_color_hex(0x2a7fff), 0);
	if(mouse < 0) lv_label_set_text(info, _("no mouse: run it from the shell (Sketch shortcut)   Esc: quit"));
	else status();
	lx = x; ly = y;
	bool quit = false;
	while(!quit) {
		struct input_event ev;
		while(mouse >= 0 && read(mouse, &ev, sizeof(ev)) == sizeof(ev)) {
			if(ev.type == EV_REL && ev.code == REL_X) x += ev.value;
			else if(ev.type == EV_REL && ev.code == REL_Y) y += ev.value;
			else if(ev.type == EV_KEY && ev.code == BTN_LEFT && ev.value == 1) { pen = !pen; status(); lx = x; ly = y; }
			else if(ev.type == EV_SYN) {
				if(x < 0) x = 0;
				if(x >= SCR_W) x = SCR_W - 1;
				if(y < 0) y = 0;
				if(y >= SCR_H) y = SCR_H - 1;
				if(pen) line(lx, ly, x, y);
				lx = x; ly = y;
				lv_obj_set_pos(cur, x - 4, y - 8);
			}
		}
		while(kbd >= 0 && read(kbd, &ev, sizeof(ev)) == sizeof(ev)) {
			if(ev.type != EV_KEY || ev.value != 1) continue;
			if(ev.code == KEY_ESC) quit = true;
			else if(ev.code == KEY_C) clear();
			else if(ev.code == KEY_R) { color = 0xff4040; }          /* r g b w (Fn-less letters) */
			else if(ev.code == KEY_G) { color = 0x40d060; }
			else if(ev.code == KEY_B) { color = 0x4080ff; }
			else if(ev.code == KEY_W) { color = 0xffffff; }
		}
		uint32_t idle = lv_timer_handler();
		struct pollfd p[2] = {{.fd = mouse, .events = POLLIN}, {.fd = kbd, .events = POLLIN}};
		poll(p, 2, idle > 50 ? 50 : (int)idle);
	}
	return 0;
}
