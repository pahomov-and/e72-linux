/* SPDX-License-Identifier: MIT */
/* Sound test: a sine tone through the modem DSP's PCM ring (the project notes, docs/audio.md, stage 5).
 *
 * The E72 has no audio path of its own under Linux: sound goes through the modem DSP, which the modem
 * firmware (the e72rt runtime) drives. The player is a separate program, e72pcm (the modem runtime's
 * tree, linux/e5-cell/e72pcm.c, GPL-2.0, after the E6 port's audio.c): it opens the DSP's PCM stream,
 * channel and route, turns the output path on through the firmware's audio server and keeps the ring
 * filled with the tone; it also loads the ACodec clock module. This screen only starts it with the
 * chosen frequency, volume and duration, shows its state and stops it (SIGTERM: e72pcm closes the
 * stream properly). Its output goes to /tmp/e72pcm.log. */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROWH 22
#define PLAYER "/card/linux/cell/e72pcm"
#define LOG "/tmp/e72pcm.log"

static lv_obj_t * box;
static bool visible;
static int sel;
static pid_t pid;               /* the running player, 0 = none */
static bool stopping, restart;  /* SIGTERM sent; start again when it has ended (new frequency) */
static lv_timer_t * watch;
static char status[96] = "Enter: play";

static const int freqs[] = {250, 440, 500, 800, 1000, 1500, 2000, 3000, 4000};
#define NFREQ ((int)(sizeof(freqs) / sizeof(freqs[0])))
static int fsel = 4;            /* 1000 Hz */
static const int vols[] = {10, 25, 50, 75, 100};
#define NVOL ((int)(sizeof(vols) / sizeof(vols[0])))
static int vsel = 2;
static const int durs[] = {1, 2, 3, 5, 10, 0};   /* seconds; 0 = until Enter */
#define NDUR ((int)(sizeof(durs) / sizeof(durs[0])))
static int dsel = 2;
enum { R_PLAY, R_FREQ, R_VOL, R_DUR, NROWS };

static void draw(void);

/* the modem runtime is up: e72-mobile-boot.sh wrote its pid (it starts ~60 s after boot) and the
 * state (/run/e72-mobile/state) is not "stopped" */
static bool modem_up(void) {
	char st[32] = "";
	struct stat ps;
	if(stat("/run/e72-mobile/e72rt.pid", &ps)) return false;
	FILE * f = fopen("/run/e72-mobile/state", "r");
	if(!f) return false;
	if(!fgets(st, sizeof(st), f)) st[0] = 0;
	fclose(f);
	return st[0] && strncmp(st, "stopped", 7);
}

/* the last non-empty line of the player's log */
static void last_line(char * out, size_t n) {
	char buf[2048];
	out[0] = 0;
	int f = open(LOG, O_RDONLY | O_CLOEXEC);
	if(f < 0) return;
	off_t size = lseek(f, 0, SEEK_END);
	off_t from = size > (off_t)sizeof(buf) - 1 ? size - (off_t)sizeof(buf) + 1 : 0;
	ssize_t r = pread(f, buf, sizeof(buf) - 1, from);
	close(f);
	if(r <= 0) return;
	buf[r] = 0;
	while(r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' ')) buf[--r] = 0;
	char * l = strrchr(buf, '\n');
	snprintf(out, n, "%.*s", (int)n - 1, l ? l + 1 : buf);
}

static bool log_has(const char * what) {
	char buf[4096];
	int f = open(LOG, O_RDONLY | O_CLOEXEC);
	if(f < 0) return false;
	ssize_t r = read(f, buf, sizeof(buf) - 1);
	close(f);
	if(r <= 0) return false;
	buf[r] = 0;
	return strstr(buf, what) != NULL;
}

static void start(void) {
	if(!modem_up()) { snprintf(status, sizeof(status), "%s", _("modem runtime not running")); return; }
	if(access(PLAYER, X_OK)) { snprintf(status, sizeof(status), _("no %s"), PLAYER); return; }
	char f[16], v[16], t[16];
	snprintf(f, sizeof(f), "%d", freqs[fsel]);
	snprintf(v, sizeof(v), "%d", vols[vsel]);
	snprintf(t, sizeof(t), "%d", durs[dsel]);
	pid_t p = fork();
	if(p < 0) { snprintf(status, sizeof(status), "fork: %s", strerror(errno)); return; }
	if(p == 0) {
		setsid();
		int lf = open(LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if(lf >= 0) { dup2(lf, 1); dup2(lf, 2); }
		int nul = open("/dev/null", O_RDONLY);
		if(nul >= 0) dup2(nul, 0);
		signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL);
		execl(PLAYER, "e72pcm", "-q", "-f", f, "-v", v, "-t", t, (char *)NULL);
		_exit(127);
	}
	pid = p;
	stopping = false;
	snprintf(status, sizeof(status), _("starting %d Hz ..."), freqs[fsel]);
}

static void stop(void) {
	if(pid && !stopping) { kill(pid, SIGTERM); stopping = true; snprintf(status, sizeof(status), "%s", _("stopping ...")); }
}

/* every 200 ms while a player runs: started, ended, failed */
static void watch_cb(lv_timer_t * t) {
	(void)t;
	if(!pid) return;
	int st;
	pid_t r = waitpid(pid, &st, WNOHANG);
	if(r == 0) {
		if(!stopping && log_has("PLAYING")) snprintf(status, sizeof(status), _("playing %d Hz, volume %d%%"), freqs[fsel], vols[vsel]);
		if(visible) draw();
		return;
	}
	pid = 0;
	stopping = false;
	char l[80];
	last_line(l, sizeof(l));
	if(r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) snprintf(status, sizeof(status), "%s", _("stopped"));
	else if(r > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 127) snprintf(status, sizeof(status), _("cannot run %s"), PLAYER);
	else snprintf(status, sizeof(status), _("failed: %s"), l[0] ? l : LOG);
	if(restart) { restart = false; start(); }
	if(visible) draw();
}

static lv_obj_t * row(bool selected, const char * left, const char * right) {
	lv_obj_t * r = lv_obj_create(box);
	lv_obj_remove_style_all(r);
	lv_obj_set_size(r, LV_PCT(100), ROWH);
	lv_obj_set_style_radius(r, 4, 0);
	lv_obj_set_style_pad_hor(r, 6, 0);
	lv_obj_set_style_bg_color(r, C_ACCENT, 0);
	lv_obj_set_style_bg_opa(r, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	lv_obj_set_scrollable(r, false);
	lv_obj_t * l = lv_label_create(r);
	char b[96];
	lv_label_set_text(l, tr_label(left, b, sizeof(b)));
	lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
	if(right) {
		lv_obj_t * v = lv_label_create(r);
		lv_obj_set_style_text_color(v, selected ? C_TEXT : C_DIM, 0);
		lv_label_set_text(v, right);
		lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
	}
	return r;
}

static void draw(void) {
	if(!visible) return;
	lv_obj_clean(box);
	char f[32], v[32], d[32];
	snprintf(f, sizeof(f), "< %d Hz >", freqs[fsel]);
	snprintf(v, sizeof(v), "< %d %% >", vols[vsel]);
	if(durs[dsel]) snprintf(d, sizeof(d), "< %d s >", durs[dsel]); else snprintf(d, sizeof(d), "< %s >", _("until Enter"));
	row(sel == R_PLAY, pid ? LV_SYMBOL_STOP "  Stop" : LV_SYMBOL_PLAY "  Play tone", NULL);
	row(sel == R_FREQ, LV_SYMBOL_AUDIO "  Frequency", f);
	row(sel == R_VOL, LV_SYMBOL_VOLUME_MAX "  Volume", v);
	row(sel == R_DUR, LV_SYMBOL_LOOP "  Duration", d);
	lv_obj_t * s = lv_label_create(box);
	lv_obj_set_width(s, LV_PCT(100));
	lv_obj_set_style_pad_all(s, 6, 0);
	lv_obj_set_style_text_color(s, pid && !stopping ? C_OK : C_DIM, 0);
	lv_label_set_long_mode(s, LV_LABEL_LONG_WRAP);
	lv_label_set_text_fmt(s, "%s\n\n%s", status, _("A sine through the modem DSP's PCM stream (e72pcm). Needs "
	                                                 "the modem runtime (3G boot)."));
	shell_hint(pid ? "Enter: stop  Left/Right: change  Esc: back" : "Enter: play  Left/Right: change  Esc: back");
}

void sound_key(const kev_t * ev) {
	int step = 0;
	switch(ev->code) {
	case LV_KEY_UP: if(sel > 0) sel--; break;
	case LV_KEY_DOWN: if(sel < NROWS - 1) sel++; break;
	case LV_KEY_ESC: shell_back(); return;
	case K_CLOSE: shell_show(APP_HOME); return;
	case LV_KEY_LEFT: step = -1; break;
	case LV_KEY_RIGHT: step = 1; break;
	case LV_KEY_ENTER:
		if(sel == R_PLAY || pid) { if(pid) { restart = false; stop(); } else start(); }
		else step = 1;
		break;
	default: return;
	}
	if(step) {
		if(sel == R_FREQ) fsel = (fsel + step + NFREQ) % NFREQ;
		else if(sel == R_VOL) vsel = (vsel + step + NVOL) % NVOL;
		else if(sel == R_DUR) dsel = (dsel + step + NDUR) % NDUR;
		/* the player takes its settings at start: a running tone restarts with the new ones */
		if(pid && sel != R_PLAY && sel != R_DUR) { restart = true; stop(); }
	}
	draw();
}

void sound_show(bool on) {
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) { restart = false; stop(); return; }   /* leaving the screen ends the tone */
	if(!pid) snprintf(status, sizeof(status), "%s", modem_up() ? _("Enter: play") : _("modem runtime not running"));
	status_set_title(LV_SYMBOL_AUDIO " Sound test");
	draw();
}

void sound_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_set_style_pad_row(box, 1, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_hidden(box, true);
	watch = lv_timer_create(watch_cb, 200, NULL);
}
