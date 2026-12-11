/* SPDX-License-Identifier: MIT */
/* Settings: time zone (tzdata names, type to filter), date and time by hand,
 * NTP sync now.
 *
 * The zone goes to /etc/TZ (a tzdata name, musl resolves it in
 * /usr/share/zoneinfo; /etc/profile.d/e72-tz.sh exports it) and /etc/localtime.
 * Choosing one removes /etc/TZ.e72auto, so the boot no longer replaces it with
 * Symbian's plain UTC offset. There is no RTC: a clock set by hand lasts until
 * the next boot (then Symbian's clock or NTP).
 *
 * Mobile data: on/off and the APN go to /etc/e72-mobile.conf; the daemon /usr/bin/e72-gprsd
 * (utils/e72-gprsd.c) re-reads it on SIGHUP and connects by itself once the modem is registered. Its
 * state (/run/e72-gprsd.state) is shown next to the switch.
 *
 * GPS and location (gps.c: /etc/e72-location.conf, the service e72-gps -d): location, the GPS receiver, Wi-Fi /
 * cell / online positioning, the report interval, the GPS screen, the OpenCellID token (a text field, as the
 * APN) and its site in the browser, the cell database download, what the phone learned. */
#include "shell.h"
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <math.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ZDIR "/usr/share/zoneinfo"
#define ROWH 22
#define VIS ((SCR_H - BAR_H - HINT_H - 4) / ROWH)

enum { S_TOP, S_SEC, S_ZONE, S_TIME, S_TEXT, S_PICK };
static int mode, sel, sec;   /* sel: the row in the section (S_SEC) or the section (S_TOP) */
static int top_sel;
static bool resume;   /* a row opened another screen: come back into the section */
static lv_obj_t * box;
static bool visible;
static char zone[64];

/* ---------- zone list ---------- */
typedef struct { char name[40]; int off; bool have_off; } zone_t;
static zone_t * zones;
static int nzones, shown[700], nshown, zsel, ztop;
static char filter[24];

static void scan_dir(const char * rel) {
	char p[256];
	snprintf(p, sizeof(p), ZDIR "/%s", rel);
	DIR * d = opendir(p);
	struct dirent * e;
	while(d && (e = readdir(d))) {
		const char * n = e->d_name;
		if(n[0] == '.' || !strcmp(n, "posix") || !strcmp(n, "right") || !strcmp(n, "posixrules") ||
		   !strcmp(n, "localtime") || !strcmp(n, "Factory") || strchr(n, '.')) continue;
		char r[128];
		snprintf(r, sizeof(r), "%s%s%s", rel, rel[0] ? "/" : "", n);
		snprintf(p, sizeof(p), ZDIR "/%s", r);
		struct stat st;
		if(stat(p, &st)) continue;
		if(S_ISDIR(st.st_mode)) { scan_dir(r); continue; }
		FILE * f = fopen(p, "rb");
		char m[4] = "";
		if(f) { if(fread(m, 1, 4, f) != 4) m[0] = 0; fclose(f); }
		if(memcmp(m, "TZif", 4) || strlen(r) >= sizeof(zones[0].name) || nzones >= 700) continue;
		snprintf(zones[nzones].name, sizeof(zones[0].name), "%s", r);
		zones[nzones++].have_off = false;
	}
	if(d) closedir(d);
}

static int zcmp(const void * a, const void * b) { return strcmp(((const zone_t *)a)->name, ((const zone_t *)b)->name); }

static void load_zones(void) {
	if(zones) return;
	zones = calloc(700, sizeof(zone_t));
	nzones = 0;
	scan_dir("");
	qsort(zones, (size_t)nzones, sizeof(zone_t), zcmp);
}

/* "new york" matches America/New_York */
static bool zmatch(const char * name) {
	if(!filter[0]) return true;
	char a[40], b[24];
	size_t i;
	for(i = 0; name[i] && i < sizeof(a) - 1; i++) a[i] = name[i] == '_' ? ' ' : name[i];
	a[i] = 0;
	for(i = 0; filter[i] && i < sizeof(b) - 1; i++) b[i] = filter[i] == '_' ? ' ' : filter[i];
	b[i] = 0;
	return strcasestr(a, b) != NULL;
}

static void zfilter(void) {
	nshown = 0;
	for(int i = 0; i < nzones && nshown < 700; i++) if(zmatch(zones[i].name)) shown[nshown++] = i;
	if(zsel >= nshown) zsel = nshown ? nshown - 1 : 0;
}

static int offset_of(const char * tz) {
	char * old = getenv("TZ") ? strdup(getenv("TZ")) : NULL;
	setenv("TZ", tz, 1); tzset();
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	if(old) { setenv("TZ", old, 1); free(old); } else unsetenv("TZ");
	tzset();
	return (int)tm.tm_gmtoff;
}

static void fmt_off(int off, char * o, size_t n) {
	int a = off < 0 ? -off : off;
	snprintf(o, n, "UTC%c%02d:%02d", off < 0 ? '-' : '+', a / 3600, a / 60 % 60);
}

static void read_zone(void) {
	FILE * f = fopen("/etc/TZ", "r");
	zone[0] = 0;
	if(f) { if(fgets(zone, sizeof(zone), f)) zone[strcspn(zone, "\n")] = 0; fclose(f); }
	if(!zone[0]) snprintf(zone, sizeof(zone), "UTC");
}

static void set_zone(const char * z) {
	FILE * f = fopen("/etc/TZ", "w");
	if(!f) { shell_toast("/etc/TZ: %s", strerror(errno)); return; }
	fprintf(f, "%s\n", z);
	fclose(f);
	unlink("/etc/TZ.e72auto");                 /* the boot keeps the user's zone */
	char p[128];
	snprintf(p, sizeof(p), ZDIR "/%s", z);
	unlink("/etc/localtime");
	if(symlink(p, "/etc/localtime")) {}
	setenv("TZ", z, 1);
	tzset();
	snprintf(zone, sizeof(zone), "%s", z);
	shell_toast(_("time zone %s\n(open terminal tabs keep the old one)"), z);
}

/* ---------- date / time editor ---------- */
static struct tm ed;
static int efield;   /* 0 year 1 month 2 day 3 hour 4 minute */

static void ed_add(int d) {
	switch(efield) {
	case 0: ed.tm_year += d; if(ed.tm_year < 125) ed.tm_year = 125; break;   /* >= 2025 */
	case 1: ed.tm_mon = ((ed.tm_mon + d) % 12 + 12) % 12; break;
	case 2: ed.tm_mday += d; if(ed.tm_mday < 1) ed.tm_mday = 31; if(ed.tm_mday > 31) ed.tm_mday = 1; break;
	case 3: ed.tm_hour = ((ed.tm_hour + d) % 24 + 24) % 24; break;
	case 4: ed.tm_min = ((ed.tm_min + d) % 60 + 60) % 60; break;
	}
	/* normalise the day (31 feb -> last day) */
	static const int dim[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	int y = ed.tm_year + 1900, m = dim[ed.tm_mon] + (ed.tm_mon == 1 && (y % 4 == 0 && (y % 100 || y % 400 == 0)));
	if(ed.tm_mday > m) ed.tm_mday = efield == 2 && d > 0 ? 1 : m;
}

static void ed_apply(void) {
	struct tm t = ed;
	t.tm_sec = 0; t.tm_isdst = -1;
	time_t s = mktime(&t);
	struct timespec ts = {.tv_sec = s};
	if(s == (time_t)-1 || clock_settime(CLOCK_REALTIME, &ts)) shell_toast(_("set clock: %s"), strerror(errno));
	else { timesrc_note("manual"); shell_toast("%s", _("clock set (until the next boot: no RTC)")); }
}

/* ---------- ntp: timesrc.c ---------- */
static void ntp_start(void) { timesrc_ntp(true); }

/* ---------- screen / keyboard light (/etc/e72-lights.conf, read by e72-lights) ---------- */
#define LCONF "/etc/e72-lights.conf"
typedef struct { const char * key, * label; const char * const * vals; int nvals; int cur; } opt_t;
static const char * const bright_v[] = {"150", "200", "255", "20", "40", "70", "100", "auto"};   /* [0] = default */
static const char * const dim_v[] = {"15", "10", "30", "60", "120", "0"};
static const char * const off_v[] = {"45", "15", "30", "60", "120", "300", "600", "0"};
static const char * const kbd_v[] = {"auto", "on", "off"};
static const char * const notify_v[] = {"on", "off"};
static opt_t opts[] = {
	{"BRIGHT", LV_SYMBOL_IMAGE "  Brightness", bright_v, 8, 0},
	{"DIM", LV_SYMBOL_EYE_CLOSE "  Dim screen after", dim_v, 6, 0},
	{"OFF", LV_SYMBOL_POWER "  Then off after", off_v, 8, 0},
	{"KBD", LV_SYMBOL_KEYBOARD "  Keyboard light", kbd_v, 3, 0},
	{"NOTIFY", LV_SYMBOL_BELL "  Notification light", notify_v, 2, 0},
};
#define NOPTS 5
static const char * const ofn_v[] = {"arrows", "pointer", "off"};

static void lights_load(void) {
	FILE * f = fopen(LCONF, "r");
	char l[80];
	for(int i = 0; i < NOPTS; i++) opts[i].cur = 0;   /* first value = the default */
	while(f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\n")] = 0;
		char * eq = strchr(l, '=');
		if(!eq) continue;
		*eq = 0;
		for(int i = 0; i < NOPTS; i++) {
			if(strcmp(l, opts[i].key)) continue;
			for(int k = 0; k < opts[i].nvals; k++) if(!strcmp(eq + 1, opts[i].vals[k])) opts[i].cur = k;
		}
	}
	if(f) fclose(f);
}

static void lights_apply(void) {
	FILE * f = fopen(LCONF ".tmp", "w");
	if(!f) { shell_toast(LCONF ": %s", strerror(errno)); return; }
	fprintf(f, "# written by e72shell Settings, read by /bin/e72-lights\n");
	for(int i = 0; i < NOPTS; i++) fprintf(f, "%s=%s\n", opts[i].key, opts[i].vals[opts[i].cur]);
	fclose(f);
	rename(LCONF ".tmp", LCONF);
	/* the light daemon (utils/e72-lights.c) re-reads the file on SIGHUP; not running: start it */
	FILE * pf = fopen("/run/e72-lights.pid", "r");
	int lp = 0;
	if(pf) { if(fscanf(pf, "%d", &lp) != 1) lp = 0; fclose(pf); }
	if(lp > 0 && kill(lp, SIGHUP) == 0) return;
	/* double fork: the daemon is adopted by init, no zombie of ours */
	pid_t p = fork();
	if(p == 0) {
		setsid();
		if(fork() == 0) {
			if(!freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout) ||
			   !freopen("/dev/null", "w", stderr)) {}
			execl("/bin/e72-lights", "e72-lights", (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	if(p > 0) waitpid(p, NULL, 0);
}

/* ---------- mobile data (/etc/e72-mobile.conf, read by e72-gprsd) ---------- */
#define MCONF "/etc/e72-mobile.conf"
#define GPRSD "/usr/bin/e72-gprsd"
static bool data_on = true, radio_on = true;
static char apn[64] = "internet";

static bool apn_char(uint32_t c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}

static void mobile_load(void) {
	FILE * f = fopen(MCONF, "r");
	char l[96];
	data_on = true;
	radio_on = true;
	snprintf(apn, sizeof(apn), "internet");
	while(f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if(!strncmp(l, "DATA=", 5)) data_on = strcmp(l + 5, "off") != 0;
		else if(!strncmp(l, "RADIO=", 6)) radio_on = strcmp(l + 6, "off") != 0;
		else if(!strncmp(l, "APN=", 4) && l[4]) snprintf(apn, sizeof(apn), "%s", l + 4);
	}
	if(f) fclose(f);
}

static void mobile_apply(void) {
	FILE * f = fopen(MCONF ".tmp", "w");
	if(!f) { shell_toast(MCONF ": %s", strerror(errno)); return; }
	fprintf(f, "# written by e72shell Settings, read by " GPRSD "\nDATA=%s\nAPN=%s\nRADIO=%s\n", data_on ? "on" : "off", apn,
	        radio_on ? "on" : "off");
	fclose(f);
	rename(MCONF ".tmp", MCONF);
	FILE * pf = fopen("/run/e72-gprsd.pid", "r");
	int gp = 0;
	if(pf) { if(fscanf(pf, "%d", &gp) != 1) gp = 0; fclose(pf); }
	if(gp > 0 && kill(gp, SIGHUP) == 0) return;
	if(access(GPRSD, X_OK)) return;   /* not installed: the setting waits for it */
	pid_t p = fork();   /* the daemon forks into the background itself */
	if(p == 0) {
		if(!freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout) ||
		   !freopen("/dev/null", "w", stderr)) {}
		execl(GPRSD, "e72-gprsd", (char *)NULL);
		_exit(127);
	}
	if(p > 0) waitpid(p, NULL, 0);
}

static void wifi_toggle(void) {
	bool on = !wifi_powered();
	if(!wifi_power(on)) return;   /* wifi_on toasts why */
	shell_toast(on ? "Wi-Fi on" : "Wi-Fi off\n(SSH over Wi-Fi drops; the next boot starts it again)");
}

/* the daemon's state for the row: "" when there is nothing to say */
static const char * data_status(void) {
	static char st[32];
	FILE * f = fopen("/run/e72-gprsd.state", "r");
	st[0] = 0;
	if(f) { if(fgets(st, sizeof(st), f)) st[strcspn(st, "\n")] = 0; fclose(f); }
	if(!radio_on || !strcmp(st, "radio-off")) return radio_on ? "radio switching" : "radio off";
	if(!data_on) return "";
	if(!strncmp(st, "on ", 3)) return "connected";
	if(!strcmp(st, "connecting")) return "connecting...";
	if(!strncmp(st, "retry", 5)) return "no data, retrying";
	if(!strcmp(st, "no-network")) return "no network";
	if(!strcmp(st, "no-modem")) return "modem off";
	if(!strcmp(st, "sim-lost")) return "SIM lost: reboot";
	return "";
}

static const char * opt_text(const opt_t * o, char * b, size_t n) {
	const char * v = o->vals[o->cur];
	if(!strcmp(o->key, "BRIGHT") && strcmp(v, "auto")) snprintf(b, n, "< %d%% >", atoi(v) * 100 / 255);
	else if((!strcmp(o->key, "DIM") || !strcmp(o->key, "OFF")) && !strcmp(v, "0")) snprintf(b, n, "< %s >", _("never"));
	else if(!strcmp(o->key, "DIM") || !strcmp(o->key, "OFF")) {
		int s = atoi(v);
		if(s >= 60) snprintf(b, n, _("< %d min >"), s / 60); else snprintf(b, n, _("< %d s >"), s);
	} else snprintf(b, n, "< %s >", _(v));   /* auto, on, off */
	return b;
}

/* ---------- battery charge limit ---------- */
/* Li-ion ages less when it is not kept full: the kernel (rapuyama-battery) charges only up to
 * charge_control_end_threshold and starts again 5 % below; 100 = no limit. Saved in /etc/e72-battery.conf
 * (LIMIT=…), applied at start (settings_init). */
#define CHG_SYS "/sys/class/power_supply/battery/charge_control_end_threshold"
#define CHG_CONF "/etc/e72-battery.conf"
static const int chg_vals[] = {100, 90, 85, 80, 70, 60};
static int chg_limit = 100;

static bool chg_present(void) { return access(CHG_SYS, W_OK) == 0; }

static void chg_apply(void) {
	FILE * f = fopen(CHG_SYS, "w");
	if(f) { fprintf(f, "%d", chg_limit); fclose(f); }
}

static void chg_load(void) {
	char l[48];
	FILE * f = fopen(CHG_CONF, "r");
	while(f && fgets(l, sizeof(l), f))
		if(!strncmp(l, "LIMIT=", 6)) { int v = atoi(l + 6); if(v >= 50 && v <= 100) chg_limit = v; }
	if(f) fclose(f);
	if(chg_present()) chg_apply();
}

static void chg_step(int d) {
	int n = (int)(sizeof(chg_vals) / sizeof(chg_vals[0])), i = 0;
	while(i < n && chg_vals[i] != chg_limit) i++;
	i = i == n ? 0 : (i + n - d) % n;   /* the list goes down from 100: Right = a higher limit */
	chg_limit = chg_vals[i];
	FILE * f = fopen(CHG_CONF ".tmp", "w");
	if(f) {
		fprintf(f, "# e72shell Settings: charge the battery only up to LIMIT %% (100 = no limit)\nLIMIT=%d\n", chg_limit);
		if(!fclose(f)) rename(CHG_CONF ".tmp", CHG_CONF);
	}
	chg_apply();
}

/* ---------- drawing ---------- */
static lv_obj_t * row(lv_obj_t * parent, bool selected, const char * left, const char * right) {
	lv_obj_t * r = lv_obj_create(parent);
	lv_obj_remove_style_all(r);
	lv_obj_set_size(r, LV_PCT(100), ROWH);
	lv_obj_set_style_radius(r, 4, 0);
	lv_obj_set_style_pad_hor(r, 6, 0);
	lv_obj_set_style_bg_color(r, C_ACCENT, 0);
	lv_obj_set_style_bg_opa(r, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	lv_obj_set_scrollable(r, false);
	lv_obj_t * l = lv_label_create(r);
	lv_label_set_text(l, left);
	lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
	if(right) {
		lv_obj_t * v = lv_label_create(r);
		lv_obj_set_style_text_color(v, selected ? C_TEXT : C_DIM, 0);
		lv_label_set_text(v, right);
		lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
	}
	if(selected) lv_obj_scroll_to_view(r, LV_ANIM_OFF);   /* more rows than the screen */
	return r;
}

/* ---------- sections: a table of rows each (value, change, enter) ---------- */
typedef struct {
	const char * icon, * label;
	void (*value)(char * b, size_t n);   /* the right side; NULL = none */
	void (*change)(int dir);             /* Left/Right (-1/+1); NULL = Enter only */
	void (*enter)(void);                 /* Enter; NULL = change(+1) */
} srow_t;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* network */
static void v_wifi(char * b, size_t n) { snprintf(b, n, "< %s >", wifi_powered() ? _("on") : _("off")); }
static void c_wifi(int d) { (void)d; wifi_toggle(); }
static void e_wifi_nets(void) { resume = true; shell_show(APP_WIFI); }
static void v_radio(char * b, size_t n) { snprintf(b, n, "%s< %s >", radio_on ? "" : _("flight mode  "), radio_on ? _("on") : _("off")); }
static void c_radio(int d) { (void)d; radio_on = !radio_on; mobile_apply(); }
static void v_data(char * b, size_t n) {
	const char * ds = data_status();
	snprintf(b, n, "%s%s< %s >", _(ds), ds[0] ? "  " : "", data_on ? _("on") : _("off"));
}
static void c_data(int d) { (void)d; data_on = !data_on; mobile_apply(); }
static void v_apn(char * b, size_t n) { snprintf(b, n, "%s", apn); }
/* a text field (the APN, the OpenCellID token): the prompt, the characters it takes, what Enter does */
typedef struct { const char * prompt; const char * value; bool (*ok)(uint32_t c); bool (*apply)(const char * v); size_t max; } tfield_t;
static const tfield_t * tf;
static char tf_ed[96];
static void tf_put(const char * u) {
	size_t n = strlen(tf_ed);
	if(!u[1] && tf->ok((uint32_t)(unsigned char)u[0]) && n + 1 < tf->max && n + 1 < sizeof(tf_ed)) { tf_ed[n] = u[0]; tf_ed[n + 1] = 0; }
}
static void tf_back(void) { size_t n = strlen(tf_ed); if(n) tf_ed[n - 1] = 0; }
static const input_field_t tf_field = {tf_put, tf_back, true};
static void tf_open(const tfield_t * t) { tf = t; snprintf(tf_ed, sizeof(tf_ed), "%s", t->value); mode = S_TEXT; }
static bool apn_apply(const char * v) {
	if(!v[0]) { shell_toast("%s", _("the APN is empty")); return false; }
	if(strcmp(v, apn)) {
		snprintf(apn, sizeof(apn), "%s", v);
		mobile_apply();
		shell_toast("APN %s%s", apn, data_on ? _("\n(mobile data reconnects)") : "");
	}
	return true;
}
static const tfield_t apn_tf = {"Access point name (APN) from your operator", apn, apn_char, apn_apply, sizeof(apn)};
static void e_apn(void) { tf_open(&apn_tf); }
static bool token_char(uint32_t c);
static bool token_apply(const char * v);
static char token_buf[80];
static const tfield_t token_tf = {"OpenCellID token (opencellid.org: log in, your API token)", token_buf, token_char, token_apply, 64};
static void e_token(void) { snprintf(token_buf, sizeof(token_buf), "%s", gps_token()); tf_open(&token_tf); }

/* the OpenCellID token from a text file: long to type, easy to drop onto the card. The .txt files (up to 4 KB)
 * of these folders, newest first; the first run of token characters of 16 or more in the chosen one */
typedef struct { char path[192]; time_t mtime; } tfile_t;
static tfile_t tfiles[40];
static int ntfiles, tfsel;
static const char * const tdirs[] = {"/card", "/card/Documents", "/card/Download", "/card/Downloads", "/root"};
static int tfile_cmp(const void * a, const void * b) {
	time_t x = ((const tfile_t *)a)->mtime, y = ((const tfile_t *)b)->mtime;
	return x < y ? 1 : x > y ? -1 : 0;
}
static void e_tokfile(void) {
	ntfiles = 0;
	for(size_t d = 0; d < sizeof(tdirs) / sizeof(tdirs[0]); d++) {
		DIR * dir = opendir(tdirs[d]);
		struct dirent * e;
		while(dir && (e = readdir(dir)) && ntfiles < (int)(sizeof(tfiles) / sizeof(tfiles[0]))) {
			size_t l = strlen(e->d_name);
			if(e->d_name[0] == '.' || l < 5 || strcasecmp(e->d_name + l - 4, ".txt")) continue;
			char p[512];
			struct stat st;
			snprintf(p, sizeof(p), "%s/%.255s", tdirs[d], e->d_name);
			if(strlen(p) >= sizeof(tfiles[0].path) || stat(p, &st) || !S_ISREG(st.st_mode) || st.st_size > 4096) continue;
			snprintf(tfiles[ntfiles].path, sizeof(tfiles[0].path), "%s", p);
			tfiles[ntfiles++].mtime = st.st_mtime;
		}
		if(dir) closedir(dir);
	}
	if(!ntfiles) { shell_toast("%s", _("No .txt file in /card: put the token into one there")); return; }
	qsort(tfiles, (size_t)ntfiles, sizeof(tfiles[0]), tfile_cmp);
	tfsel = 0;
	mode = S_PICK;
}
static bool token_from(const char * path, char * out, size_t n) {
	char b[4097];
	FILE * f = fopen(path, "r");
	size_t k = f ? fread(b, 1, sizeof(b) - 1, f) : 0;
	if(f) fclose(f);
	b[k] = 0;
	for(int pass = 0; pass < 2; pass++)   /* OpenCellID's tokens start with "pk.": those first */
		for(size_t i = 0; i < k;) {
			size_t j = i;
			while(j < k && token_char((uint32_t)(unsigned char)b[j])) j++;
			if(j - i >= 16 && j - i < n && (pass || !strncmp(b + i, "pk.", 3))) {
				memcpy(out, b + i, j - i);
				out[j - i] = 0;
				return true;
			}
			i = j + 1;
		}
	return false;
}
static const srow_t r_net[] = {
	{LV_SYMBOL_WIFI, "Wi-Fi", v_wifi, c_wifi, NULL},
	{LV_SYMBOL_LIST, "Wi-Fi networks...", NULL, NULL, e_wifi_nets},
	{LV_SYMBOL_CALL, "Mobile network", v_radio, c_radio, NULL},
	{LV_SYMBOL_DOWNLOAD, "Mobile data", v_data, c_data, NULL},
	{LV_SYMBOL_EDIT, "APN", v_apn, NULL, e_apn},
};

/* GPS and location (gps.c): the service e72-gps -d */
static void v_loc(char * b, size_t n) {
	const char * st = gps_loc_enabled() ? gps_summary() : "";
	snprintf(b, n, "%s%s< %s >", st, st[0] ? "  " : "", gps_loc_enabled() ? _("on") : _("off"));
}
static void c_loc(int d) { (void)d; gps_loc_enable(!gps_loc_enabled()); }
static void v_gps(char * b, size_t n) {
	const char * st = gps_receiver_summary();
	snprintf(b, n, "%s%s< %s >", st, st[0] ? "  " : "", gps_enabled() ? _("on") : _("off"));
}
static void c_gps(int d) { (void)d; gps_enable(!gps_enabled()); }
static void v_wifipos(char * b, size_t n) { snprintf(b, n, "< %s >", gps_opt(GO_WIFI) ? _("on") : _("off")); }
static void c_wifipos(int d) { (void)d; gps_opt_set(GO_WIFI, !gps_opt(GO_WIFI)); }
static void v_cellpos(char * b, size_t n) {
	int c = gps_netloc_db();
	char d[32];
	if(c < 0) snprintf(d, sizeof(d), "%s", _("no database"));
	else snprintf(d, sizeof(d), _("%d cells"), c);
	snprintf(b, n, "%s  < %s >", d, gps_opt(GO_CELL) ? _("on") : _("off"));
}
static void c_cellpos(int d) { (void)d; gps_opt_set(GO_CELL, !gps_opt(GO_CELL)); }
static void v_online(char * b, size_t n) { snprintf(b, n, "< %s >", gps_opt(GO_ONLINE) ? _("on") : _("off")); }
static void c_online(int d) { (void)d; gps_opt_set(GO_ONLINE, !gps_opt(GO_ONLINE)); }
static const int gint_v[] = {1, 2, 5, 10, 30};
#define NGINT ((int)(sizeof(gint_v) / sizeof(gint_v[0])))
static void v_gint(char * b, size_t n) { snprintf(b, n, _("< %d s >"), gps_interval()); }
static void c_gint(int d) {
	int k = 0;
	for(int i = 0; i < NGINT; i++) if(gint_v[i] <= gps_interval()) k = i;
	gps_set_interval(gint_v[clampi(k + d, 0, NGINT - 1)]);
}
static void e_gps(void) { resume = true; shell_show(APP_GPS); }
static bool token_char(uint32_t c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}
static bool token_apply(const char * v) { gps_set_token(v); return true; }
static void v_token(char * b, size_t n) { snprintf(b, n, "%s", gps_token()[0] ? _("set") : _("not set")); }
static void e_token(void);
static void e_web(void) { gps_web(); }
static void v_dbupd(char * b, size_t n) { snprintf(b, n, "%s", gps_db_running() ? _("downloading...") : ""); }
static void e_dbupd(void) { gps_db_update(); }
static void v_learned(char * b, size_t n) {
	int c, a;
	gps_learned(&c, &a);
	snprintf(b, n, _("cells: %d, Wi-Fi: %d"), c, a);
}
static const srow_t r_gps[] = {
	{LV_SYMBOL_GPS, "Location", v_loc, c_loc, NULL},
	{LV_SYMBOL_GPS, "GPS receiver", v_gps, c_gps, NULL},
	{LV_SYMBOL_WIFI, "Wi-Fi positioning", v_wifipos, c_wifipos, NULL},
	{LV_SYMBOL_CALL, "Cell positioning", v_cellpos, c_cellpos, NULL},
	{LV_SYMBOL_UPLOAD, "Online lookup (BeaconDB)", v_online, c_online, NULL},
	{LV_SYMBOL_REFRESH, "Report interval", v_gint, c_gint, NULL},
	{LV_SYMBOL_EYE_OPEN, "Position and satellites...", NULL, NULL, e_gps},
	{LV_SYMBOL_EDIT, "OpenCellID token", v_token, NULL, e_token},
	{LV_SYMBOL_DIRECTORY, "OpenCellID token from a file...", NULL, NULL, e_tokfile},
	{LV_SYMBOL_HOME, "opencellid.org (browser)...", NULL, NULL, e_web},
	{LV_SYMBOL_DOWNLOAD, "Update the cell database", v_dbupd, NULL, e_dbupd},
	{LV_SYMBOL_DRIVE, "Learned by the phone", v_learned, NULL, NULL},
};

/* display and lights: the /etc/e72-lights.conf options */
static void v_opt(int i, char * b, size_t n) { opt_text(&opts[i], b, n); }
static void c_opt(int i, int d) { opt_t * o = &opts[i]; o->cur = (o->cur + (d > 0 ? 1 : o->nvals - 1)) % o->nvals; lights_apply(); }
static void v_o0(char * b, size_t n) { v_opt(0, b, n); }
static void v_o1(char * b, size_t n) { v_opt(1, b, n); }
static void v_o2(char * b, size_t n) { v_opt(2, b, n); }
static void v_o3(char * b, size_t n) { v_opt(3, b, n); }
static void v_o4(char * b, size_t n) { v_opt(4, b, n); }
static void c_o0(int d) { c_opt(0, d); }
static void c_o1(int d) { c_opt(1, d); }
static void c_o2(int d) { c_opt(2, d); }
static void c_o3(int d) { c_opt(3, d); }
static void c_o4(int d) { c_opt(4, d); }
static const srow_t r_disp[] = {
	{LV_SYMBOL_IMAGE, "Brightness", v_o0, c_o0, NULL},
	{LV_SYMBOL_EYE_CLOSE, "Dim screen after", v_o1, c_o1, NULL},
	{LV_SYMBOL_POWER, "Then off after", v_o2, c_o2, NULL},
	{LV_SYMBOL_KEYBOARD, "Keyboard light", v_o3, c_o3, NULL},
	{LV_SYMBOL_BELL, "Notification light", v_o4, c_o4, NULL},
};

/* input */
static void v_tp(char * b, size_t n) { if(ofn_present()) snprintf(b, n, "< %s >", _(ofn_v[ofn_mode()])); else snprintf(b, n, "%s", _("not found")); }
static void c_tp(int d) { if(ofn_present()) ofn_set_mode((ofn_mode() + (d > 0 ? 1 : 2)) % 3); }
static void v_tps(char * b, size_t n) { snprintf(b, n, "< %d >", ofn_speed()); }
static void c_tps(int d) { ofn_set_speed(clampi(ofn_speed() + d, 1, 5)); }
static void e_tps(void) { ofn_set_speed(ofn_speed() % 5 + 1); }
static const srow_t r_input[] = {
	{LV_SYMBOL_GPS, "Trackpad (desktop)", v_tp, c_tp, NULL},
	{LV_SYMBOL_SHUFFLE, "Trackpad speed", v_tps, c_tps, e_tps},
};

/* power */
static const char * const cpu_label[] = {"Symbian's", "auto", "low 192 MHz", "mid 450 MHz", "high 597 MHz"};
static void v_cpu(char * b, size_t n) {
	if(cpu_present()) snprintf(b, n, "%d MHz  < %s >", cpu_mhz(), _(cpu_label[cpu_default()]));
	else snprintf(b, n, "%s", _("no driver"));
}
static void c_cpu(int d) { if(cpu_present()) cpu_set_default((cpu_default() + (d > 0 ? 1 : CPU_NMODES - 1)) % CPU_NMODES); }
static void v_chg(char * b, size_t n) {
	if(!chg_present()) snprintf(b, n, "%s", _("no driver"));
	else if(chg_limit < 100) snprintf(b, n, "< %d %% >", chg_limit);
	else snprintf(b, n, "< %s >", _("off (100 %)"));
}
static void c_chg(int d) { if(chg_present()) chg_step(d); }
static int sysfs_int(const char * path, int def) {
	FILE * f = fopen(path, "r");
	int v = def;
	if(f) { if(fscanf(f, "%d", &v) != 1) v = def; fclose(f); }
	return v;
}
static void v_bat(char * b, size_t n) {
	char st[24] = "";
	FILE * f = fopen("/sys/class/power_supply/battery/status", "r");
	if(f) { if(fgets(st, sizeof(st), f)) st[strcspn(st, "\n")] = 0; fclose(f); }
	int cap = sysfs_int("/sys/class/power_supply/battery/capacity", -1);
	int mv = sysfs_int("/sys/class/power_supply/battery/voltage_now", 0) / 1000;
	int t = sysfs_int("/sys/class/power_supply/battery/temp", -1000);
	if(cap < 0) { snprintf(b, n, "%s", _("no battery driver")); return; }
	if(t > -1000) snprintf(b, n, "%d %%  %d.%02d V  %d.%d C  %s", cap, mv / 1000, mv % 1000 / 10, t / 10, abs(t % 10), _(st));
	else snprintf(b, n, "%d %%  %d.%02d V  %s", cap, mv / 1000, mv % 1000 / 10, _(st));
}
static const srow_t r_power[] = {
	{LV_SYMBOL_CHARGE, "CPU speed", v_cpu, c_cpu, NULL},
	{LV_SYMBOL_BATTERY_3, "Charge limit", v_chg, c_chg, NULL},
	{LV_SYMBOL_BATTERY_FULL, "Battery", v_bat, NULL, NULL},
};

/* sound: the side keys' level (volume.c, /etc/e72-volume) */
static void v_vol(char * b, size_t n) { snprintf(b, n, "< %d %% >", volume_level()); }
static void c_vol(int d) { kev_t ev = {.code = d > 0 ? K_VOLUP : K_VOLDN}; volume_key(&ev, true); }
static void e_sndtest(void) { resume = true; shell_show(APP_SOUND); }
static const srow_t r_sound[] = {
	{LV_SYMBOL_VOLUME_MAX, "Volume", v_vol, c_vol, NULL},
	{LV_SYMBOL_AUDIO, "Sound test...", NULL, NULL, e_sndtest},
};

/* date and time */
static void v_zone(char * b, size_t n) {
	time_t t = time(NULL);
	struct tm tm;
	char o[16];
	localtime_r(&t, &tm);
	fmt_off((int)tm.tm_gmtoff, o, sizeof(o));
	snprintf(b, n, "%s  %s", zone, o);
}
static void e_zone(void) {
	load_zones(); filter[0] = 0; zfilter();
	zsel = 0;
	for(int k = 0; k < nshown; k++) if(!strcmp(zones[shown[k]].name, zone)) zsel = k;
	mode = S_ZONE;
}
static void v_dt(char * b, size_t n) {
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	if(tm.tm_year + 1900 < 2025) snprintf(b, n, "%s", _("not set"));
	else strftime(b, n, "%Y-%m-%d %H:%M", &tm);
}
static void e_dt(void) {
	time_t t = time(NULL);
	localtime_r(&t, &ed);
	if(ed.tm_year < 125) ed.tm_year = 126;
	efield = 3; mode = S_TIME;
}
static void v_ntp(char * b, size_t n) { snprintf(b, n, "%s", timesrc_ntp_running() ? "..." : ""); }
/* the source of the clock (timesrc.c) and its last set */
static void v_tsrc(char * b, size_t n) {
	char l[32];
	timesrc_last(l, sizeof(l));
	snprintf(b, n, "%s%s< %s >", l, l[0] ? "  " : "", _(timesrc_name(timesrc_get())));
}
static void c_tsrc(int d) {
	int s = (timesrc_get() + d + TS_N) % TS_N;
	timesrc_set(s);
	shell_toast("%s", _(s == TS_AUTO ? "Time: NTP, GPS, the cell network (in that order)" :
	                    s == TS_GPS ? "Time: from GPS with a position (GPS on)" :
	                    s == TS_NTP ? "Time: NTP on a network" :
	                    s == TS_NETWORK ? "Time: from the cell network (NITZ)" : "Time: Symbian's clock at boot only"));
}
static const srow_t r_time[] = {
	{LV_SYMBOL_GPS, "Time zone", v_zone, NULL, e_zone},
	{LV_SYMBOL_EDIT, "Date and time", v_dt, NULL, e_dt},
	{LV_SYMBOL_LOOP, "Time source", v_tsrc, c_tsrc, NULL},
	{LV_SYMBOL_REFRESH, "Sync time now (NTP)", v_ntp, NULL, ntp_start},
};

/* about: read only */
static void v_kernel(char * b, size_t n) { struct utsname u; if(!uname(&u)) snprintf(b, n, "%s %.20s", u.release, u.version); else b[0] = 0; }
static void v_modem(char * b, size_t n) {
	char st[32] = "";
	FILE * f = fopen("/run/e72-mobile/state", "r");
	if(f) { if(fgets(st, sizeof(st), f)) st[strcspn(st, "\n")] = 0; fclose(f); }
	snprintf(b, n, "%s", st[0] ? _(st) : _("not running"));
}
static void v_mem(char * b, size_t n) {
	FILE * f = fopen("/proc/meminfo", "r");
	char l[80];
	long tot = 0, av = 0;
	while(f && fgets(l, sizeof(l), f)) {
		if(!strncmp(l, "MemTotal:", 9)) tot = atol(l + 9);
		else if(!strncmp(l, "MemAvailable:", 13)) av = atol(l + 13);
	}
	if(f) fclose(f);
	snprintf(b, n, _("%ld of %ld MB free"), av / 1024, tot / 1024);
}
static void v_card(char * b, size_t n) {
	struct statvfs v;
	if(statvfs("/card", &v)) { snprintf(b, n, "%s", _("no card")); return; }
	snprintf(b, n, _("%llu of %llu MB free"), (unsigned long long)v.f_bavail * v.f_frsize >> 20,
	         (unsigned long long)v.f_blocks * v.f_frsize >> 20);
}
static void v_up(char * b, size_t n) {
	FILE * f = fopen("/proc/uptime", "r");
	double up = 0;
	if(f) { if(fscanf(f, "%lf", &up) != 1) up = 0; fclose(f); }
	snprintf(b, n, "%dh %02dm", (int)up / 3600, (int)up / 60 % 60);
}
static void v_build(char * b, size_t n) { snprintf(b, n, "%s %s", __DATE__, __TIME__); }

/* sensors: IIO devices found by name (tsl2563 light, lis302dl accelerometer, ak8974 magnetometer) */
static bool iio_find(const char * name, char * dir, size_t n) {
	DIR * d = opendir("/sys/bus/iio/devices");
	struct dirent * e;
	bool ok = false;
	while(d && !ok && (e = readdir(d))) {
		char p[128], nm[32] = "";
		if(strncmp(e->d_name, "iio:device", 10)) continue;
		snprintf(p, sizeof(p), "/sys/bus/iio/devices/%.32s/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(f) { if(fgets(nm, sizeof(nm), f)) nm[strcspn(nm, "\n")] = 0; fclose(f); }
		if(!strcmp(nm, name)) { snprintf(dir, n, "/sys/bus/iio/devices/%.32s", e->d_name); ok = true; }
	}
	if(d) closedir(d);
	return ok;
}
static bool rd_num(const char * dir, const char * file, double * v) {
	char p[160];
	snprintf(p, sizeof(p), "%s/%s", dir, file);
	FILE * f = fopen(p, "r");
	if(!f) return false;
	bool ok = fscanf(f, "%lf", v) == 1;
	fclose(f);
	return ok;
}
/* x, y, z of an IIO type ("accel", "magn") in SI-ish units: raw * scale */
static bool iio_xyz(const char * dev, const char * type, double v[3]) {
	char dir[96], fn[40];
	if(!iio_find(dev, dir, sizeof(dir))) return false;
	double sc = 1;
	snprintf(fn, sizeof(fn), "in_%s_scale", type);
	bool shared = rd_num(dir, fn, &sc);
	for(int i = 0; i < 3; i++) {
		double r, s = sc;
		snprintf(fn, sizeof(fn), "in_%s_%c_raw", type, "xyz"[i]);
		if(!rd_num(dir, fn, &r)) return false;
		snprintf(fn, sizeof(fn), "in_%s_%c_scale", type, "xyz"[i]);
		if(!shared) rd_num(dir, fn, &s);
		v[i] = r * s;
	}
	return true;
}
static void v_light(char * b, size_t n) {
	char dir[96];
	double lx;
	if(iio_find("tsl2563", dir, sizeof(dir)) && rd_num(dir, "in_illuminance0_input", &lx)) snprintf(b, n, "%.0f lux", lx);
	else snprintf(b, n, "%s", _("no sensor"));
}
static void v_accel(char * b, size_t n) {
	double a[3];
	if(!iio_xyz("lis302dl", "accel", a)) { snprintf(b, n, "%s", _("no driver")); return; }
	const double g = 9.80665;   /* m/s^2 -> g */
	snprintf(b, n, "%+.2f %+.2f %+.2f g", a[0] / g, a[1] / g, a[2] / g);
}
static void v_magn(char * b, size_t n) {
	double m[3];
	if(!iio_xyz("ak8974", "magn", m)) { snprintf(b, n, "%s", _("no driver")); return; }
	for(int i = 0; i < 3; i++) m[i] *= 100;   /* gauss -> uT */
	snprintf(b, n, "%+.0f %+.0f %+.0f  |%.0f| uT", m[0], m[1], m[2], sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]));
}
static void v_bsens(char * b, size_t n) {
	int cap = sysfs_int("/sys/class/power_supply/battery/capacity", -1);
	if(cap < 0) { snprintf(b, n, "%s", _("no battery driver")); return; }
	int t = sysfs_int("/sys/class/power_supply/battery/temp", -1000);
	int mv = sysfs_int("/sys/class/power_supply/battery/voltage_now", 0) / 1000;
	int ma = sysfs_int("/sys/class/power_supply/battery/current_now", 0) / 1000;
	snprintf(b, n, "%d.%d C  %d.%02d V  %d mA", t / 10, abs(t % 10), mv / 1000, mv % 1000 / 10, ma);
}
static void v_chgr(char * b, size_t n) {
	char st[24] = "";
	FILE * f = fopen("/sys/class/power_supply/bq24151-0/status", "r");
	if(f) { if(fgets(st, sizeof(st), f)) st[strcspn(st, "\n")] = 0; fclose(f); }
	int usb = sysfs_int("/sys/class/power_supply/usb/online", 0);
	int lim = sysfs_int("/sys/class/power_supply/usb/current_max", 0) / 1000;
	if(!st[0]) { snprintf(b, n, "%s", _("no driver")); return; }
	if(usb) snprintf(b, n, "%s  USB %d mA", _(st), lim);
	else snprintf(b, n, "%s  %s", _(st), _("no cable"));
}
static void v_cpus(char * b, size_t n) {
	char g[24] = "";
	FILE * f = fopen("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "r");
	if(f) { if(fgets(g, sizeof(g), f)) g[strcspn(g, "\n")] = 0; fclose(f); }
	if(cpu_present()) snprintf(b, n, "%d MHz  %s", cpu_mhz(), g);
	else snprintf(b, n, "%s", _("no driver"));
}
static void v_wsig(char * b, size_t n) {
	int dbm, st = wifi_signal(&dbm);
	if(st < 0) snprintf(b, n, "%s", _("off"));
	else if(st == 0) snprintf(b, n, "%s", _("not connected"));
	else snprintf(b, n, "%d dBm", dbm);
}
static void v_csig(char * b, size_t n) {
	int sig, gen, st = cell_peek(&sig, &gen);
	if(st < 0) snprintf(b, n, "%s", _("modem off"));
	else if(st == 0) snprintf(b, n, "%s", _("no service"));
	else if(gen) snprintf(b, n, "%d %%  %dG", sig, gen);
	else snprintf(b, n, "%d %%", sig);
}
static const srow_t r_about[] = {
	{LV_SYMBOL_SETTINGS, "Kernel", v_kernel, NULL, NULL},
	{LV_SYMBOL_CALL, "Modem", v_modem, NULL, NULL},
	{LV_SYMBOL_LIST, "Memory", v_mem, NULL, NULL},
	{LV_SYMBOL_SD_CARD, "Card", v_card, NULL, NULL},
	{LV_SYMBOL_REFRESH, "Uptime", v_up, NULL, NULL},
	{LV_SYMBOL_HOME, "Desktop build", v_build, NULL, NULL},
	{LV_SYMBOL_IMAGE, "Light", v_light, NULL, NULL},
	{LV_SYMBOL_GPS, "Accelerometer", v_accel, NULL, NULL},
	{LV_SYMBOL_GPS, "Compass", v_magn, NULL, NULL},
	{LV_SYMBOL_BATTERY_3, "Battery", v_bsens, NULL, NULL},
	{LV_SYMBOL_CHARGE, "Charger", v_chgr, NULL, NULL},
	{LV_SYMBOL_SETTINGS, "CPU", v_cpus, NULL, NULL},
	{LV_SYMBOL_WIFI, "Wi-Fi signal", v_wsig, NULL, NULL},
	{LV_SYMBOL_CALL, "Mobile signal", v_csig, NULL, NULL},
};

/* interface language (i18n.c): its name in itself comes from the catalog ("@language") */
static const char * const lang_code[] = {"en", "uk"};
static int lang_idx(void) { return !strcmp(i18n_lang(), "uk"); }
static void v_lang(char * b, size_t n) { snprintf(b, n, "< %s >", i18n_name()); }
static void c_lang(int d) {
	(void)d;
	const char * want = lang_code[!lang_idx()];
	i18n_set(want);
	if(strcmp(i18n_lang(), want)) shell_toast("%s", "no catalog /usr/share/e72/lang/uk.lang");
	home_reload();   /* shortcut names (Name[uk]), folder names */
}
static const srow_t r_lang[] = {
	{LV_SYMBOL_KEYBOARD, "Interface language", v_lang, c_lang, NULL},
};

/* the summaries on the top list */
static void s_net(char * b, size_t n) {
	snprintf(b, n, "Wi-Fi %s  %s%s", wifi_powered() ? _("on") : _("off"), !radio_on ? _("flight mode") : data_on ? _("data on") : _("data off"), "");
}
static void s_gps(char * b, size_t n) {
	const char * st = gps_summary();
	snprintf(b, n, "%s", !gps_loc_enabled() ? _("off") : st[0] ? st : _("on"));
}
static void s_disp(char * b, size_t n) { snprintf(b, n, "%s ", _("brightness")); opt_text(&opts[0], b + strlen(b), n - strlen(b)); }
static void s_input(char * b, size_t n) { if(ofn_present()) snprintf(b, n, "%s %s", _("trackpad"), _(ofn_v[ofn_mode()])); else b[0] = 0; }
static void s_power(char * b, size_t n) {
	int cap = sysfs_int("/sys/class/power_supply/battery/capacity", -1);
	char c[24] = "", l[24] = "";
	if(cpu_present()) snprintf(c, sizeof(c), "%d MHz", cpu_mhz());
	if(chg_present() && chg_limit < 100) snprintf(l, sizeof(l), "  %s %d %%", _("limit"), chg_limit);
	if(cap >= 0) snprintf(b, n, "%s  %d %%%s", c, cap, l); else snprintf(b, n, "%s%s", c, l);
}
static void s_sound(char * b, size_t n) { snprintf(b, n, "%s %d %%", _("volume"), volume_level()); }
static void s_lang(char * b, size_t n) { snprintf(b, n, "%s", i18n_name()); }
static void s_time(char * b, size_t n) {
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	char h[8] = "--:--";
	if(tm.tm_year + 1900 >= 2025) strftime(h, sizeof(h), "%H:%M", &tm);
	snprintf(b, n, "%s  %s", h, zone);
}

typedef struct { const char * icon, * name; uint32_t hotkey; const srow_t * rows; int n; void (*summary)(char *, size_t); } ssec_t;
#define ROWS(a) a, (int)(sizeof(a) / sizeof(a[0]))
static const ssec_t secs[] = {
	{LV_SYMBOL_WIFI, "Network", 'n', ROWS(r_net), s_net},
	{LV_SYMBOL_GPS, "GPS and location", 'g', ROWS(r_gps), s_gps},
	{LV_SYMBOL_IMAGE, "Display and lights", 'd', ROWS(r_disp), s_disp},
	{LV_SYMBOL_CHARGE, "Power", 'p', ROWS(r_power), s_power},
	{LV_SYMBOL_EDIT, "Input", 'i', ROWS(r_input), s_input},
	{LV_SYMBOL_AUDIO, "Sound", 's', ROWS(r_sound), s_sound},
	{LV_SYMBOL_BELL, "Date and time", 't', ROWS(r_time), s_time},
	{LV_SYMBOL_KEYBOARD, "Language", 'l', ROWS(r_lang), s_lang},
	{LV_SYMBOL_FILE, "About", 'a', ROWS(r_about), NULL},
};
#define NSECS ((int)(sizeof(secs) / sizeof(secs[0])))

static void draw(void) {
	if(!visible) return;
	lv_obj_clean(box);
	char a[96], b[96];
	if(mode == S_TOP) {
		for(int i = 0; i < NSECS; i++) {
			snprintf(b, sizeof(b), "%s  %s", secs[i].icon, _(secs[i].name));
			a[0] = 0;
			if(secs[i].summary) secs[i].summary(a, sizeof(a));
			row(box, sel == i, b, a[0] ? a : NULL);
		}
		shell_hint(_("Enter: open   first letter: jump   Esc: back"));
		snprintf(b, sizeof(b), LV_SYMBOL_SETTINGS " %s", _("Settings"));
		status_set_title(b);
	} else if(mode == S_SEC) {
		const ssec_t * S = &secs[sec];
		for(int i = 0; i < S->n; i++) {
			snprintf(b, sizeof(b), "%s  %s", S->rows[i].icon, _(S->rows[i].label));
			a[0] = 0;
			if(S->rows[i].value) S->rows[i].value(a, sizeof(a));
			lv_obj_t * r = row(box, sel == i, b, a[0] ? a : NULL);
			if(sel == i) lv_obj_scroll_to_view(r, LV_ANIM_OFF);   /* more rows than the screen: GPS */
		}
		const srow_t * R = &S->rows[sel];
		shell_hint(R->change ? _("Left/Right: change (applied at once)   Esc: back") :
		           R->enter ? _("Enter: open   Esc: back") : _("Esc: back"));
		snprintf(b, sizeof(b), "%s %s", S->icon, _(S->name));
		status_set_title(b);
	} else if(mode == S_ZONE) {
		if(zsel < ztop) ztop = zsel;
		if(zsel >= ztop + VIS) ztop = zsel - VIS + 1;
		for(int k = ztop; k < nshown && k < ztop + VIS; k++) {
			zone_t * z = &zones[shown[k]];
			if(!z->have_off) { z->off = offset_of(z->name); z->have_off = true; }
			fmt_off(z->off, a, sizeof(a));
			row(box, k == zsel, z->name, a);
		}
		if(!nshown) row(box, false, nzones ? _("nothing matches") : _("no tzdata (apk add tzdata)"), NULL);
		snprintf(b, sizeof(b), LV_SYMBOL_EYE_OPEN " %s_   %d %s", filter, nshown, _("zones   Enter: set  Esc: back"));
		shell_hint(b);
	} else if(mode == S_PICK) {
		for(int k = 0; k < ntfiles; k++) {
			struct tm tm;
			localtime_r(&tfiles[k].mtime, &tm);
			strftime(a, sizeof(a), "%Y-%m-%d %H:%M", &tm);
			lv_obj_t * r = row(box, k == tfsel, tfiles[k].path, a);
			if(k == tfsel) lv_obj_scroll_to_view(r, LV_ANIM_OFF);
		}
		shell_hint(_("Enter: read the token from this file   Esc: back"));
		snprintf(b, sizeof(b), LV_SYMBOL_DIRECTORY " %s", _("OpenCellID token"));
		status_set_title(b);
	} else if(mode == S_TEXT) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_style_pad_top(l, 30, 0);
		lv_obj_set_width(l, LV_PCT(100));
		lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_text(l, _(tf->prompt));
		lv_obj_t * v = lv_label_create(box);
		lv_obj_set_style_text_font(v, strlen(tf_ed) > 18 ? font_14 : font_24, 0);
		lv_obj_set_style_pad_top(v, 10, 0);
		lv_obj_set_width(v, LV_PCT(100));
		lv_label_set_long_mode(v, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
		lv_label_set_text_fmt(v, "%s_", tf_ed);
		shell_hint(_("type: letters, digits . - _   Enter: save   Esc: cancel"));
	} else {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_style_text_font(l, font_24, 0);
		lv_obj_set_style_pad_top(l, 40, 0);
		lv_obj_set_width(l, LV_PCT(100));
		lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
		lv_label_set_recolor(l, true);
		const char * f[5] = {"%04d", "%02d", "%02d", "%02d", "%02d"};
		int v[5] = {ed.tm_year + 1900, ed.tm_mon + 1, ed.tm_mday, ed.tm_hour, ed.tm_min};
		char s[160] = "", p[40];
		const char * sep[5] = {"-", "-", "   ", ":", ""};
		for(int i = 0; i < 5; i++) {
			char n[8];
			snprintf(n, sizeof(n), f[i], v[i]);
			snprintf(p, sizeof(p), i == efield ? "#2a7fff %s#%s" : "%s%s", n, sep[i]);
			strncat(s, p, sizeof(s) - strlen(s) - 1);
		}
		lv_label_set_text(l, s);
		lv_obj_t * z = lv_label_create(box);
		lv_obj_set_width(z, LV_PCT(100));
		lv_obj_set_style_text_align(z, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_text_color(z, C_DIM, 0);
		lv_label_set_text_fmt(z, "\n%s", zone);
		shell_hint(_("Left/Right: field  Up/Down: +-1  Fn+Up/Down: +-10  Enter: set"));
	}
}

static void tick(lv_timer_t * t) {
	bool live = visible && mode == S_SEC && secs[sec].rows == r_about;   /* the sensors move */
	lv_timer_set_period(t, live ? 500 : 2000);
	if(visible && (mode == S_TOP || mode == S_SEC)) draw();
}

void settings_key(const kev_t * ev) {
	if(mode == S_TOP) {
		switch(ev->code) {
		case LV_KEY_UP: if(sel > 0) sel--; break;
		case LV_KEY_DOWN: if(sel < NSECS - 1) sel++; break;
		case LV_KEY_ESC: case K_CLOSE: case LV_KEY_LEFT: shell_show(APP_HOME); return;
		case LV_KEY_ENTER: case LV_KEY_RIGHT: top_sel = sec = sel; sel = 0; mode = S_SEC; break;
		default:
			for(int i = 0; i < NSECS; i++)
				if(ev->code == secs[i].hotkey || ev->code == secs[i].hotkey - 32) { top_sel = sec = i; sel = 0; mode = S_SEC; break; }
			if(mode != S_SEC) return;
		}
	} else if(mode == S_SEC) {
		const ssec_t * S = &secs[sec];
		const srow_t * R = &S->rows[sel];
		switch(ev->code) {
		case LV_KEY_UP: if(sel > 0) sel--; break;
		case LV_KEY_DOWN: if(sel < S->n - 1) sel++; break;
		case K_CLOSE: shell_show(APP_HOME); return;
		case LV_KEY_ESC: mode = S_TOP; sel = top_sel; break;
		case LV_KEY_LEFT:
			if(R->change) R->change(-1);
			else { mode = S_TOP; sel = top_sel; }
			break;
		case LV_KEY_RIGHT: if(R->change) R->change(1); else if(R->enter) R->enter(); break;
		case LV_KEY_ENTER: if(R->enter) R->enter(); else if(R->change) R->change(1); break;
		default: return;
		}
		if(!visible) return;   /* the row opened another screen (Wi-Fi, Sound test, GPS) */
	} else if(mode == S_ZONE) {
		switch(ev->code) {
		case LV_KEY_UP: if(zsel > 0) zsel--; break;
		case LV_KEY_DOWN: if(zsel + 1 < nshown) zsel++; break;
		case K_PGUP: zsel = zsel > VIS ? zsel - VIS : 0; break;
		case K_PGDN: zsel = zsel + VIS < nshown ? zsel + VIS : (nshown ? nshown - 1 : 0); break;
		case LV_KEY_ESC: if(filter[0]) { filter[0] = 0; zfilter(); } else mode = S_SEC; break;
		case K_CLOSE: mode = S_SEC; break;
		case LV_KEY_BACKSPACE: if(filter[0]) { filter[strlen(filter) - 1] = 0; zfilter(); } break;
		case LV_KEY_ENTER: if(nshown) { set_zone(zones[shown[zsel]].name); mode = S_SEC; } break;
		default:
			if(ev->code >= ' ' && ev->code < 127) {
				size_t n = strlen(filter);
				if(n + 1 < sizeof(filter)) { filter[n] = (char)ev->code; filter[n + 1] = 0; zsel = 0; zfilter(); }
			} else return;
		}
	} else if(mode == S_PICK) {
		char t[80];
		switch(ev->code) {
		case LV_KEY_UP: if(tfsel > 0) tfsel--; break;
		case LV_KEY_DOWN: if(tfsel + 1 < ntfiles) tfsel++; break;
		case LV_KEY_ENTER:
			if(token_from(tfiles[tfsel].path, t, sizeof(t))) {
				gps_set_token(t);
				shell_toast(_("OpenCellID token read from %s\n(the file can be deleted now)"), tfiles[tfsel].path);
				mode = S_SEC;
			} else shell_toast("%s", _("No token in this file\n(16 or more letters, digits . - _)"));
			break;
		case LV_KEY_ESC: case K_CLOSE: mode = S_SEC; break;
		default: return;
		}
	} else if(mode == S_TEXT) {
		if(input_key(ev, &tf_field)) { draw(); return; }
		size_t n = strlen(tf_ed);
		switch(ev->code) {
		case LV_KEY_BACKSPACE: case LV_KEY_DEL: if(n) tf_ed[n - 1] = 0; break;
		case LV_KEY_ENTER: if(tf->apply(tf_ed)) mode = S_SEC; break;
		case LV_KEY_ESC: case K_CLOSE: mode = S_SEC; break;
		default:
			if(tf->ok(ev->code) && n + 1 < tf->max && n + 1 < sizeof(tf_ed)) { tf_ed[n] = (char)ev->code; tf_ed[n + 1] = 0; }
			else return;
		}
	} else {
		switch(ev->code) {
		case LV_KEY_LEFT: if(efield > 0) efield--; break;
		case LV_KEY_RIGHT: if(efield < 4) efield++; break;
		case LV_KEY_UP: ed_add(1); break;
		case LV_KEY_DOWN: ed_add(-1); break;
		case K_PGUP: ed_add(10); break;
		case K_PGDN: ed_add(-10); break;
		case LV_KEY_ENTER: ed_apply(); mode = S_SEC; break;
		case LV_KEY_ESC: case K_CLOSE: mode = S_SEC; break;
		default: return;
		}
	}
	draw();
}

void settings_show(bool on) {
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) return;
	read_zone();
	lights_load();
	mobile_load();
	if(resume && mode == S_SEC) resume = false;   /* back from Wi-Fi or Sound test: same section and row */
	else { resume = false; mode = S_TOP; sel = top_sel; }
	draw();
}

void settings_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_set_style_pad_row(box, 1, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_ACTIVE);
	lv_obj_set_hidden(box, true);
	lv_timer_create(tick, 2000, NULL);   /* the clock row, the mobile data state; 0.5 s in About */
	chg_load();   /* the battery charge limit into the kernel */
}
