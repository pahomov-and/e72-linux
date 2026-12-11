/* SPDX-License-Identifier: MIT */
/* GPS and location: the screen, and the switches Settings and the status bar use.
 *
 * Everything comes from the location service `e72-gps -d` (utils/e72-gps.c, e72-loc.h): it keeps a position from
 * whatever there is - the GPS receiver (the modem firmware drives a GPS5350 under e72rt), that fix carried on
 * by speed and course for 30 s when it is lost, the Wi-Fi in view and the serving cell from what the phone has
 * learned and the OpenCellID database, and BeaconDB online when allowed - and learns every cell and access
 * point it meets, so the network works offline next time. It publishes /run/e72-gps.state every second and
 * NMEA on /dev/gps0 (gpsd -n /dev/gps0).
 *
 * The settings are /etc/e72-location.conf (0600: it holds the OpenCellID token): LOCATION (the service), GPS
 * (the receiver; on turns LOCATION on too), INTERVAL, WIFI, CELL, ONLINE, TOKEN. The service re-reads it on
 * SIGHUP (LOCATION=off ends it); the shell starts it when LOCATION is on, at start-up too (it waits for the
 * modem runtime itself). The files before it (/etc/e72-gps.conf, /etc/e72-cellpos.conf) are read when it is
 * missing and removed when it is written. */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GPS_BIN "/usr/bin/e72-gps"
#define CP_BIN "/usr/bin/e72-cellpos"
#define LCONF "/etc/e72-location.conf"
#define GSTATE "/run/e72-gps.state"
#define GPID "/run/e72-gps.pid"
#define CP_DB "/var/lib/e72-location/cells.bin"
#define FETCH_LOG "/run/e72-cellpos-fetch.log"
#define OCID_URL "https://opencellid.org/"
#define MAXSAT 16

typedef struct {
	char state[16];        /* the receiver; "" = the service is not running */
	int interval;
	int view, used;
	bool have_pos, have_alt, have_eph, have_epv, have_move;   /* the receiver's own fix */
	double lat, lon, eph, alt, epv, speed, course;
	char time[32];
	int nsat;
	struct { int prn, used; double cn0, elev; } sat[MAXSAT];
	bool pos;              /* the published position */
	char src[12];          /* gps, dr, wifi, cell, online */
	double plat, plon, pacc;
	int cells_located, cells_met, aps_located, aps_view, cell_now;
	time_t age;
} gps_t;

static lv_obj_t * box;
static bool visible;
static struct { bool location, gps, wifi, cell, online; int interval; char token[80]; } cf;
static gps_t g;
static pid_t fetch_pid;

/* ---------- the settings ---------- */
static bool onoff(const char * v) { return !strncmp(v, "on", 2); }
static void conf_load(void) {
	char l[160];
	cf.location = cf.gps = cf.online = false;
	cf.wifi = cf.cell = true;
	cf.interval = 1;
	cf.token[0] = 0;
	FILE * f = fopen(LCONF, "r");
	if(!f) {   /* the files before it */
		FILE * o = fopen("/etc/e72-gps.conf", "r");
		while(o && fgets(l, sizeof(l), o)) {
			if(!strncmp(l, "GPS=", 4)) cf.gps = cf.location = onoff(l + 4);
			else if(!strncmp(l, "INTERVAL=", 9)) cf.interval = atoi(l + 9);
		}
		if(o) fclose(o);
		o = fopen("/etc/e72-cellpos.conf", "r");
		while(o && fgets(l, sizeof(l), o)) {
			if(!strncmp(l, "CELLPOS=", 8)) cf.cell = onoff(l + 8);
			else if(!strncmp(l, "ONLINE=", 7)) cf.online = onoff(l + 7);
		}
		if(o) fclose(o);
	}
	while(f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if(!strncmp(l, "LOCATION=", 9)) cf.location = onoff(l + 9);
		else if(!strncmp(l, "GPS=", 4)) cf.gps = onoff(l + 4);
		else if(!strncmp(l, "INTERVAL=", 9)) cf.interval = atoi(l + 9);
		else if(!strncmp(l, "WIFI=", 5)) cf.wifi = onoff(l + 5);
		else if(!strncmp(l, "CELL=", 5)) cf.cell = onoff(l + 5);
		else if(!strncmp(l, "ONLINE=", 7)) cf.online = onoff(l + 7);
		else if(!strncmp(l, "TOKEN=", 6)) snprintf(cf.token, sizeof(cf.token), "%.79s", l + 6);
	}
	if(f) fclose(f);
	if(cf.gps) cf.location = true;
	if(cf.interval < 1) cf.interval = 1;
}

static int service_pid(void) {
	FILE * f = fopen(GPID, "r");
	int p = 0;
	if(f) { if(fscanf(f, "%d", &p) != 1) p = 0; fclose(f); }
	return p > 0 && kill(p, 0) == 0 ? p : 0;
}

/* write the settings, then tell the service (SIGHUP) or start it */
static void apply(void) {
	int fd = open(LCONF ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE * f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if(!f) { if(fd >= 0) close(fd); shell_toast(LCONF ": %s", strerror(errno)); return; }
	fprintf(f, "# written by e72shell (GPS, Settings), read by " GPS_BIN " -d and " CP_BIN "\n"
	        "LOCATION=%s\nGPS=%s\nINTERVAL=%d\nWIFI=%s\nCELL=%s\nONLINE=%s\nTOKEN=%s\n", cf.location ? "on" : "off",
	        cf.gps ? "on" : "off", cf.interval, cf.wifi ? "on" : "off", cf.cell ? "on" : "off", cf.online ? "on" : "off", cf.token);
	fclose(f);
	rename(LCONF ".tmp", LCONF);
	unlink("/etc/e72-gps.conf");
	unlink("/etc/e72-cellpos.conf");
	int p = service_pid();
	if(p) { kill(p, SIGHUP); return; }
	if(!cf.location) return;
	if(access(GPS_BIN, X_OK)) { shell_toast(_("no %s"), GPS_BIN); return; }
	pid_t c = fork();   /* the service forks into the background itself */
	if(c == 0) {
		if(!freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) {}
		execl(GPS_BIN, "e72-gps", "-d", (char *)NULL);
		_exit(127);
	}
	if(c > 0) waitpid(c, NULL, 0);
}

bool gps_loc_enabled(void) { return cf.location; }
void gps_loc_enable(bool on) {
	cf.location = on;
	if(!on) cf.gps = false;
	apply();
	shell_toast(on ? _("Location on: Wi-Fi and the cell network (GPS for precision)") : _("Location off"));
}
bool gps_enabled(void) { return cf.gps; }
void gps_enable(bool on) {
	cf.gps = on;
	if(on) cf.location = true;
	apply();
	shell_toast(on ? _("GPS on: the receiver uses the battery\n(NMEA for programs: /dev/gps0)") : _("GPS off"));
}
bool gps_opt(int o) { return o == GO_WIFI ? cf.wifi : o == GO_CELL ? cf.cell : cf.online; }
void gps_opt_set(int o, bool on) {
	if(o == GO_WIFI) cf.wifi = on; else if(o == GO_CELL) cf.cell = on; else cf.online = on;
	apply();
	if(o == GO_ONLINE && on)
		shell_toast("%s", _("Online: the serving cell and the Wi-Fi in view go to beacondb.net\n(when the phone does not know the place)"));
}
int gps_interval(void) { return cf.interval; }
void gps_set_interval(int s) { cf.interval = s; apply(); }
const char * gps_token(void) { return cf.token; }
void gps_set_token(const char * t) {
	snprintf(cf.token, sizeof(cf.token), "%s", t);
	apply();
	shell_toast("%s", t[0] ? _("OpenCellID token saved: the cell database will be downloaded") : _("OpenCellID token removed"));
}
/* the OpenCellID site in the browser: log in, copy the token */
void gps_web(void) {
	app_t a;
	memset(&a, 0, sizeof(a));
	snprintf(a.id, sizeof(a.id), "browser");
	snprintf(a.name, sizeof(a.name), "OpenCellID");
	snprintf(a.exec, sizeof(a.exec), "e72-browser " OCID_URL);
	a.trackpad = OFN_POINTER;
	a.font = -1;
	a.cpu = CPU_HIGH;
	shell_launch(&a);
}
int gps_netloc_db(void) {
	FILE * f = fopen(CP_DB, "rb");
	char m[8];
	uint32_t n = 0;
	int r = -1;
	if(f) { if(fread(m, 8, 1, f) == 1 && !memcmp(m, "E72CELL1", 8) && fread(&n, 4, 1, f) == 1) r = (int)n; fclose(f); }
	return r;
}
bool gps_db_running(void) {
	if(fetch_pid && waitpid(fetch_pid, NULL, WNOHANG) == fetch_pid) {
		fetch_pid = 0;
		char l[160] = "", last[160] = "";
		FILE * f = fopen(FETCH_LOG, "r");
		while(f && fgets(l, sizeof(l), f)) if(l[0] != '\n') snprintf(last, sizeof(last), "%s", l);
		if(f) fclose(f);
		last[strcspn(last, "\n")] = 0;
		shell_toast("OpenCellID: %s", last[0] ? last : "?");
	}
	return fetch_pid != 0;
}
void gps_db_update(void) {
	if(fetch_pid) return;
	if(!cf.token[0]) { shell_toast("%s", _("Enter the OpenCellID token first")); return; }
	fetch_pid = fork();
	if(fetch_pid == 0) {
		int fd = open(FETCH_LOG, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if(fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
		execl(CP_BIN, "e72-cellpos", "fetch", (char *)NULL);
		_exit(127);
	}
	if(fetch_pid < 0) fetch_pid = 0;
	else shell_toast("%s", _("downloading the cell database (a few minutes)..."));
}

/* ---------- the service's state ---------- */
static void read_state(void) {
	memset(&g, 0, sizeof(g));
	if(!service_pid()) return;
	FILE * f = fopen(GSTATE, "r");
	if(!f) { snprintf(g.state, sizeof(g.state), "starting"); return; }
	struct stat st;
	if(!fstat(fileno(f), &st)) g.age = time(NULL) - st.st_mtime;
	char l[128];
	while(fgets(l, sizeof(l), f)) {
		char k[16];
		double v;
		if(sscanf(l, "%15s", k) != 1) continue;
		const char * a = l + strlen(k);
		if(!strcmp(k, "state")) sscanf(a, "%15s", g.state);
		else if(!strcmp(k, "interval")) g.interval = (int)atof(a);
		else if(!strcmp(k, "sats")) sscanf(a, "%d %d", &g.view, &g.used);
		else if(!strcmp(k, "time")) sscanf(a, "%31s", g.time);
		else if(!strcmp(k, "pos")) g.pos = sscanf(a, "%11s %lf %lf %lf", g.src, &g.plat, &g.plon, &g.pacc) == 4;
		else if(!strcmp(k, "learned")) sscanf(a, "%d %d %d", &g.cells_located, &g.cells_met, &g.aps_located);
		else if(!strcmp(k, "wifi")) g.aps_view = atoi(a);
		else if(!strcmp(k, "cell")) g.cell_now = atoi(a);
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
}

static const char * src_name(const char * s) {
	return !strcmp(s, "gps") ? "GPS" : !strcmp(s, "dr") ? _("estimated") : !strcmp(s, "wifi") ? "Wi-Fi" :
	       !strcmp(s, "cell") ? _("cell") : !strcmp(s, "online") ? _("online") : s;
}

/* for the status bar: -1 off, 0 no position, 1 GPS, 2 the receiver fails, 3 Wi-Fi / online, 4 cell / estimated */
int gps_indicator(void) {
	read_state();
	if(!g.state[0]) return -1;
	if(g.pos) return !strcmp(g.src, "gps") ? 1 : !strcmp(g.src, "wifi") || !strcmp(g.src, "online") ? 3 : 4;
	return !strcmp(g.state, "failed") ? 2 : 0;
}

/* for Settings: the published position ("Wi-Fi ±87 m"), "" = off */
const char * gps_summary(void) {
	static char b[64];
	read_state();
	if(!g.state[0]) { b[0] = 0; return b; }
	if(g.pos) snprintf(b, sizeof(b), "%s \xc2\xb1%.0f %s", src_name(g.src), g.pacc, _("m"));
	else snprintf(b, sizeof(b), "%s", _("searching"));
	return b;
}
/* the receiver alone, "" = off */
const char * gps_receiver_summary(void) {
	static char b[64];
	read_state();
	b[0] = 0;
	if(!g.state[0] || !cf.gps || !strcmp(g.state, "off")) return b;
	if(!strcmp(g.state, "fix")) snprintf(b, sizeof(b), _("%d sat."), g.used);   /* short: the row's label is long */
	else if(!strcmp(g.state, "searching")) snprintf(b, sizeof(b), _("%d in view"), g.view);
	else if(!strcmp(g.state, "no-modem")) snprintf(b, sizeof(b), "%s", _("no modem"));
	else if(!strcmp(g.state, "failed")) snprintf(b, sizeof(b), "%s", _("no answer"));
	else snprintf(b, sizeof(b), "%s", _("starting..."));
	return b;
}
void gps_learned(int * cells, int * aps) { read_state(); *cells = g.cells_located; *aps = g.aps_located; }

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

static void deg(char * b, size_t n, double v, char pos, char neg, bool approx) {
	snprintf(b, n, "%s%.6f\xc2\xb0 %c", approx ? "\xe2\x89\x88 " : "", v < 0 ? -v : v, v < 0 ? neg : pos);
}

static lv_obj_t * text(const char * t, lv_color_t c) {
	lv_obj_t * l = lv_label_create(box);
	lv_obj_set_width(l, LV_PCT(100));
	lv_obj_set_style_pad_hor(l, 6, 0);
	lv_obj_set_style_pad_top(l, 4, 0);
	lv_obj_set_style_text_color(l, c, 0);
	lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	lv_label_set_text(l, t);
	return l;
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
	char a[96], b[128];
	const char * st;
	lv_color_t sc = C_DIM;
	bool gpsfix = g.pos && !strcmp(g.src, "gps");
	if(!g.state[0]) st = cf.location ? _("starting...") : _("Location is off");
	else if(gpsfix) { snprintf(a, sizeof(a), _("GPS: %d of %d satellites"), g.used, g.view); st = a; sc = C_OK; }
	else if(g.pos) {
		snprintf(a, sizeof(a), "%s \xc2\xb1%.0f %s", src_name(g.src), g.pacc, _("m"));
		st = a;
		sc = !strcmp(g.src, "wifi") || !strcmp(g.src, "online") ? C_ACCENT : C_WARN;
	} else if(cf.gps && !strcmp(g.state, "searching")) { snprintf(a, sizeof(a), _("Searching: %d satellites in view"), g.view); st = a; sc = C_ACCENT; }
	else if(!strcmp(g.state, "failed")) { st = _("The receiver did not answer, retrying"); sc = C_WARN; }
	else st = _("Searching...");
	lv_obj_t * s = lv_label_create(box);
	lv_obj_set_width(s, LV_PCT(100));
	lv_obj_set_style_pad_hor(s, 6, 0);
	lv_obj_set_style_pad_bottom(s, 3, 0);
	lv_obj_set_style_text_font(s, font_20, 0);
	lv_obj_set_style_text_color(s, sc, 0);
	lv_label_set_long_mode(s, LV_LABEL_LONG_MODE_DOTS);
	lv_label_set_text(s, st);

	if(!g.state[0]) {
		text(_("Enter: GPS on. Location finds the phone from Wi-Fi and the cell network as well, and learns them, "
		       "so it keeps going without the GPS and offline (Settings -> GPS). Other programs get NMEA on "
		       "/dev/gps0 (gpsd -n /dev/gps0)."), C_DIM);
		shell_hint(_("Enter: turn on   Esc: back"));
		return;
	}
	const char * none = "\xe2\x80\x94";   /* em dash */
	lv_color_t pc = gpsfix ? C_TEXT : sc;
	if(g.pos) deg(a, sizeof(a), g.plat, 'N', 'S', !gpsfix); else snprintf(a, sizeof(a), "%s", none);
	line(_("Latitude"), a, pc);
	if(g.pos) deg(a, sizeof(a), g.plon, 'E', 'W', !gpsfix); else snprintf(a, sizeof(a), "%s", none);
	line(_("Longitude"), a, pc);
	if(g.pos) snprintf(a, sizeof(a), "\xc2\xb1%.0f %s  (%s)", g.pacc, _("m"), src_name(g.src)); else snprintf(a, sizeof(a), "%s", none);
	line(_("Accuracy"), a, pc);
	if(gpsfix && g.have_alt) {
		if(g.have_epv) snprintf(a, sizeof(a), "%.0f %s  \xc2\xb1%.0f %s", g.alt, _("m"), g.epv, _("m"));
		else snprintf(a, sizeof(a), "%.0f %s", g.alt, _("m"));
	} else snprintf(a, sizeof(a), "%s", none);
	line(_("Altitude"), a, C_TEXT);
	if(gpsfix && g.have_move) snprintf(a, sizeof(a), "%.1f %s  %.0f\xc2\xb0", g.speed * 3.6, _("km/h"), g.course);
	else snprintf(a, sizeof(a), "%s", none);
	line(_("Speed, course"), a, C_TEXT);
	if(cf.gps) {
		if(g.time[0] && strlen(g.time) >= 19) snprintf(b, sizeof(b), "%.10s %.8s", g.time, g.time + 11);
		else snprintf(b, sizeof(b), "%s", none);
		line(_("GPS time (UTC)"), b, C_TEXT);
		sat_bars();
		snprintf(a, sizeof(a), _("Enter: GPS off   every %d s   Esc: back"), g.interval ? g.interval : cf.interval);
	} else {
		snprintf(b, sizeof(b), _("Wi-Fi: %d in view   cell: %s"), g.aps_view, g.cell_now ? _("yes") : _("no"));
		text(b, C_DIM);
		snprintf(b, sizeof(b), _("Known to the phone: cells %d, Wi-Fi access points %d. GPS receiver off."), g.cells_located, g.aps_located);
		text(b, C_DIM);
		snprintf(a, sizeof(a), "%s", _("Enter: GPS on   Esc: back"));
	}
	if(g.age > 15) {
		snprintf(b, sizeof(b), _("no report for %ld s"), (long)g.age);
		shell_hint(b);
	} else shell_hint(a);
}

static void tick(lv_timer_t * t) {
	(void)t;
	gps_db_running();   /* a finished download: a toast */
	if(!visible) return;
	read_state();
	draw();
}

void gps_key(const kev_t * ev) {
	switch(ev->code) {
	case LV_KEY_ESC: shell_back(); return;
	case K_CLOSE: shell_show(APP_HOME); return;
	case LV_KEY_ENTER: gps_enable(!cf.gps); break;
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
	if(cf.location && !service_pid()) apply();   /* on since the last boot: the service waits for the modem */
}
