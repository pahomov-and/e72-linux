/* SPDX-License-Identifier: MIT */
/* GPS: the position from the modem firmware's GPS (the receiver is a GPS5350 the firmware drives under the
 * e72rt runtime), through the service `e72-gps -d` (utils/e72-gps.c).
 *
 * On/off and the report interval go to /etc/e72-gps.conf (GPS=on|off, INTERVAL=<s>); the service re-reads
 * it on SIGHUP: off closes the session (the receiver goes back into reset) and ends the service. While on,
 * it writes /run/e72-gps.state on every report (state, position, satellites; see the utility) and NMEA to
 * /dev/gps0 for other programs (gpsd). This file: the screen (status, position, accuracy, altitude, speed,
 * course, GPS time, a bar per satellite), and the switch Settings and the status bar use. The shell starts
 * the service at start-up when the setting is on: it waits for the modem runtime by itself. */
#include "shell.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GPS_BIN "/usr/bin/e72-gps"
#define GCONF "/etc/e72-gps.conf"
#define GSTATE "/run/e72-gps.state"
#define GPID "/run/e72-gps.pid"
#define MAXSAT 16

typedef struct {
	char state[16];        /* "" = the service is not running */
	int interval;
	int view, used;
	bool have_pos, have_alt, have_eph, have_epv, have_move;
	double lat, lon, eph, alt, epv, speed, course;
	char time[32];
	int nsat;
	struct { int prn, used; double cn0, elev; } sat[MAXSAT];
	time_t age;            /* seconds since the last write */
} gps_t;

static lv_obj_t * box;
static bool visible;
static bool conf_on;
static int conf_interval = 1;
static gps_t g;

/* ---------- the service ---------- */
static void conf_load(void) {
	FILE * f = fopen(GCONF, "r");
	char l[64];
	conf_on = false;
	conf_interval = 1;
	while(f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if(!strncmp(l, "GPS=", 4)) conf_on = !strcmp(l + 4, "on");
		else if(!strncmp(l, "INTERVAL=", 9)) { conf_interval = atoi(l + 9); if(conf_interval < 1) conf_interval = 1; }
	}
	if(f) fclose(f);
}

static int service_pid(void) {
	FILE * f = fopen(GPID, "r");
	int p = 0;
	if(f) { if(fscanf(f, "%d", &p) != 1) p = 0; fclose(f); }
	return p > 0 && kill(p, 0) == 0 ? p : 0;
}

/* write the setting, then tell the service (SIGHUP) or start it */
static void apply(void) {
	FILE * f = fopen(GCONF ".tmp", "w");
	if(!f) { shell_toast(GCONF ": %s", strerror(errno)); return; }
	fprintf(f, "# written by e72shell (GPS, Settings), read by " GPS_BIN " -d\nGPS=%s\nINTERVAL=%d\n", conf_on ? "on" : "off",
	        conf_interval);
	fclose(f);
	rename(GCONF ".tmp", GCONF);
	int p = service_pid();
	if(p) { kill(p, SIGHUP); return; }
	if(!conf_on) return;
	if(access(GPS_BIN, X_OK)) { shell_toast(_("no %s"), GPS_BIN); return; }
	pid_t c = fork();   /* the service forks into the background itself */
	if(c == 0) {
		if(!freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) {}
		execl(GPS_BIN, "e72-gps", "-d", (char *)NULL);
		_exit(127);
	}
	if(c > 0) waitpid(c, NULL, 0);
}

bool gps_enabled(void) { return conf_on; }
int gps_interval(void) { return conf_interval; }
void gps_enable(bool on) {
	conf_on = on;
	apply();
	shell_toast(on ? _("GPS on: the receiver uses the battery\n(NMEA for programs: /dev/gps0)") : _("GPS off"));
}
void gps_set_interval(int s) {
	conf_interval = s;
	apply();
}

static void read_state(void) {
	memset(&g, 0, sizeof(g));
	if(!service_pid()) return;
	FILE * f = fopen(GSTATE, "r");
	if(!f) { snprintf(g.state, sizeof(g.state), "starting"); return; }
	struct stat st;
	if(!fstat(fileno(f), &st)) g.age = time(NULL) - st.st_mtime;
	char l[96];
	while(fgets(l, sizeof(l), f)) {
		char k[16];
		double v;
		if(sscanf(l, "%15s", k) != 1) continue;
		const char * a = l + strlen(k);
		if(!strcmp(k, "state")) sscanf(a, "%15s", g.state);
		else if(!strcmp(k, "interval")) g.interval = (int)atof(a);
		else if(!strcmp(k, "sats")) sscanf(a, "%d %d", &g.view, &g.used);
		else if(!strcmp(k, "time")) sscanf(a, "%31s", g.time);
		else if(!strcmp(k, "sat") && g.nsat < MAXSAT) {
			int prn, u;
			double c, e, z;
			if(sscanf(a, "%d %d %lf %lf %lf", &prn, &u, &c, &e, &z) == 5) {
				g.sat[g.nsat].prn = prn; g.sat[g.nsat].used = u; g.sat[g.nsat].cn0 = c; g.sat[g.nsat].elev = e;
				g.nsat++;
			}
		} else if(sscanf(a, "%lf", &v) == 1) {
			if(!strcmp(k, "lat")) { g.lat = v; g.have_pos = true; }
			else if(!strcmp(k, "lon")) g.lon = v;
			else if(!strcmp(k, "eph")) { g.eph = v; g.have_eph = true; }
			else if(!strcmp(k, "alt")) { g.alt = v; g.have_alt = true; }
			else if(!strcmp(k, "epv")) { g.epv = v; g.have_epv = true; }
			else if(!strcmp(k, "speed")) { g.speed = v; g.have_move = true; }
			else if(!strcmp(k, "course")) g.course = v;
		}
	}
	fclose(f);
	if(!strcmp(g.state, "fix") && !g.have_pos) snprintf(g.state, sizeof(g.state), "searching");
}

/* for the status bar: -1 = off, 0 = on without a position, 1 = a position, 2 = a problem */
int gps_indicator(void) {
	read_state();
	if(!g.state[0]) return -1;
	if(!strcmp(g.state, "fix")) return 1;
	if(!strcmp(g.state, "failed")) return 2;
	return 0;
}

/* one line for Settings: "" = off */
const char * gps_summary(void) {
	static char b[64];
	read_state();
	if(!g.state[0]) { b[0] = 0; return b; }
	if(!strcmp(g.state, "fix")) snprintf(b, sizeof(b), _("position, %d satellites"), g.used);
	else if(!strcmp(g.state, "searching")) snprintf(b, sizeof(b), _("searching, %d in view"), g.view);
	else if(!strcmp(g.state, "no-modem")) snprintf(b, sizeof(b), "%s", _("waiting for the modem"));
	else if(!strcmp(g.state, "failed")) snprintf(b, sizeof(b), "%s", _("no answer, retrying"));
	else snprintf(b, sizeof(b), "%s", _("starting..."));
	return b;
}

/* ---------- the screen ---------- */
static lv_obj_t * line(const char * left, const char * right, lv_color_t rc) {
	lv_obj_t * r = lv_obj_create(box);
	lv_obj_remove_style_all(r);
	lv_obj_set_size(r, LV_PCT(100), 17);
	lv_obj_set_style_pad_hor(r, 6, 0);
	lv_obj_set_scrollable(r, false);
	lv_obj_t * l = lv_label_create(r);
	lv_obj_set_style_text_color(l, C_DIM, 0);
	lv_label_set_text(l, left);
	lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
	lv_obj_t * v = lv_label_create(r);
	lv_obj_set_style_text_color(v, rc, 0);
	lv_label_set_text(v, right);
	lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
	return r;
}

static void deg(char * b, size_t n, double v, char pos, char neg) {
	snprintf(b, n, "%.6f\xc2\xb0 %c", v < 0 ? -v : v, v < 0 ? neg : pos);
}

/* a bar per satellite: height by C/N0 (0..50 dB-Hz), green = used in the fix */
static void sat_bars(void) {
	lv_obj_t * c = lv_obj_create(box);
	lv_obj_remove_style_all(c);
	lv_obj_set_size(c, LV_PCT(100), 58);
	lv_obj_set_scrollable(c, false);
	if(!g.nsat) {
		lv_obj_t * l = lv_label_create(c);
		lv_obj_set_width(l, LV_PCT(100));
		lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_text(l, _("no satellites in view yet (outdoors: a few minutes)"));
		lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
		return;
	}
	int w = (SCR_W - 12) / (g.nsat > 12 ? g.nsat : 12);
	for(int i = 0; i < g.nsat; i++) {
		int h = (int)(g.sat[i].cn0 * 40 / 50);
		if(h > 40) h = 40;
		if(h < 2) h = 2;
		lv_obj_t * b = lv_obj_create(c);
		lv_obj_remove_style_all(b);
		lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(b, g.sat[i].used ? C_OK : C_ACCENT, 0);
		lv_obj_set_style_radius(b, 2, 0);
		lv_obj_set_size(b, w - 4, h);
		lv_obj_set_pos(b, 6 + i * w + 2, 42 - h);
		lv_obj_t * l = lv_label_create(c);
		lv_obj_set_style_text_font(l, font_12, 0);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_text_fmt(l, "%d", g.sat[i].prn);
		lv_obj_set_pos(l, 6 + i * w + 2, 43);
	}
}

static void draw(void) {
	if(!visible) return;
	lv_obj_clean(box);
	char a[64], b[64];
	const char * st;
	lv_color_t sc = C_DIM;
	if(!g.state[0]) st = conf_on ? _("starting...") : _("GPS is off");
	else if(!strcmp(g.state, "fix")) {
		snprintf(a, sizeof(a), _("Position: %d of %d satellites"), g.used, g.view);
		st = a;
		sc = C_OK;
	} else if(!strcmp(g.state, "searching")) {
		snprintf(a, sizeof(a), _("Searching: %d satellites in view"), g.view);
		st = a;
		sc = C_ACCENT;
	} else if(!strcmp(g.state, "no-modem")) st = _("Waiting for the modem runtime");
	else if(!strcmp(g.state, "failed")) { st = _("The receiver did not answer, retrying"); sc = C_WARN; }
	else st = _("starting...");
	lv_obj_t * s = lv_label_create(box);
	lv_obj_set_width(s, LV_PCT(100));
	lv_obj_set_style_pad_hor(s, 6, 0);
	lv_obj_set_style_pad_bottom(s, 3, 0);
	lv_obj_set_style_text_font(s, font_20, 0);
	lv_obj_set_style_text_color(s, sc, 0);
	lv_label_set_long_mode(s, LV_LABEL_LONG_MODE_DOTS);
	lv_label_set_text(s, st);

	if(!g.state[0]) {
		lv_obj_t * t = lv_label_create(box);
		lv_obj_set_width(t, LV_PCT(100));
		lv_obj_set_style_pad_hor(t, 6, 0);
		lv_obj_set_style_text_color(t, C_DIM, 0);
		lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
		lv_label_set_text(t, _("Enter: turn on. The modem firmware runs the receiver; it uses the battery while on. "
		                       "Outdoors the first position takes a few minutes. Other programs get NMEA on "
		                       "/dev/gps0 (gpsd -n /dev/gps0)."));
		shell_hint(_("Enter: turn on   Esc: back"));
		return;
	}
	const char * none = "\xe2\x80\x94";   /* em dash */
	if(g.have_pos) deg(a, sizeof(a), g.lat, 'N', 'S'); else snprintf(a, sizeof(a), "%s", none);
	line(_("Latitude"), a, C_TEXT);
	if(g.have_pos) deg(a, sizeof(a), g.lon, 'E', 'W'); else snprintf(a, sizeof(a), "%s", none);
	line(_("Longitude"), a, C_TEXT);
	if(g.have_pos && g.have_eph) snprintf(a, sizeof(a), "\xc2\xb1%.0f %s", g.eph, _("m")); else snprintf(a, sizeof(a), "%s", none);
	line(_("Accuracy"), a, C_TEXT);
	if(g.have_pos && g.have_alt) {
		if(g.have_epv) snprintf(a, sizeof(a), "%.0f %s  \xc2\xb1%.0f %s", g.alt, _("m"), g.epv, _("m"));
		else snprintf(a, sizeof(a), "%.0f %s", g.alt, _("m"));
	} else snprintf(a, sizeof(a), "%s", none);
	line(_("Altitude"), a, C_TEXT);
	if(g.have_pos && g.have_move) snprintf(a, sizeof(a), "%.1f %s  %.0f\xc2\xb0", g.speed * 3.6, _("km/h"), g.course);
	else snprintf(a, sizeof(a), "%s", none);
	line(_("Speed, course"), a, C_TEXT);
	if(g.time[0] && strlen(g.time) >= 19) snprintf(b, sizeof(b), "%.10s %.8s", g.time, g.time + 11);
	else snprintf(b, sizeof(b), "%s", none);
	line(_("GPS time (UTC)"), b, C_TEXT);
	sat_bars();
	if(g.age > 15 + g.interval) {
		snprintf(a, sizeof(a), _("no report for %ld s"), (long)g.age);
		shell_hint(a);
	} else {
		snprintf(a, sizeof(a), _("Enter: turn off   every %d s   Esc: back"), g.interval ? g.interval : conf_interval);
		shell_hint(a);
	}
}

static void tick(lv_timer_t * t) {
	(void)t;
	if(!visible) return;
	read_state();
	draw();
}

void gps_key(const kev_t * ev) {
	switch(ev->code) {
	case LV_KEY_ESC: shell_back(); return;
	case K_CLOSE: shell_show(APP_HOME); return;
	case LV_KEY_ENTER: gps_enable(!conf_on); break;
	default: return;
	}
	read_state();
	draw();
}

void gps_show(bool on) {
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) return;
	conf_load();
	status_set_title(LV_SYMBOL_GPS " GPS");
	read_state();
	draw();
}

void gps_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_set_style_pad_row(box, 0, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_hidden(box, true);
	lv_timer_create(tick, 1000, NULL);
	conf_load();
	if(conf_on && !service_pid()) apply();   /* on since the last boot: the service waits for the modem */
}
