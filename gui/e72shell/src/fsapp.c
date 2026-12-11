/* SPDX-License-Identifier: MIT */
/* Full-screen programs: the display, the keypad, the screen light and the signals, see fsapp.h. */
#include "fsapp.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t fsapp_quit, fsapp_resumed;
static int keypad = -1;
static char keypad_path[64];
static int fbfd = -1;
static uint32_t * fbbuf;

static void on_cont(int s) { (void)s; fsapp_resumed = 1; }	/* going on after the shell stopped us */
static void on_term(int s) { (void)s; fsapp_quit = 1; }	/* the shell's red key (held): finish cleanly */

uint32_t fsapp_tick(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

/* ---------- the display: LVGL draws into a full-screen buffer, changed rows go out with pwrite ---------- */

static void flush_cb(lv_display_t * d, const lv_area_t * a, uint8_t * px) {
	(void)px;
	if(fbfd >= 0 && a->y2 >= a->y1) {
		size_t off = (size_t)a->y1 * SCR_W * 4, len = (size_t)(a->y2 - a->y1 + 1) * SCR_W * 4;
		if(pwrite(fbfd, (uint8_t *)fbbuf + off, len, (off_t)off) < 0) {}
	}
	lv_display_flush_ready(d);
}

static lv_display_t * display_open(void) {
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	const char * fb = getenv("LV_FB") ? getenv("LV_FB") : "/dev/fb0";
	fbfd = open(fb, O_RDWR | O_CLOEXEC);
	if(fbfd >= 0 && ioctl(fbfd, FBIOGET_VSCREENINFO, &var) == 0 && ioctl(fbfd, FBIOGET_FSCREENINFO, &fix) == 0 &&
	   var.bits_per_pixel == 32 && fix.line_length == SCR_W * 4 && var.xres == SCR_W && var.yres == SCR_H) {
		fbbuf = malloc(SCR_W * SCR_H * 4);
		lv_display_t * d = lv_display_create(SCR_W, SCR_H);
		lv_display_set_color_format(d, LV_COLOR_FORMAT_XRGB8888);
		lv_display_set_buffers(d, fbbuf, NULL, SCR_W * SCR_H * 4, LV_DISPLAY_RENDER_MODE_DIRECT);
		lv_display_set_flush_cb(d, flush_cb);
		return d;
	}
	if(fbfd >= 0) close(fbfd);
	fbfd = -1;
	lv_display_t * d = lv_linux_fbdev_create();	/* another framebuffer format: the generic driver */
	lv_linux_fbdev_set_file(d, fb);
	return d;
}

/* ---------- the keypad ---------- */

static void keypad_open(void) {
	DIR * d = opendir("/sys/class/input");
	struct dirent * e;
	while(d && keypad < 0 && (e = readdir(d))) {
		char p[300], n[64] = "";
		if(strncmp(e->d_name, "event", 5)) continue;
		snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(!f) continue;
		if(fgets(n, sizeof(n), f) && strstr(n, "keyboard")) {
			snprintf(keypad_path, sizeof(keypad_path), "/dev/input/%.40s", e->d_name);	/* "eventN" */
			keypad = open(keypad_path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		}
		fclose(f);
	}
	if(d) closedir(d);
}

int fsapp_keypad(void) { return keypad; }

bool fsapp_read(struct input_event * ev) {
	return keypad >= 0 && read(keypad, ev, sizeof(*ev)) == sizeof(*ev);
}

int fsapp_navi_open(void) {
	DIR * d = opendir("/dev/input");
	struct dirent * e;
	int fd = -1;
	while(d && fd < 0 && (e = readdir(d))) {
		char p[300], name[64] = "";
		if(strncmp(e->d_name, "event", 5)) continue;
		snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
		int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if(f < 0) continue;
		if(ioctl(f, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strstr(name, "optical navi")) fd = f;
		else close(f);
	}
	if(d) closedir(d);
	return fd;
}

/* e72-lights counts any keypad event as activity, e72shell sends this one */
void fsapp_wake_lights(void) {
	int fd = keypad_path[0] ? open(keypad_path, O_WRONLY | O_CLOEXEC) : -1;
	if(fd < 0) return;
	struct input_event ev[2];
	memset(ev, 0, sizeof(ev));
	gettimeofday(&ev[0].time, NULL);
	ev[0].type = EV_MSC;
	ev[0].code = MSC_SCAN;
	ev[0].value = 0x0f0f;
	ev[1].time = ev[0].time;
	if(write(fd, ev, sizeof(ev)) < 0) {}
	close(fd);
}

/* ---------- start, widgets ---------- */

void fsapp_init(void) {
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	signal(SIGHUP, on_term);
	signal(SIGCONT, on_cont);
	lv_init();
	lv_tick_set_cb(fsapp_tick);
	display_open();
	fonts_init();
	i18n_init();
	keypad_open();
}

lv_obj_t * fsapp_box(lv_obj_t * parent, int x, int y, int w, int h, lv_opa_t opa) {
	lv_obj_t * o = lv_obj_create(parent);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(o, opa, 0);
	lv_obj_set_style_border_width(o, 0, 0);
	lv_obj_set_style_radius(o, 0, 0);
	lv_obj_set_style_pad_all(o, 0, 0);
	lv_obj_set_scrollable(o, false);
	return o;
}

lv_obj_t * fsapp_label(lv_obj_t * parent, const lv_font_t * f, lv_color_t c) {
	lv_obj_t * l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, f, 0);
	lv_obj_set_style_text_color(l, c, 0);
	return l;
}

void fsapp_error(const char * title, const char * msg) {
	lv_obj_t * l = fsapp_label(lv_screen_active(), font_14, C_TEXT);
	lv_obj_set_width(l, SCR_W - 20);
	lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
	lv_label_set_text_fmt(l, "%s\n\n%s\n\n%s", title, msg, _("Esc: close"));
	while(!fsapp_quit) {
		struct input_event ev;
		while(fsapp_read(&ev))
			if(ev.type == EV_KEY && ev.value == 1 && (ev.code == KEY_ESC || ev.code == KEY_END)) fsapp_quit = 1;
		uint32_t idle = lv_timer_handler();
		struct pollfd p = {.fd = keypad, .events = POLLIN};
		poll(&p, keypad >= 0, idle > 100 ? 100 : (int)idle);
	}
}

const char * fsapp_media_dir(bool video) {
	struct stat d, r;
	bool data = stat("/data", &d) == 0 && stat("/", &r) == 0 && d.st_dev != r.st_dev;	/* a mount point */
	return data ? (video ? "/data/Videos" : "/data/Images") : (video ? "/card/Videos" : "/card/Images");
}
