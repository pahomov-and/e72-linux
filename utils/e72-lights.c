// SPDX-License-Identifier: MIT
/* e72-lights: the E72 screen and keyboard light follow the keys. One process,
 * poll() on the keypad, no forks (it replaces a shell loop that forked
 * timeout+dd per key and i2cset per light change).
 *
 *   screen light   = /sys/class/backlight/gazoo-pwm0 (0..127; the E5's keyboard)
 *   keyboard light = LP5523 at 0x33 on the "RapuYama HS I2C port 3" bus, PWM
 *                    channels 0-3 (regs 0x16-0x19), left running by Symbian
 *   panel DCS brightness (backlight "panel") is kept at 255
 *
 * Settings: /etc/e72-lights.conf, re-read on SIGHUP (e72shell sends it):
 *   DIM=15 (s to dim, 0 never)  OFF=45 (s more to off, 0 never)
 *   BRIGHT=150 (1..255 or auto)  KBD=auto|on|off  KBD_LEVEL=183
 * Any event on the keypad counts as activity: e72shell writes an EV_MSC there
 * when the trackpad moves. Pid in /run/e72-lights.pid. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SCREEN "/sys/class/backlight/gazoo-pwm0/brightness"
#define PANEL "/sys/class/backlight/panel/brightness"
#define CONF "/etc/e72-lights.conf"
#define PIDF "/run/e72-lights.pid"
#define DIMLEVEL 10

static int dim_s = 15, off_s = 45, bright = 150, kbd_mode = 0 /* 0 auto 1 on 2 off */, kbd_level = 183;
static volatile sig_atomic_t reload, quit;
static int lp = -1;   /* i2c fd at 0x33 */
static char lux_path[128];

static void put(const char * p, int v) {
	int fd = open(p, O_WRONLY | O_CLOEXEC);
	if(fd < 0) return;
	char b[16];
	int n = snprintf(b, sizeof(b), "%d\n", v);
	if(write(fd, b, (size_t)n)) {}
	close(fd);
}

static int get(const char * p, int def) {
	FILE * f = fopen(p, "r");
	int v = def;
	if(f) { if(fscanf(f, "%d", &v) != 1) v = def; fclose(f); }
	return v;
}

static void load(void) {
	FILE * f = fopen(CONF, "r");
	char l[80];
	dim_s = 15; off_s = 45; bright = 150; kbd_mode = 0; kbd_level = 183;
	while(f && fgets(l, sizeof(l), f)) {
		char * eq = strchr(l, '=');
		if(!eq || l[0] == '#') continue;
		*eq++ = 0;
		eq[strcspn(eq, "\r\n")] = 0;
		if(!strcmp(l, "DIM")) dim_s = atoi(eq);
		else if(!strcmp(l, "OFF")) off_s = atoi(eq);
		else if(!strcmp(l, "BRIGHT")) bright = !strcmp(eq, "auto") ? -1 : atoi(eq);
		else if(!strcmp(l, "KBD")) kbd_mode = !strcmp(eq, "on") ? 1 : !strcmp(eq, "off") ? 2 : 0;
		else if(!strcmp(l, "KBD_LEVEL")) kbd_level = atoi(eq);
	}
	if(f) fclose(f);
}

static void kbd(int v) {
	if(lp < 0) return;
	for(int r = 0x16; r <= 0x19; r++) {
		unsigned char b[2] = {(unsigned char)r, (unsigned char)v};
		if(write(lp, b, 2)) {}
	}
}

static int open_lp(void) {
	DIR * d = opendir("/sys/bus/i2c/devices");
	struct dirent * e;
	int fd = -1;
	while(d && fd < 0 && (e = readdir(d))) {
		if(strncmp(e->d_name, "i2c-", 4)) continue;
		char p[96], n[64] = "";
		snprintf(p, sizeof(p), "/sys/bus/i2c/devices/%s/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(f) { if(!fgets(n, sizeof(n), f)) n[0] = 0; fclose(f); }
		if(strncmp(n, "RapuYama HS I2C port 3", 22)) continue;
		snprintf(p, sizeof(p), "/dev/%s", e->d_name);
		fd = open(p, O_RDWR | O_CLOEXEC);
		if(fd >= 0 && ioctl(fd, I2C_SLAVE_FORCE, 0x33) < 0) { close(fd); fd = -1; }
	}
	if(d) closedir(d);
	return fd;
}

static int open_keypad(void) {
	DIR * d = opendir("/sys/class/input");
	struct dirent * e;
	char path[64] = "/dev/input/event1";
	while(d && (e = readdir(d))) {
		if(strncmp(e->d_name, "event", 5)) continue;
		char p[300], n[64] = "";
		snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(f) { if(fgets(n, sizeof(n), f) && strstr(n, "keyboard")) snprintf(path, sizeof(path), "/dev/input/%.20s", e->d_name); fclose(f); }
	}
	if(d) closedir(d);
	return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void find_lux(void) {
	DIR * d = opendir("/sys/bus/iio/devices");
	struct dirent * e;
	lux_path[0] = 0;
	while(d && (e = readdir(d)))
		if(!strncmp(e->d_name, "iio:device", 10))
			snprintf(lux_path, sizeof(lux_path), "/sys/bus/iio/devices/%.20s/in_illuminance0_input", e->d_name);
	if(d) closedir(d);
}

/* the "on" levels: fixed, or from the ambient light (tsl2563; reads ~0 so far) */
static void lit(void) {
	int p = bright, k = kbd_level, ap = 120, dark = 1;
	if(bright < 0 || kbd_mode == 0) {
		int l = lux_path[0] ? get(lux_path, -1) : -1;
		if(l >= 0) {
			if(l < 5) { ap = 40; dark = 1; }
			else if(l < 50) { ap = 90; dark = 1; }
			else if(l < 400) { ap = 150; dark = 0; }
			else { ap = 255; dark = 0; }
		}
	}
	if(bright < 0) p = ap;
	if(kbd_mode == 2 || (kbd_mode == 0 && !dark)) k = 0;
	put(PANEL, 255);
	put(SCREEN, p * 127 / 255);
	kbd(k);
}

static void on_hup(int s) { (void)s; reload = 1; }
static void on_term(int s) { (void)s; quit = 1; }

int main(void) {
	/* one instance: the newest wins */
	int old = get(PIDF, 0);
	if(old > 0 && old != getpid()) kill(old, SIGTERM);
	FILE * pf = fopen(PIDF, "w");   /* put() is for sysfs: no O_CREAT */
	if(pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
	struct sigaction sa = {0};
	sa.sa_handler = on_hup; sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = on_term; sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);

	load();
	find_lux();
	lp = open_lp();
	int kb = open_keypad();
	enum { ON, DIM, OFF } st = ON;
	lit();
	time_t last = time(NULL);
	while(!quit) {
		if(reload) { reload = 0; load(); lit(); st = ON; last = time(NULL); }
		int left;   /* seconds until the next state change, -1 = none */
		time_t now = time(NULL);
		if(st == ON) left = dim_s ? dim_s - (int)(now - last) : off_s ? off_s - (int)(now - last) : -1;
		else if(st == DIM) left = off_s ? dim_s + off_s - (int)(now - last) : -1;
		else left = -1;
		if(left == 0 || (left < 0 && left != -1)) left = 0;
		struct pollfd p = {.fd = kb, .events = POLLIN};
		int r = poll(&p, kb >= 0 ? 1 : 0, left < 0 ? -1 : left * 1000);
		if(r < 0 && errno == EINTR) continue;
		if(r > 0) {
			struct input_event ev[16];
			while(read(kb, ev, sizeof(ev)) > 0) {}
			if(st != ON) lit();
			st = ON;
			last = time(NULL);
			continue;
		}
		/* timeout: next state */
		if(st == ON && dim_s) { st = DIM; put(SCREEN, DIMLEVEL); kbd(0); }
		else if(off_s) { st = OFF; put(SCREEN, 0); kbd(0); }
	}
	if(get(PIDF, 0) == getpid()) unlink(PIDF);
	return 0;
}
