/* SPDX-License-Identifier: MIT */
/* e72shell: the desktop. usage: e72shell   (env: LV_FB=/dev/fb0, E72_KBD, E72_APPS)
 * Exit: menu key -> "Exit to console", or SIGTERM/SIGINT. */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

lv_obj_t * g_body;
static volatile sig_atomic_t quit;
static lv_obj_t * toast;
static lv_timer_t * toast_timer;

static uint32_t tick_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static void on_signal(int s) { (void)s; quit = 1; }

/* `kill -USR1 <pid>`: the call stack to /tmp/e72shell.bt (addresses; the host
 * keeps the unstripped binary: addr2line -e var/work/e72shell/e72shell.debug) */
#include <execinfo.h>
static void on_usr1(int s) {
	void * a[48];
	int n = backtrace(a, 48), fd = open("/tmp/e72shell.bt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	(void)s;
	if(fd >= 0) { backtrace_symbols_fd(a, n, fd); close(fd); }
}
void shell_quit(void) { quit = 1; }
bool shell_quitting(void) { return quit; }

static void toast_hide(lv_timer_t * t) {
	(void)t;
	lv_obj_set_hidden(toast, true);
	toast_timer = NULL;
}

void shell_toast(const char * fmt, ...) {
	char buf[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), tr(fmt), ap);   /* a catalog keeps the conversions */
	va_end(ap);
	lv_label_set_text(toast, buf);
	lv_obj_set_hidden(toast, false);
	if(toast_timer) lv_timer_delete(toast_timer);
	toast_timer = lv_timer_create(toast_hide, 2000 + 40 * (uint32_t)strlen(buf), NULL);
	lv_timer_set_repeat_count(toast_timer, 1);
}

static int app = APP_HOME, back_to = APP_HOME;

/* Esc from Wi-Fi, Sound test or GPS: back to Settings when it was opened from there, else home */
void shell_back(void) { shell_show(back_to); }

void shell_show(int which) {
	back_to = (app == APP_SETTINGS && (which == APP_WIFI || which == APP_SOUND || which == APP_GPS)) ? APP_SETTINGS : APP_HOME;
	app = which;
	if(which != APP_TERM) { ofn_set_active(-1); cpu_set_active(-1); }   /* the shell's screens: the desktop's modes */
	term_show(which == APP_TERM);
	wifi_show(which == APP_WIFI);
	settings_show(which == APP_SETTINGS);
	sound_show(which == APP_SOUND);
	sms_show(which == APP_SMS);
	phone_show(which == APP_PHONE);
	gps_show(which == APP_GPS);
	home_show(which == APP_HOME);
}

void shell_launch(const app_t * a) {
	if(!strcmp(a->builtin, "term")) { term_open(); return; }
	if(!strcmp(a->builtin, "wifi")) { shell_show(APP_WIFI); return; }
	if(!strcmp(a->builtin, "settings")) { shell_show(APP_SETTINGS); return; }
	if(!strcmp(a->builtin, "sound")) { shell_show(APP_SOUND); return; }
	if(!strcmp(a->builtin, "sms")) { shell_show(APP_SMS); return; }
	if(!strcmp(a->builtin, "phone")) { shell_show(APP_PHONE); return; }
	if(!strcmp(a->builtin, "gps")) { shell_show(APP_GPS); return; }
	if(a->builtin[0]) { shell_toast("%s: unknown built-in", a->name); return; }
	if(a->terminal) {
		if(term_new(a->name, a->exec, a->cwd, a->trackpad, a->font, a->cpu) && !strcmp(a->folder, "Games")) term_mark_game();
		return;
	}
	task_run(a);   /* full-screen: task.c */
}

static void click_release(lv_timer_t * t) { (void)t; ofn_click(false); }

static void dispatch(const kev_t * ev);
static void ofn_key(uint32_t code) {   /* trackpad slides in arrows mode */
	kev_t ev = {.code = code, .mods = 0, .raw = 0};
	dispatch(&ev);
}

static void dispatch(const kev_t * ev) {
	if(phone_call_key(ev)) return;     /* a call ringing / dialing / talking: its screen takes the keys */
	if(volume_key(ev, true)) return;   /* side keys: the same everywhere */
	if(ev->code == '\t' && app == APP_HOME && !menu_active() && phone_call_unhide()) return;
	/* pointer mode: the navi centre clicks where the cursor is (home screen) */
	if(ev->code == LV_KEY_ENTER && ev->scan == NAVI_SCAN && app == APP_HOME && !menu_active() && ofn_click(true)) {
		lv_timer_t * t = lv_timer_create(click_release, 120, NULL);
		lv_timer_set_repeat_count(t, 1);
		return;
	}
	/* the one-touch keys: home <-> terminal */
	if(ev->code >= K_F1 && ev->code < K_F1 + 8 && !menu_active()) {
		if(task_switcher(app)) return;   /* tabs, programs in the background, home: go or the list */
		if(app == APP_TERM) shell_show(APP_HOME);
		else if(term_count()) term_open();
		return;
	}
	if(menu_active()) { if(ev->code == K_CLOSE) menu_close(); else menu_key(ev); }
	else if(app == APP_TERM) term_key(ev);
	else if(app == APP_SETTINGS) settings_key(ev);
	else if(app == APP_SOUND) sound_key(ev);
	else if(app == APP_SMS) sms_key(ev);
	else if(app == APP_PHONE) phone_key(ev);
	else if(app == APP_GPS) gps_key(ev);
	else if(app == APP_WIFI) { if(ev->code == K_CLOSE) shell_show(APP_HOME); else wifi_key(ev); }
	else home_key(ev);
}

/* other programs ask the shell to open a web link in the browser (utils/e72-open.c: `e72-open <url>`, the mail
 * client's link list): "open <http(s) url>" lines on a FIFO only root can write; the browser runs full-screen
 * as a shortcut would, and the screen before it comes back when it ends */
#define OPEN_FIFO "/run/e72shell.open"
static int open_fd = -1;
static void open_init(void) {
	unlink(OPEN_FIFO);
	if(!mkfifo(OPEN_FIFO, 0600)) open_fd = open(OPEN_FIFO, O_RDWR | O_NONBLOCK | O_CLOEXEC);   /* RDWR: no EOF */
}
static void open_url(const char * u) {
	if(strncmp(u, "http://", 7) && strncmp(u, "https://", 8)) return;
	app_t a;
	memset(&a, 0, sizeof(a));
	snprintf(a.id, sizeof(a.id), "browser");
	snprintf(a.name, sizeof(a.name), "Browser");
	size_t k = (size_t)snprintf(a.exec, sizeof(a.exec), "e72-browser '");
	for(const char * c = u; *c && k + 6 < sizeof(a.exec); c++) {   /* single-quoted for sh -c: ' as '\'' */
		if(*c == '\'') { memcpy(a.exec + k, "'\\''", 4); k += 4; }
		else if((unsigned char)*c >= ' ') a.exec[k++] = *c;
	}
	a.exec[k++] = '\'';
	a.exec[k] = 0;
	a.trackpad = OFN_POINTER;
	a.font = -1;
	a.cpu = CPU_HIGH;
	shell_launch(&a);
}
static void open_io(void) {
	static char line[2048];
	static size_t n;
	char b[512];
	ssize_t r;
	while(open_fd >= 0 && (r = read(open_fd, b, sizeof(b))) > 0)
		for(ssize_t i = 0; i < r; i++) {
			if(b[i] != '\n') { if(n + 1 < sizeof(line)) line[n++] = b[i]; continue; }
			line[n] = 0;
			n = 0;
			if(!strncmp(line, "open ", 5)) open_url(line + 5);
		}
}

static void load_tz(void) {
	if(getenv("TZ")) return;
	FILE * f = fopen("/etc/TZ", "r");
	char b[64];
	if(f && fgets(b, sizeof(b), f)) { b[strcspn(b, "\n")] = 0; if(b[0]) setenv("TZ", b, 1); }
	if(f) fclose(f);
	tzset();
}

int sketch_main(void);
int camera_main(void);   /* camera/camera.c */
int gallery_main(void);  /* gallery/gallery.c */

int main(int argc, char ** argv) {
	if(argc > 1 && !strcmp(argv[1], "--sketch")) return sketch_main();
	if(argc > 1 && !strcmp(argv[1], "--reset-tty")) { int kbd_reset_tty(void); return kbd_reset_tty(); }
	load_tz();
	if(!getenv("HOME")) setenv("HOME", "/root", 1);
	if(argc > 1 && !strcmp(argv[1], "--camera")) return camera_main();   /* the TZ for file names, HOME for settings */
	if(argc > 1 && !strcmp(argv[1], "--gallery")) return gallery_main(); /* the TZ for file times, HOME for the cache */
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGUSR1, on_usr1);

	lv_init();
	lv_tick_set_cb(tick_ms);
	lv_display_t * disp = lv_linux_fbdev_create();
	const char * fb = getenv("LV_FB");
	lv_linux_fbdev_set_file(disp, fb ? fb : "/dev/fb0");
	if(kbd_open() < 0) return 1;

	fonts_init();
	i18n_init();
	lv_obj_t * scr = lv_screen_active();
	lv_obj_remove_style_all(scr);
	lv_obj_set_style_bg_color(scr, C_BG, 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(scr, C_TEXT, 0);
	lv_obj_set_style_text_font(scr, font_14, 0);
	lv_obj_set_scrollable(scr, false);

	status_create(scr);
	volume_init();   /* level from /etc/e72-volume onto the card, if any */
	cpu_init();      /* the desktop's CPU mode (/etc/e72-cpu.conf) */
	g_body = lv_obj_create(scr);
	lv_obj_remove_style_all(g_body);
	lv_obj_set_size(g_body, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_pos(g_body, 0, BAR_H);
	lv_obj_set_scrollable(g_body, false);

	toast = lv_label_create(lv_layer_top());
	lv_obj_set_style_bg_color(toast, lv_color_hex(0x2b3540), 0);
	lv_obj_set_style_bg_opa(toast, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(toast, C_TEXT, 0);
	lv_obj_set_style_pad_all(toast, 6, 0);
	lv_obj_set_style_radius(toast, 6, 0);
	lv_obj_set_style_border_color(toast, C_ACCENT, 0);
	lv_obj_set_style_border_width(toast, 1, 0);
	lv_obj_align(toast, LV_ALIGN_BOTTOM_MID, 0, -HINT_H - 6);
	lv_obj_set_hidden(toast, true);

	home_create(g_body);
	term_init(scr);
	wifi_init(g_body);
	settings_init(g_body);
	sound_init(g_body);
	sms_init(g_body);
	phone_init(g_body);
	gps_init(g_body);
	timesrc_init();
	ofn_init(scr);
	open_init();
	shell_show(APP_HOME);
	lv_obj_move_foreground(toast);

	while(!quit) {
		kev_t ev;
		while(!quit && kbd_poll(&ev)) dispatch(&ev);
		term_io();
		wifi_io();
		task_reap();
		open_io();
		ofn_io(ofn_key);
		uint32_t idle = lv_timer_handler();
		if(idle > 100) idle = 100;
		if((int)idle > ofn_idle_ms()) idle = (uint32_t)ofn_idle_ms();
		/* wake at once on a key or on output from any terminal tab */
		struct pollfd p[1 + 8 + 1 + 1];
		int n = 0;
		if(kbd_fd() >= 0) p[n++] = (struct pollfd){.fd = kbd_fd(), .events = POLLIN};
		if(open_fd >= 0) p[n++] = (struct pollfd){.fd = open_fd, .events = POLLIN};
		n += term_pollfds(p + n, 7);
		n += wifi_pollfd(p + n);
		n += ofn_pollfd(p + n);
		poll(p, n, (int)idle);
	}
	task_end_all();
	unlink(OPEN_FIFO);
	/* blank our picture so the console redraws on a clean screen */
	lv_obj_clean(lv_layer_top());
	lv_obj_clean(scr);
	lv_refr_now(NULL);
	kbd_close();
	kbd_tty_restore();
	return 0;
}
