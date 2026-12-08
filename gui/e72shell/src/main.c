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

/* full-screen program: the shell steps aside (stops reading keys and drawing),
 * waits for it, then takes the screen back */
static void ofn_none(uint32_t code) { (void)code; }

static void run_fullscreen(const app_t * a) {
	/* the app's trackpad mode; pointer/arrows reach it as a uinput device */
	int tp = a->trackpad;
	ofn_set_active(tp);
	cpu_set_active(a->cpu);   /* the program's CPU mode while it runs */
	if(tp == OFN_POINTER || tp == OFN_ARROWS) ofn_uinput_open();
	pid_t pid = fork();
	if(pid == 0) {
		setsid();
		if(a->cwd[0] && chdir(a->cwd)) {}
		int lf = open("/tmp/e72shell-apps.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
		if(lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
		signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL);
		execl("/bin/sh", "sh", "-c", a->exec, (char *)NULL);
		_exit(127);
	}
	/* the program reads the same keypad (no grab); we only watch for the red
	 * key held = close it: SIGTERM to its group, SIGKILL 2 s later */
	int st = 0;
	uint32_t term_at = 0;
	while(pid > 0) {
		pid_t r = waitpid(pid, &st, WNOHANG);
		if(r == pid || (r < 0 && errno != EINTR)) break;
		kev_t ev;
		while(kbd_poll(&ev)) {
			if(volume_key(&ev, false)) continue;   /* the app owns the screen: no pop-up */
			if(ev.code == K_CLOSE && !term_at){ kill(-pid, SIGTERM); term_at = tick_ms(); }
			/* the navi centre (enter) clicks; the release is not a kbd event: short click */
			if(ev.code == LV_KEY_ENTER && ev.scan == NAVI_SCAN) { ofn_uinput_button(true); usleep(60000); ofn_uinput_button(false); }
		}
		ofn_io(ofn_none);
		if(term_at && tick_ms() - term_at > 2000) kill(-pid, SIGKILL);
		struct pollfd p = {.fd = kbd_fd(), .events = POLLIN};
		poll(&p, 1, ofn_idle_ms() < 100 ? ofn_idle_ms() : 100);
		if(quit) { kill(-pid, SIGTERM); waitpid(pid, &st, 0); break; }
	}
	kbd_clear_sticky();
	ofn_uinput_close();
	ofn_set_active(-1);
	cpu_set_active(-1);
	lv_obj_invalidate(lv_screen_active());
	lv_obj_invalidate(lv_layer_top());
	lv_refr_now(NULL);
	if(pid < 0) shell_toast("fork failed");
	else if(WIFEXITED(st) && WEXITSTATUS(st) == 127) shell_toast("%s: not found", a->exec);
	else if(WIFEXITED(st) && WEXITSTATUS(st)) shell_toast("%s: exit %d", a->name, WEXITSTATUS(st));
}

static int app = APP_HOME, back_to = APP_HOME;

/* Esc from Wi-Fi or Sound test: back to Settings when it was opened from there, else home */
void shell_back(void) { shell_show(back_to); }

void shell_show(int which) {
	back_to = (app == APP_SETTINGS && (which == APP_WIFI || which == APP_SOUND)) ? APP_SETTINGS : APP_HOME;
	app = which;
	if(which != APP_TERM) { ofn_set_active(-1); cpu_set_active(-1); }   /* the shell's screens: the desktop's modes */
	term_show(which == APP_TERM);
	wifi_show(which == APP_WIFI);
	settings_show(which == APP_SETTINGS);
	sound_show(which == APP_SOUND);
	sms_show(which == APP_SMS);
	phone_show(which == APP_PHONE);
	home_show(which == APP_HOME);
}

void shell_launch(const app_t * a) {
	if(!strcmp(a->builtin, "term")) { term_open(); return; }
	if(!strcmp(a->builtin, "wifi")) { shell_show(APP_WIFI); return; }
	if(!strcmp(a->builtin, "settings")) { shell_show(APP_SETTINGS); return; }
	if(!strcmp(a->builtin, "sound")) { shell_show(APP_SOUND); return; }
	if(!strcmp(a->builtin, "sms")) { shell_show(APP_SMS); return; }
	if(!strcmp(a->builtin, "phone")) { shell_show(APP_PHONE); return; }
	if(a->builtin[0]) { shell_toast("%s: unknown built-in", a->name); return; }
	if(a->terminal) { term_new(a->name, a->exec, a->cwd, a->trackpad, a->font, a->cpu); return; }
	run_fullscreen(a);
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
	else if(app == APP_WIFI) { if(ev->code == K_CLOSE) shell_show(APP_HOME); else wifi_key(ev); }
	else home_key(ev);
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

int main(int argc, char ** argv) {
	if(argc > 1 && !strcmp(argv[1], "--sketch")) return sketch_main();
	if(argc > 1 && !strcmp(argv[1], "--reset-tty")) { int kbd_reset_tty(void); return kbd_reset_tty(); }
	load_tz();
	if(!getenv("HOME")) setenv("HOME", "/root", 1);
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
	ofn_init(scr);
	shell_show(APP_HOME);
	lv_obj_move_foreground(toast);

	while(!quit) {
		kev_t ev;
		while(!quit && kbd_poll(&ev)) dispatch(&ev);
		term_io();
		wifi_io();
		ofn_io(ofn_key);
		uint32_t idle = lv_timer_handler();
		if(idle > 100) idle = 100;
		if((int)idle > ofn_idle_ms()) idle = (uint32_t)ofn_idle_ms();
		/* wake at once on a key or on output from any terminal tab */
		struct pollfd p[1 + 8 + 1];
		int n = 0;
		if(kbd_fd() >= 0) p[n++] = (struct pollfd){.fd = kbd_fd(), .events = POLLIN};
		n += term_pollfds(p + n, 7);
		n += wifi_pollfd(p + n);
		n += ofn_pollfd(p + n);
		poll(p, n, (int)idle);
	}
	/* blank our picture so the console redraws on a clean screen */
	lv_obj_clean(lv_layer_top());
	lv_obj_clean(scr);
	lv_refr_now(NULL);
	kbd_close();
	kbd_tty_restore();
	return 0;
}
