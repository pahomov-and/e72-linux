/* SPDX-License-Identifier: MIT */
/* The clock's source (Settings -> Date and time -> Time source). The E72 has no RTC: at boot the clock comes
 * from Symbian (the LinuxE72 loader writes Symbian's clock to the card, the initramfs' e72-boot.sh sets it),
 * always. What corrects it afterwards is the setting, /etc/e72-time.conf SOURCE=auto|ntp|gps|network|symbian
 * (the rules: utils/e72-clock.h):
 *   auto     NTP whenever there is a data network (Wi-Fi or mobile data), GPS when GPS is on and has a
 *            position (the service e72-gps -d), the cell network's time (NITZ, e72-phoned) after a
 *            registration; each only when no better one (NTP > GPS > network) set the clock within the hour
 *   ntp, gps, network   that one only;  symbian  nothing (Symbian's clock at boot stays)
 * A clock that is not set at all (before 2025: no time from Symbian) takes any of them.
 * NTP here: busybox ntpd -q against pool.ntp.org once a network is up, then every 6 hours; a failure is
 * tried again after 5 minutes. The last clock set (or confirmed) goes to /run/e72-time.last as
 * "<ntp|gps|manual> <unix time>" (e72-gps writes the gps lines), shown next to the setting. */
#include "shell.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TCONF "/etc/e72-time.conf"
#define TLAST "/run/e72-time.last"
#define NTP_EVERY (6 * 3600)
#define NTP_RETRY 300

static const char * const names[] = {"auto", "ntp", "gps", "network", "symbian"};
static int source = TS_AUTO;
static pid_t ntp_pid;
static bool ntp_by_user;
static time_t ntp_tried;   /* monotonic seconds of the last automatic attempt */

static time_t mono(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }

static void load(void) {
	FILE * f = fopen(TCONF, "r");
	char l[64];
	source = TS_AUTO;
	while(f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if(strncmp(l, "SOURCE=", 7)) continue;
		for(int i = 0; i < TS_N; i++) if(!strcmp(l + 7, names[i])) source = i;
	}
	if(f) fclose(f);
}

int timesrc_get(void) { return source; }
const char * timesrc_name(int s) {
	static const char * const shown[] = {"auto", "NTP", "GPS", "network", "Symbian"};
	return s >= 0 && s < TS_N ? shown[s] : "?";
}
void timesrc_set(int s) {
	if(s < 0 || s >= TS_N) return;
	source = s;
	FILE * f = fopen(TCONF ".tmp", "w");
	if(!f) { shell_toast(TCONF ": %s", strerror(errno)); return; }
	fprintf(f, "# written by e72shell Settings, read by e72shell, e72-gps -d, e72-phoned: auto | ntp | gps | network | symbian\nSOURCE=%s\n", names[s]);
	fclose(f);
	rename(TCONF ".tmp", TCONF);
	ntp_tried = 0;   /* auto / ntp: try at once if there is a network */
}

void timesrc_note(const char * src) {
	FILE * f = fopen(TLAST ".tmp", "w");
	if(!f) return;
	fprintf(f, "%s %ld\n", src, (long)time(NULL));
	fclose(f);
	rename(TLAST ".tmp", TLAST);
}

/* "NTP 10:21" (local time), "" = nothing yet this boot */
void timesrc_last(char * b, size_t n) {
	FILE * f = fopen(TLAST, "r");
	char s[16] = "";
	long t = 0;
	b[0] = 0;
	if(!f) return;
	if(fscanf(f, "%15s %ld", s, &t) != 2) t = 0;
	fclose(f);
	if(!t) return;
	struct tm tm;
	time_t tt = (time_t)t;
	localtime_r(&tt, &tm);
	char h[8];
	strftime(h, sizeof(h), "%H:%M", &tm);
	snprintf(b, n, "%s %s", !strcmp(s, "ntp") ? "NTP" : !strcmp(s, "gps") ? "GPS" : !strcmp(s, "network") ? _("network") : _("by hand"), h);
}

static bool clock_unset(void) {
	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	return tm.tm_year + 1900 < 2025;
}

/* a default route: Wi-Fi with its address, or mobile data */
static bool network_up(void) {
	FILE * f = fopen("/proc/net/route", "r");
	char l[160], ifn[16];
	unsigned long dst, gw, flags;
	bool up = false;
	while(f && fgets(l, sizeof(l), f))
		if(sscanf(l, "%15s %lx %lx %lx", ifn, &dst, &gw, &flags) == 4 && dst == 0 && (flags & 1)) up = true;
	if(f) fclose(f);
	return up;
}

void timesrc_ntp(bool by_user) {
	if(ntp_pid) return;
	ntp_by_user = by_user;
	ntp_pid = fork();
	if(ntp_pid == 0) {
		if(!freopen("/dev/null", "r", stdin) || !freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) {}
		execlp("timeout", "timeout", "20", "ntpd", "-n", "-q", "-p", "pool.ntp.org", (char *)NULL);
		_exit(127);
	}
	if(ntp_pid < 0) { ntp_pid = 0; return; }
	if(by_user) shell_toast("%s", _("syncing..."));
}
bool timesrc_ntp_running(void) { return ntp_pid != 0; }

static time_t last_ntp(void) {
	FILE * f = fopen(TLAST, "r");
	char s[16] = "";
	long t = 0;
	if(f) { if(fscanf(f, "%15s %ld", s, &t) != 2) t = 0; fclose(f); }
	return strcmp(s, "ntp") ? 0 : (time_t)t;
}

static void tick(lv_timer_t * t) {
	(void)t;
	if(ntp_pid) {
		int st;
		if(waitpid(ntp_pid, &st, WNOHANG) != ntp_pid) return;
		ntp_pid = 0;
		bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
		if(ok) timesrc_note("ntp");
		if(ntp_by_user) shell_toast("%s", ok ? _("time synced (NTP)") : _("NTP failed (no network?)"));
		return;
	}
	load();   /* a change from a terminal counts too */
	bool want = source == TS_AUTO || source == TS_NTP || clock_unset();
	if(!want || !network_up()) return;
	time_t last = last_ntp(), now = time(NULL);
	if(last && now - last < NTP_EVERY && !clock_unset()) return;
	if(ntp_tried && mono() - ntp_tried < NTP_RETRY) return;
	ntp_tried = mono();
	timesrc_ntp(false);
}

void timesrc_init(void) {
	load();
	lv_timer_create(tick, 2000, NULL);
}
