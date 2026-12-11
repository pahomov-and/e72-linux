/* SPDX-License-Identifier: MIT */
/* Full-screen programs (games, DOSBox, ScummVM, the browser). The shell steps aside while one runs: it
 * stops drawing, the program draws into the framebuffer and reads the same keypad (no grab), the shell
 * only watches for its own keys. On top of that:
 *
 * - A call (ringing, dialing, or a hidden call brought back with the Call key) stops the program
 *   (SIGSTOP to its process group), keeps a copy of its picture, takes the keypad (EVIOCGRAB, so the
 *   program does not get the call's keys later) and shows the call screen with the status bar. When the
 *   call screen goes (answered and hidden with Esc, or 2.5 s after the end) the picture is put back and
 *   the program goes on (SIGCONT).
 * - A new SMS: a short vibration and the lights; the screen stays the program's (the toast comes after).
 * - A one-touch key puts the program into the background: stopped, its picture kept (320x240x4 =
 *   300 KB). On the shell's screens the one-touch key then lists the programs in the background (and the
 *   terminal or the home screen); starting the same shortcut again also brings its program back. At most
 *   TASK_MAX at once; a stopped program costs its memory only (the swap can take it).
 *
 * The framebuffer has no panning here (virtual = visible size), so a copy of the visible lines is the
 * whole picture; a program that changes the video mode is not handled. */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define TASK_MAX 3
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_getfd
#define SYS_pidfd_getfd 438
#endif
#define SMS_STATE "/run/e72-phoned.state"

typedef struct {
	pid_t pid;       /* 0 = a free slot */
	app_t app;
	uint8_t * pic;   /* its picture when it left the screen, NULL = none */
} task_t;

static task_t bg[TASK_MAX];   /* in the background, stopped */

/* ---------- the framebuffer: a copy of the picture ---------- */

static uint8_t * fb_mem;
static size_t fb_len;

static bool fb_map(void) {
	if(fb_mem) return true;
	const char * path = getenv("LV_FB") ? getenv("LV_FB") : "/dev/fb0";
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if(fd < 0) return false;
	struct fb_var_screeninfo v;
	struct fb_fix_screeninfo f;
	if(ioctl(fd, FBIOGET_VSCREENINFO, &v) || ioctl(fd, FBIOGET_FSCREENINFO, &f)) { close(fd); return false; }
	size_t len = (size_t)f.line_length * v.yres;
	if(!len || len > f.smem_len) len = f.smem_len;
	void * m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if(m == MAP_FAILED) return false;
	fb_mem = m;
	fb_len = len;
	return true;
}

static uint8_t * fb_save(void) {
	if(!fb_map()) return NULL;
	uint8_t * p = malloc(fb_len);
	if(p) memcpy(p, fb_mem, fb_len);
	return p;
}

static void fb_restore(uint8_t * p) {
	if(p && fb_map()) memcpy(fb_mem, p, fb_len);
	free(p);
}

/* the shell's picture back over a program's */
static void shell_redraw(void) {
	lv_obj_invalidate(lv_screen_active());
	lv_obj_invalidate(lv_layer_top());
	lv_refr_now(NULL);
}

/* ---------- a call over the program ---------- */

static void grab(bool on) {
	if(kbd_fd() >= 0) ioctl(kbd_fd(), EVIOCGRAB, on ? 1 : 0);
}

/* e72-lights sees the keypad, which is grabbed now: let go for the injected wake-up event */
static void wake_lights_grabbed(void) {
	grab(false);
	shell_wake_lights();
	grab(true);
}

static void overlay_key(const kev_t * ev) {
	wake_lights_grabbed();
	if(phone_call_key(ev)) return;
	if(volume_key(ev, true)) return;
	if(menu_active()) { if(ev->code == K_CLOSE) menu_close(); else menu_key(ev); }
}

/* the program is stopped, its picture kept; the call screen runs as on the desktop until it goes */
static void call_over(pid_t pid) {
	kill(-pid, SIGSTOP);
	uint8_t * pic = fb_save();
	shell_wake_lights();   /* before the grab: e72-lights must see the injected event */
	grab(true);
	shell_redraw();
	while(!shell_quitting()) {
		kev_t ev;
		while(kbd_poll(&ev)) overlay_key(&ev);
		uint32_t idle = lv_timer_handler();   /* the call screen's own timer reads the call state */
		if(!phone_call_screen()) {
			if(menu_active()) menu_close();
			break;
		}
		struct pollfd p = {.fd = kbd_fd(), .events = POLLIN};
		poll(&p, 1, idle > 50 ? 50 : (int)idle);
	}
	grab(false);
	kbd_clear_sticky();
	fb_restore(pic);
	kill(-pid, SIGCONT);
}

/* ---------- keys while a program was stopped ---------- */

/* A stopped program's keypad descriptor still queues every key typed in the shell meanwhile; it would
 * act on all of them when it goes on. Before SIGCONT the shell takes a copy of that descriptor
 * (pidfd_getfd: the same open file, so the same evdev client queue) and reads the queue empty. */
static void drain_fd(pid_t pid, int fd) {
	int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
	if(pfd < 0) return;
	int cp = (int)syscall(SYS_pidfd_getfd, pfd, fd, 0);
	close(pfd);
	if(cp < 0) return;
	/* its file flags are the program's: no O_NONBLOCK change, read only what poll says is there */
	struct pollfd p = {.fd = cp, .events = POLLIN};
	struct input_event ev[64];
	for(int k = 0; k < 64 && poll(&p, 1, 0) > 0 && (p.revents & POLLIN); k++)
		if(read(cp, ev, sizeof(ev)) <= 0) break;
	close(cp);
}

static void drain_keys(pid_t pgid) {
	struct stat ks;
	if(kbd_fd() < 0 || fstat(kbd_fd(), &ks)) return;
	DIR * d = opendir("/proc");
	struct dirent * e;
	while(d && (e = readdir(d))) {
		pid_t pid = (pid_t)atoi(e->d_name);
		if(pid <= 0) continue;
		char path[64], buf[256];
		snprintf(path, sizeof(path), "/proc/%d/stat", pid);
		FILE * f = fopen(path, "r");
		if(!f) continue;
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[n] = 0;
		char * c = strrchr(buf, ')');   /* after the command name: state ppid pgrp */
		int ppid = 0, pgrp = 0;
		if(!c || sscanf(c + 1, " %*c %d %d", &ppid, &pgrp) != 2 || pgrp != pgid) continue;
		snprintf(path, sizeof(path), "/proc/%d/fd", pid);
		DIR * fds = opendir(path);
		struct dirent * fe;
		while(fds && (fe = readdir(fds))) {
			int fd = atoi(fe->d_name);
			if(fe->d_name[0] < '0' || fe->d_name[0] > '9') continue;
			struct stat st;
			snprintf(buf, sizeof(buf), "/proc/%d/fd/%d", pid, fd);
			if(!stat(buf, &st) && S_ISCHR(st.st_mode) && st.st_rdev == ks.st_rdev) drain_fd(pid, fd);
		}
		if(fds) closedir(fds);
	}
	if(d) closedir(d);
}

/* the program is stopped only with no key down: it has seen every release of what it saw pressed */
static void wait_released(void) {
	for(int k = 0; k < 30 && kbd_any_held(); k++) usleep(50000);
}

/* ---------- the program in the foreground ---------- */

static int sms_unread(void) {
	int n = 0;
	FILE * f = fopen(SMS_STATE, "r");
	if(f) { if(fscanf(f, "unread %d", &n) != 1) n = 0; fclose(f); }
	return n;
}

static int bg_count(void) {
	int n = 0;
	for(int i = 0; i < TASK_MAX; i++) if(bg[i].pid) n++;
	return n;
}

static void ofn_none(uint32_t code) { (void)code; }

enum { FG_EXITED, FG_BACKGROUND, FG_QUIT };

/* wait for the program in the foreground: until it exits, goes to the background or the shell quits */
static int fg_wait(pid_t pid, const app_t * a, int * status) {
	int tp = a->trackpad;
	ofn_set_active(tp);
	cpu_set_active(a->cpu);   /* the program's CPU mode while it runs */
	if(tp == OFN_POINTER || tp == OFN_ARROWS) ofn_uinput_open();
	int st = 0, sms_seen = sms_unread(), how = FG_EXITED;
	uint32_t term_at = 0, polled = 0, sms_at = 0, screen_at = 0;
	while(pid > 0) {
		pid_t r = waitpid(pid, &st, WNOHANG);
		if(r == pid || (r < 0 && errno != EINTR)) break;
		bool to_bg = false;
		kev_t ev;
		while(kbd_poll(&ev)) {
			if(volume_key(&ev, false)) continue;   /* the program owns the screen: no pop-up */
			if(ev.code == K_CLOSE && !term_at) { kill(-pid, SIGTERM); term_at = lv_tick_get(); }
			/* the navi centre (enter) clicks; the release is not a kbd event: short click */
			if(ev.code == LV_KEY_ENTER && ev.scan == NAVI_SCAN) { ofn_uinput_button(true); usleep(60000); ofn_uinput_button(false); }
			/* the Call key brings a hidden call screen back */
			if(ev.code == '\t') phone_call_unhide();
			if(ev.code >= K_F1 && ev.code < K_F1 + 8 && !term_at && !ev.repeat) to_bg = true;
		}
		if(to_bg) {
			if(bg_count() < TASK_MAX) {
				wait_released();
				kill(-pid, SIGSTOP);
				how = FG_BACKGROUND;
				break;
			}
			phone_vibrate(150);   /* no room: the screen is the program's, so a buzz says no */
		}
		uint32_t now = lv_tick_get();
		if(now - polled >= 250) {
			polled = now;
			phone_poll();   /* the call state and the ringing vibration (LVGL's timers are not running) */
			if(phone_call_screen() && !term_at) {
				call_over(pid);
				polled = lv_tick_get();
			}
		}
		if(now - sms_at >= 1000) {
			sms_at = now;
			int n = sms_unread();
			if(n > sms_seen) { phone_vibrate(300); shell_wake_lights(); }
			sms_seen = n;
		}
		/* X-E72-Screen=on: activity for e72-lights every 4 s, below the shortest dimming time Settings offer */
		if(a->screen_on && now - screen_at >= 4000) {
			screen_at = now;
			shell_wake_lights();
		}
		ofn_io(ofn_none);
		if(term_at && lv_tick_get() - term_at > 2000) kill(-pid, SIGKILL);
		struct pollfd p = {.fd = kbd_fd(), .events = POLLIN};
		poll(&p, 1, ofn_idle_ms() < 100 ? ofn_idle_ms() : 100);
		if(shell_quitting()) {
			kill(-pid, SIGTERM);
			waitpid(pid, &st, 0);
			how = FG_QUIT;
			break;
		}
	}
	kbd_clear_sticky();
	/* the virtual mouse stays while a program in the background has it open */
	if(how == FG_BACKGROUND || bg_count()) ofn_uinput_park();
	else ofn_uinput_close();
	ofn_set_active(-1);
	cpu_set_active(-1);
	*status = st;
	return how;
}

/* the program in the foreground until it ends or leaves; then the shell's screen again */
static void fg_run(pid_t pid, const app_t * a) {
	int st = 0, how = fg_wait(pid, a, &st);
	if(how == FG_BACKGROUND) {   /* stopped already */
		for(int i = 0; i < TASK_MAX; i++) {
			if(bg[i].pid) continue;
			bg[i].pid = pid;
			bg[i].app = *a;
			bg[i].pic = fb_save();
			break;
		}
		shell_redraw();
		shell_toast("%s: in the background", tr(a->name));
		return;
	}
	shell_redraw();
	if(how == FG_QUIT) return;
	if(WIFEXITED(st) && WEXITSTATUS(st) == 127) shell_toast("%s: not found", a->exec);
	else if(WIFEXITED(st) && WEXITSTATUS(st)) shell_toast("%s: exit %d", a->name, WEXITSTATUS(st));
}

/* a program from the background back to the screen */
static void resume(int i) {
	if(i < 0 || i >= TASK_MAX || !bg[i].pid) return;
	task_t t = bg[i];
	memset(&bg[i], 0, sizeof(bg[i]));
	fb_restore(t.pic);
	drain_keys(t.pid);
	kill(-t.pid, SIGCONT);
	fg_run(t.pid, &t.app);
}

void task_run(const app_t * a) {
	for(int i = 0; i < TASK_MAX; i++) {
		if(bg[i].pid && !strcmp(bg[i].app.id, a->id) && !strcmp(bg[i].app.exec, a->exec)) { resume(i); return; }
	}
	pid_t pid = fork();
	if(pid < 0) { shell_toast("fork failed"); return; }
	if(pid == 0) {
		setsid();
		if(a->cwd[0] && chdir(a->cwd)) {}
		int lf = open("/tmp/e72shell-apps.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
		if(lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
		signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL);
		/* the trackpad's mode for the program (X-E72-Trackpad): the SDL driver (e72fb) makes the navi centre
		 * Enter in arrows mode, a click in pointer mode */
		setenv("E72_TRACKPAD", a->trackpad == OFN_POINTER ? "pointer" : a->trackpad == OFN_ARROWS ? "arrows" : "off", 1);
		execl("/bin/sh", "sh", "-c", a->exec, (char *)NULL);
		_exit(127);
	}
	fg_run(pid, a);
}

/* ---------- the switcher (one-touch key on the shell's screens) ---------- */

/* where the one-touch key can go: the programs in the background, the terminal tabs (not the one shown),
 * the home screen (not from it). One place: straight there (home <-> the terminal, as before); more:
 * the list. */
enum { D_BG, D_TAB, D_HOME };
static struct { int kind, i; } dest[MENU_MAX];
static int ndest;

static void go(int k) {
	if(k < 0 || k >= ndest) return;
	if(dest[k].kind == D_BG) resume(dest[k].i);
	else if(dest[k].kind == D_TAB) term_open_tab(dest[k].i);
	else shell_show(APP_HOME);
}

static void add(int kind, int i) {
	if(ndest < MENU_MAX) { dest[ndest].kind = kind; dest[ndest].i = i; ndest++; }
}

/* a menu line: the hotkey on the first letter when it is a Latin one */
static void label(char * out, size_t n, const char * name) {
	bool latin = (name[0] | 0x20) >= 'a' && (name[0] | 0x20) <= 'z';
	snprintf(out, n, "%s%s", latin ? "&" : "", name);
}

bool task_switcher(int app) {
	ndest = 0;
	for(int i = 0; i < TASK_MAX; i++) if(bg[i].pid) add(D_BG, i);
	for(int i = 0; i < term_count(); i++) if(!(app == APP_TERM && i == term_current())) add(D_TAB, i);
	if(app != APP_HOME) add(D_HOME, 0);
	if(!ndest) return false;
	if(ndest == 1) { go(0); return true; }
	static char text[MENU_MAX][64];
	static const char * items[MENU_MAX];
	for(int k = 0; k < ndest; k++) {
		const char * name = dest[k].kind == D_BG ? bg[dest[k].i].app.name :
		                    dest[k].kind == D_TAB ? term_title(dest[k].i) : "Home";
		if(dest[k].kind == D_TAB && (!name[0] || !strcmp(name, "sh"))) name = "Terminal";
		label(text[k], sizeof(text[k]), name);
		items[k] = text[k];
	}
	menu_open(items, ndest, go);
	return true;
}

/* a program in the background that died anyway (the OOM killer, a kill from a terminal) */
void task_reap(void) {
	for(int i = 0; i < TASK_MAX; i++) {
		if(!bg[i].pid) continue;
		int st;
		if(waitpid(bg[i].pid, &st, WNOHANG) != bg[i].pid) continue;
		free(bg[i].pic);
		memset(&bg[i], 0, sizeof(bg[i]));
		if(!bg_count()) ofn_uinput_close();
	}
}

/* the shell quits: the programs in the background end too (a stopped one needs SIGCONT to see SIGTERM) */
void task_end_all(void) {
	for(int i = 0; i < TASK_MAX; i++) {
		if(!bg[i].pid) continue;
		kill(-bg[i].pid, SIGTERM);
		kill(-bg[i].pid, SIGCONT);
	}
	for(int i = 0; i < TASK_MAX; i++) {
		if(!bg[i].pid) continue;
		for(int k = 0; k < 20 && waitpid(bg[i].pid, NULL, WNOHANG) == 0; k++) usleep(100000);
		if(waitpid(bg[i].pid, NULL, WNOHANG) == 0) { kill(-bg[i].pid, SIGKILL); waitpid(bg[i].pid, NULL, 0); }
		free(bg[i].pic);
		memset(&bg[i], 0, sizeof(bg[i]));
	}
}
