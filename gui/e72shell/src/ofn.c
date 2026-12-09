/* SPDX-License-Identifier: MIT */
/* Optical navi key (the E72 "trackpad"): Avago ADBS-A320 at i2c 0x33 on the
 * i2c0 block (0x20032200), RESET gpio 14, SHUTDOWN gpio 13, MOTION gpio 15
 * (active low). Registers and init from Symbian's ofn.dll, see
 * docs/symbian-drivers.md. Driven from userspace: /dev/i2c-N + sysfs gpio.
 *
 * Modes (~/.config/e72shell/ofn, Settings): arrows (finger slides become
 * arrow keys, like Symbian), pointer (an LVGL mouse cursor, the navi centre
 * clicks), off. Axis fixes in the same file: swap=1 invx=1 invy=1 step=N.
 * Motion also writes a harmless EV_MSC event into the keypad's evdev node,
 * so e72-lights wakes the screen as for a key. */
#include "shell.h"
#include <dirent.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define G_SHUTDOWN 13
#define G_RESET 14
#define G_MOTION 15

static int i2c = -1, motion_fd = -1, base = -1;
static bool edge;                  /* MOTION gives interrupts (poll POLLPRI) */
static int desk = OFN_OFF;         /* the desktop's mode (Settings) */
static int active = -1;            /* the running app's own mode (X-E72-Trackpad), -1 = desktop's */
static int mode = OFN_OFF;         /* in effect */
static int swap, invx, invy = 1, step = 24;   /* the A320's y axis points up */
static int speed = 3;              /* 1..5 (Settings): pointer gain and arrows step */
static const int gain4[6] = {0, 2, 3, 4, 6, 8};      /* pointer: x/4 per count */
static const int steps[6] = {0, 40, 32, 24, 18, 12};  /* arrows: counts per key */
static int fracx, fracy;           /* pointer remainders in 1/4 px */
static int uin = -1;               /* uinput mouse for full-screen apps (kept while one is in the background) */
static bool uin_on;                /* the trackpad goes to it: a full-screen app is in the foreground */
static int accx, accy;
static uint32_t last_wake, last_motion;
static lv_indev_t * ptr;
static lv_obj_t * cursor;
static int px = SCR_W / 2, py = SCR_H / 2;
static bool ptr_pressed;
static FILE * logf;

/* ---------- low level ---------- */
static bool wr_file(const char * p, const char * v) {
	int fd = open(p, O_WRONLY);
	if(fd < 0) return false;
	bool ok = write(fd, v, strlen(v)) == (ssize_t)strlen(v);
	close(fd);
	return ok;
}

static char gp[64];
static const char * gpath(int id, const char * what) {
	snprintf(gp, sizeof(gp), "/sys/class/gpio/gpio%d/%s", base + id, what);
	return gp;
}

static bool gpio_out(int id, int v) {
	char n[12];
	snprintf(n, sizeof(n), "%d", base + id);
	if(access(gpath(id, "value"), F_OK)) wr_file("/sys/class/gpio/export", n);
	return wr_file(gpath(id, "direction"), v ? "high" : "low");
}

static int find_base(void) {
	DIR * d = opendir("/sys/class/gpio");
	struct dirent * e;
	int b = -1;
	while(d && (e = readdir(d))) {
		if(strncmp(e->d_name, "gpiochip", 8)) continue;
		char p[96], s[16];
		snprintf(p, sizeof(p), "/sys/class/gpio/%s/ngpio", e->d_name);
		FILE * f = fopen(p, "r");
		int n = 0;
		if(f) { if(fgets(s, sizeof(s), f)) n = atoi(s); fclose(f); }
		if(n >= 100) b = atoi(e->d_name + 8);
	}
	if(d) closedir(d);
	return b;
}

/* the adapter of the 0x20032200 block, never another bus */
static int open_bus(void) {
	DIR * d = opendir("/sys/bus/i2c/devices");
	struct dirent * e;
	int fd = -1;
	while(d && fd < 0 && (e = readdir(d))) {
		if(strncmp(e->d_name, "i2c-", 4)) continue;
		char p[96], r[256];
		snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s", e->d_name);
		if(!realpath(p, r) || !strstr(r, "20032200")) continue;
		snprintf(p, sizeof(p), "/dev/%s", e->d_name);
		fd = open(p, O_RDWR | O_CLOEXEC);
	}
	if(d) closedir(d);
	if(fd >= 0 && ioctl(fd, I2C_SLAVE_FORCE, 0x33) < 0) { close(fd); fd = -1; }
	return fd;
}

static int rd(uint8_t reg, uint8_t * buf, int n) {
	uint8_t r = n > 1 ? reg | 0x80 : reg;     /* bursts: bit 7 = auto increment */
	if(write(i2c, &r, 1) != 1) return -1;
	return read(i2c, buf, (size_t)n) == n ? 0 : -1;
}

static int wr(uint8_t reg, const uint8_t * v, int n) {
	uint8_t b[16];
	b[0] = n > 1 ? reg | 0x80 : reg;
	memcpy(b + 1, v, (size_t)n);
	return write(i2c, b, (size_t)n + 1) == n + 1 ? 0 : -1;
}
static int wr1(uint8_t reg, uint8_t v) { return wr(reg, &v, 1); }

/* ---------- config ---------- */
static void conf_path(char * p, size_t n) {
	const char * h = getenv("HOME");
	snprintf(p, n, "%s/.config/e72shell/ofn", h ? h : "/root");
}

static void conf_load(void) {
	char p[128], l[64];
	conf_path(p, sizeof(p));
	FILE * f = fopen(p, "r");
	while(f && fgets(l, sizeof(l), f)) {
		int v;
		if(sscanf(l, "swap=%d", &v) == 1) swap = v;
		else if(sscanf(l, "invx=%d", &v) == 1) invx = v;
		else if(sscanf(l, "invy=%d", &v) == 1) invy = v;
		else if(sscanf(l, "speed=%d", &v) == 1 && v >= 1 && v <= 5) speed = v;
		else if(!strncmp(l, "mode=pointer", 12)) desk = OFN_POINTER;
		else if(!strncmp(l, "mode=off", 8)) desk = OFN_OFF;
		else if(!strncmp(l, "mode=arrows", 11)) desk = OFN_ARROWS;
	}
	if(f) fclose(f);
	step = steps[speed];
	mode = desk;
}

static void conf_save(void) {
	char p[128];
	conf_path(p, sizeof(p));
	FILE * f = fopen(p, "w");
	if(!f) return;
	fprintf(f, "mode=%s\nswap=%d\ninvx=%d\ninvy=%d\nspeed=%d\n",
	        desk == OFN_POINTER ? "pointer" : desk == OFN_OFF ? "off" : "arrows", swap, invx, invy, speed);
	fclose(f);
}

/* ---------- pointer ---------- */
static void ptr_read(lv_indev_t * indev, lv_indev_data_t * d) {
	d->point.x = px;
	d->point.y = py;
	d->state = ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void cursor_show(bool on) {
	if(cursor) lv_obj_set_hidden(cursor, !on);
}

/* a pointer click: the navi centre while in pointer mode (main.c asks) */
bool ofn_click(bool down) {
	if(mode != OFN_POINTER || i2c < 0) return false;
	ptr_pressed = down;
	return true;
}

/* ---------- api ---------- */
static void apply(void) {
	mode = active >= 0 ? active : desk;
	/* the shell's own cursor only on the shell's screens; a full-screen app
	 * gets the uinput mouse and draws its own */
	cursor_show(mode == OFN_POINTER && !uin_on);
	accx = accy = 0;
}

int ofn_mode(void) { return desk; }               /* Settings: the desktop's */
int ofn_speed(void) { return speed; }
void ofn_set_speed(int s) { if(s < 1 || s > 5) return; speed = s; step = steps[s]; conf_save(); }

void ofn_set_mode(int m) { desk = m; conf_save(); apply(); }

/* the running app's mode: OFN_*, or -1 = back to the desktop's */
void ofn_set_active(int m) { active = m; apply(); }

/* ---------- uinput mouse for full-screen apps ---------- */
bool ofn_uinput_open(void) {
	if(uin >= 0) { uin_on = true; apply(); return true; }   /* the device an app in the background knows */
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if(fd < 0) { fprintf(stderr, "ofn: /dev/uinput: no (kernel without INPUT_UINPUT?)\n"); return false; }
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	ioctl(fd, UI_SET_EVBIT, EV_REL);
	ioctl(fd, UI_SET_RELBIT, REL_X);
	ioctl(fd, UI_SET_RELBIT, REL_Y);
	ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
	static const int keys[] = {KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT};
	for(size_t i = 0; i < 4; i++) ioctl(fd, UI_SET_KEYBIT, keys[i]);
	struct uinput_setup us = {0};
	us.id.bustype = BUS_VIRTUAL;
	snprintf(us.name, sizeof(us.name), "E72 optical navi");
	if(ioctl(fd, UI_DEV_SETUP, &us) || ioctl(fd, UI_DEV_CREATE)) { close(fd); return false; }
	uin = fd;
	uin_on = true;
	usleep(100000);   /* udev/mdev and the app see it before the app starts */
	apply();
	return true;
}

void ofn_uinput_close(void) {
	uin_on = false;
	if(uin >= 0) {
		ioctl(uin, UI_DEV_DESTROY);
		close(uin);
		uin = -1;
	}
	apply();
}

/* the app goes to the background: the trackpad back to the shell, the device stays (the app has it open
 * and would not find a new one) */
void ofn_uinput_park(void) {
	uin_on = false;
	apply();
}

static void uemit(int type, int code, int val) {
	struct input_event e = {0};
	gettimeofday(&e.time, NULL);
	e.type = type; e.code = code; e.value = val;
	if(write(uin, &e, sizeof(e))) {}
}

/* the navi centre while a full-screen app has the pointer: the left button */
void ofn_uinput_button(bool down) {
	if(!uin_on || mode != OFN_POINTER) return;
	uemit(EV_KEY, BTN_LEFT, down); uemit(EV_SYN, SYN_REPORT, 0);
}

bool ofn_present(void) { return i2c >= 0; }

int ofn_pollfd(struct pollfd * p) {
	if(i2c < 0 || mode == OFN_OFF || !edge || motion_fd < 0) return 0;
	*p = (struct pollfd){.fd = motion_fd, .events = POLLPRI | POLLERR};
	return 1;
}

/* the main loop sleeps at most this long while the sensor is polled */
int ofn_idle_ms(void) {
	if(i2c < 0 || mode == OFN_OFF) return 1000;
	if(edge) return 1000;
	return lv_tick_get() - last_motion < 1000 ? 15 : 40;
}

void shell_wake_lights(void) {
	uint32_t now = lv_tick_get();
	if(now - last_wake < 800) return;
	last_wake = now;
	int fd = open(getenv("E72_KBD") ? getenv("E72_KBD") : "/dev/input/event1", O_WRONLY | O_CLOEXEC);
	if(fd < 0) return;
	struct input_event ev[2] = {0};
	gettimeofday(&ev[0].time, NULL);
	ev[0].type = EV_MSC; ev[0].code = MSC_SCAN; ev[0].value = 0x0f0f;
	ev[1].time = ev[0].time;
	if(write(fd, ev, sizeof(ev))) {}
	close(fd);
}

static void motion(int dx, int dy, void (*key)(uint32_t)) {
	if(swap) { int t = dx; dx = dy; dy = t; }
	if(invx) dx = -dx;
	if(invy) dy = -dy;
	static int nlog;
	if(logf && nlog++ < 3000) { fprintf(logf, "%u %4d %4d\n", lv_tick_get(), dx, dy); fflush(logf); }
	last_motion = lv_tick_get();
	shell_wake_lights();
	if(mode == OFN_POINTER) {
		/* 1:1 for fine moves, faster for quick slides */
		int ad = abs(dx) > abs(dy) ? abs(dx) : abs(dy), k = ad > 8 ? 3 : ad > 4 ? 2 : 1;
		/* speed: gain in quarter pixels, the remainder kept for the next report */
		fracx += dx * k * gain4[speed]; fracy += dy * k * gain4[speed];
		dx = fracx / 4; dy = fracy / 4;
		fracx -= dx * 4; fracy -= dy * 4;
		if(!dx && !dy) return;
		if(uin_on) {
			uemit(EV_REL, REL_X, dx); uemit(EV_REL, REL_Y, dy); uemit(EV_SYN, SYN_REPORT, 0);
			return;
		}
		px += dx; py += dy;
		if(px < 0) px = 0;
		if(px > SCR_W - 1) px = SCR_W - 1;
		if(py < 0) py = 0;
		if(py > SCR_H - 1) py = SCR_H - 1;
		if(cursor) lv_obj_set_pos(cursor, px, py);
		return;
	}
	/* arrows: accumulate, the stronger axis wins, one key per `step` counts */
	accx += dx; accy += dy;
	/* take the step off BEFORE calling key(): the key may change the mode,
	 * apply() zeroes the sums, and the loop must then end (it span forever:
	 * Settings -> Trackpad row, a slide = Left/Right = mode change) */
	while(abs(accx) >= step || abs(accy) >= step) {
		uint32_t k;
		if(abs(accx) >= abs(accy)) {
			k = accx > 0 ? LV_KEY_RIGHT : LV_KEY_LEFT;
			accx += accx > 0 ? -step : step;
			accy = 0;
		} else {
			k = accy > 0 ? LV_KEY_DOWN : LV_KEY_UP;
			accy += accy > 0 ? -step : step;
			accx = 0;
		}
		key(k);
	}
}

static void ukey(uint32_t code) {   /* arrows mode into a full-screen app */
	int k = code == LV_KEY_UP ? KEY_UP : code == LV_KEY_DOWN ? KEY_DOWN : code == LV_KEY_LEFT ? KEY_LEFT : KEY_RIGHT;
	uemit(EV_KEY, k, 1); uemit(EV_SYN, SYN_REPORT, 0);
	uemit(EV_KEY, k, 0); uemit(EV_SYN, SYN_REPORT, 0);
}

void ofn_io(void (*key)(uint32_t)) {
	if(uin_on) key = ukey;
	if(i2c < 0 || mode == OFN_OFF) return;
	if(edge && motion_fd >= 0) {   /* clear the edge */
		char c[4];
		lseek(motion_fd, 0, SEEK_SET);
		if(read(motion_fd, c, sizeof(c))) {}
	} else if(motion_fd >= 0) {     /* no irq: read MOTION (active low) first, i2c only on motion */
		char c[4] = "1";
		lseek(motion_fd, 0, SEEK_SET);
		if(read(motion_fd, c, sizeof(c)) > 0 && c[0] == '1') {
			if(lv_tick_get() - last_motion > 200) accx = accy = 0;   /* finger lifted */
			return;
		}
	}
	for(int k = 0; k < 8; k++) {
		uint8_t m[3];
		if(rd(0x02, m, 3)) return;
		if(!(m[0] & 0x80)) return;                 /* no motion */
		if(m[0] & 0x10) wr1(0x02, 0xff);           /* overflow */
		motion((int8_t)m[1], (int8_t)m[2], key);
	}
}

void ofn_init(lv_obj_t * scr) {
	conf_load();
	/* raw motion for tuning the axes / step: /tmp (RAM), first 3000 reports */
	logf = fopen(getenv("E72_OFN_LOG") ? getenv("E72_OFN_LOG") : "/tmp/ofn.log", "w");
	base = find_base();
	i2c = open_bus();
	if(i2c < 0 || base < 0) { fprintf(stderr, "ofn: no i2c0 bus / gpio (old e72.dtb?)\n"); i2c = -1; return; }
	/* symbian leaves it shut down: SHUTDOWN low, RESET pulse (ofn.dll) */
	gpio_out(G_SHUTDOWN, 0);
	usleep(10000);
	gpio_out(G_RESET, 0); usleep(1000); gpio_out(G_RESET, 1); usleep(100000);
	uint8_t id = 0;
	if(rd(0x00, &id, 1) || id != 0x83) {
		fprintf(stderr, "ofn: product id 0x%02x, not an ADBS-A320\n", id);
		close(i2c); i2c = -1; return;
	}
	static const uint8_t b62[] = {0x12, 0x0e, 0x08, 0x06, 0x40, 0x08, 0x48, 0x0a, 0x50, 0x48};
	static const uint8_t b6e[] = {0x3b, 0x48, 0x34, 0x41};
	wr1(0x3a, 0x5a); usleep(10000);   /* soft reset */
	wr1(0x60, 0xe6);
	wr(0x62, b62, sizeof(b62));
	wr(0x6e, b6e, sizeof(b6e));
	wr1(0x75, 0x4a); wr1(0x73, 0x99); wr1(0x74, 0x02); wr1(0x77, 0x60); wr1(0x1c, 0x10);
	/* MOTION: interrupts if the gpio driver gives them, else polled */
	char n[12];
	snprintf(n, sizeof(n), "%d", base + G_MOTION);
	if(access(gpath(G_MOTION, "value"), F_OK)) wr_file("/sys/class/gpio/export", n);
	wr_file(gpath(G_MOTION, "direction"), "in");
	edge = wr_file(gpath(G_MOTION, "edge"), "falling");
	motion_fd = open(gpath(G_MOTION, "value"), O_RDONLY | O_CLOEXEC);
	fprintf(stderr, "ofn: ADBS-A320 ready, motion %s, mode %d\n", edge ? "irq" : "polled", mode);

	ptr = lv_indev_create();
	lv_indev_set_type(ptr, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(ptr, ptr_read);
	/* the cursor: a 9x13 arrow drawn into an ARGB canvas (no transforms) */
	static const char * arrow[13] = {
		"X        ", "XX       ", "X.X      ", "X..X     ", "X...X    ", "X....X   ", "X.....X  ",
		"X......X ", "X....XXXX", "X..X.X   ", "X.X X.X  ", "XX   X.X ", "      XX ",
	};
	static uint32_t cbuf[13 * 9];
	for(int y = 0; y < 13; y++)
		for(int x = 0; x < 9; x++)
			cbuf[y * 9 + x] = arrow[y][x] == 'X' ? 0xff000000u : arrow[y][x] == '.' ? 0xffffffffu : 0;
	cursor = lv_canvas_create(lv_layer_sys());
	lv_canvas_set_buffer(cursor, cbuf, 9, 13, LV_COLOR_FORMAT_ARGB8888);
	lv_obj_set_pos(cursor, px, py);
	apply();
	(void)scr;
}
