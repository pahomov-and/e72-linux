/* SPDX-License-Identifier: MIT */
/* e72-gps: the Nokia E72's GPS as NMEA, through the modem firmware.
 *
 * The modem firmware (run by e72rt) drives the GPS5350 receiver and serves positions on ISI resource 0x54
 * (PN_LOCATION, the protocol of the Nokia N900; Wireshark's packet-isi.c dissects it). This client opens a
 * positioning session, turns the firmware's reports into NMEA 0183 and closes the session when it ends, so
 * the receiver goes back into reset (battery). Requires e72rt with the GPS forwarding (rapuyama-linux
 * sim/gps_runtime.c). Layouts below are from the firmware (fw 091.004, builders c6372968, c6372a1e,
 * c6372cbe; sub-packet writers c6372bfa, c6372c96, c6372bb8, c63728a6), offsets from the transaction id
 * byte as the Phonet socket delivers it:
 *
 *   0x90 GPS_POWER_STATUS_REQ  [1] 0x90, [2] 0 start / 2 stop, [3] sub-blocks, [4..7] client tag,
 *                              [8..11] session (stop), sub-block 0x0901 (16 bytes): [4..7] mode (bits 2-3:
 *                              position fixes; 0 = only the last known position), [8..11] report contents
 *                              (bit 0 satellites, bit 1 serving cell, bit 2 sub-packet 6), [12..13]
 *                              interval in 100 ms (>= 1 s), [14] bit 0 only on change, [15] max age (s)
 *   0x91 GPS_POWER_STATUS_RSP  [2] 1 started, 0x21 stopped, 0x20 failed ([3] reason), [4..7] tag,
 *                              [8..11] session
 *   0x92 GPS_DATA_IND          [2] 1 (0x20 + reason: the session failed), [4..7] session, [8] count,
 *                              sub-packets from [12]: [0] 9, [1] type, [2..3] length incl. this header;
 *                              big-endian fields:
 *     0x02 position (28)  +4 latitude, +8 longitude (u32 x 360/2^32, above 180 = negative), +16 horizontal
 *                         error (cm), +22 / +26 altitude pair (half metres, Wireshark: (A - B) / 2;
 *                         +26 = 0x8000: none), +24 vertical error (half metres)
 *     0x03 time (16)      +4 year, +6 month, +7 day, +9 hour, +10 minute, +12 milliseconds of the minute
 *     0x04 movement (20)  +4 course (1/100 degree), +10 speed (cm/s), +14 climb (cm/s, signed)
 *     0x05 satellites     +4 count, from +8 12 bytes each: +0 PRN, +2 used, +4 C/N0 (1/100 dB-Hz),
 *                         +6 elevation, +8 azimuth (1/100 degree)
 *     0x06, 0x07 / 0x08 (serving cell: private, never asked for) are skipped
 * Not yet checked against a report with a fix (first trials: night, indoors): -v prints the raw fields
 * (never the coordinates) to compare.
 *
 *   e72-gps [-i seconds] [-t seconds] [-p link] [-m mask] [-v]   NMEA on stdout, or on a pseudo-terminal
 *                                                                 that `link` points to (gpsd -n link)
 *   e72-gps -k                                                    stop sessions 1..16 (one left running
 *                                                                 by a killed client keeps the GPS on)
 *   e72-gps --parse <hex>                                         test: one 0x92 (from the tid) to NMEA
 *   e72-gps -d [-f]                                               the desktop's service (below); -f: stay
 *                                                                 in the foreground
 * Status lines on stderr: fix or not, satellites, error estimates; no coordinates.
 *
 * Service (-d), for e72shell's GPS screen and Settings:
 *   /etc/e72-gps.conf   GPS=on|off, INTERVAL=<seconds> (1..60); written by e72shell, re-read on SIGHUP
 *                       (off: the session is closed and the service exits; a new interval: a new session)
 *   /run/e72-gps.state  rewritten on every report, 0600 (it holds the position): "state <s>" (no-modem,
 *                       starting, searching, fix, failed), "interval", "session", "sats <in view> <used>",
 *                       "time <ISO 8601 UTC>", "lat", "lon", "eph", "alt", "epv", "speed" (m/s), "course",
 *                       "climb", one "sat <prn> <used> <C/N0> <elevation> <azimuth>" per satellite
 *   /dev/gps0           NMEA for other programs (gpsd -n /dev/gps0)
 *   /run/e72-gps.pid, /run/e72-gps.log (status lines)
 * It waits for the modem runtime (e72rt, ~60 s after boot), and a failed or silent session is opened again
 * after 10, 30, then 60 s. SIGTERM closes the session and ends it.
 *
 * The clock (service only): the first report with a position logs "GPS time - system clock". With
 * /etc/e72-time.conf SOURCE=gps, or SOURCE=auto (the default) unless NTP set the clock within the last hour
 * (/run/e72-time.last "ntp <time>"), a difference over 2 s sets the system clock; never by more than a week
 * when the clock is already set (a GPS week roll-over), always when it is not (before 2025). A clock set or
 * confirmed (at most every 10 min) is recorded in /run/e72-time.last as "gps <unix time>". */
#define _GNU_SOURCE	/* posix_openpt, ptsname */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <linux/phonet.h>

#ifndef AF_PHONET
#define AF_PHONET 35
#endif
#define PN_LOCATION 0x54
#define GPS_STATUS_IND 0x7d
#define GPS_POWER_STATUS_REQ 0x90
#define GPS_POWER_STATUS_RSP 0x91
#define GPS_DATA_IND 0x92
#define TID 0x47
#define MODE_FIXES 4		/* sub-block 0x0901 +4: bit 2 = positioning (pnping test 2026-12-11) */
#define CONTENT_SATELLITES 1	/* +8 bit 0; bit 1 (serving cell) is never asked for */
#define MAX_SATS 32

struct sat {
	int prn, used;
	double cn0, elevation, azimuth;
	uint8_t raw[12];
};
struct report {
	int status, reason, have_time, have_pos, have_move, have_alt;
	int year, month, day, hour, minute;
	double second;
	double lat, lon, eph, alt, epv;
	double course, speed, climb;	/* degrees, m/s, m/s */
	int nsat;
	struct sat sat[MAX_SATS];
};

#define CONF "/etc/e72-gps.conf"
#define STATE_F "/run/e72-gps.state"
#define PID_F "/run/e72-gps.pid"
#define LOG_F "/run/e72-gps.log"
#define NMEA_LINK "/dev/gps0"
#define MODEM_PID "/run/e72-mobile/e72rt.pid"
#define MODEM_STATE "/run/e72-mobile/state"
#define TIME_CONF "/etc/e72-time.conf"
#define TIME_LAST "/run/e72-time.last"

static int pn = -1, verbose, out = 1;
static volatile sig_atomic_t quit, reload;
static uint32_t session;
static const char *state_path;	/* the service's state file, NULL = none */

static void on_signal(int s) { (void)s; quit = 1; }
static void on_hup(int s) { (void)s; reload = 1; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static unsigned be16(const uint8_t *p) { return (unsigned)(p[0] << 8 | p[1]); }

static void note(const char *f, ...)
{
	va_list a;
	va_start(a, f);
	fprintf(stderr, "e72-gps: ");
	vfprintf(stderr, f, a);
	fputc('\n', stderr);
	va_end(a);
}

/* ---- ISI 0x54 ---- */
static int send_req(int action, uint32_t sess, unsigned interval_ds, uint32_t content)
{
	uint8_t m[32] = {TID, GPS_POWER_STATUS_REQ, (uint8_t)action, action == 0 ? 1 : 0};
	uint32_t tag = (uint32_t)getpid();
	unsigned n = 12;
	for (int i = 0; i < 4; i++) {
		m[4 + i] = (uint8_t)(tag >> (24 - 8 * i));
		m[8 + i] = (uint8_t)(sess >> (24 - 8 * i));
	}
	if (action == 0) {
		uint8_t *b = m + 12;
		b[0] = 0x09, b[1] = 0x01, b[2] = 0x00, b[3] = 0x10;
		b[7] = MODE_FIXES;
		b[8] = (uint8_t)(content >> 24), b[9] = (uint8_t)(content >> 16), b[10] = (uint8_t)(content >> 8);
		b[11] = (uint8_t)content;
		b[12] = (uint8_t)(interval_ds >> 8), b[13] = (uint8_t)interval_ds;
		n += 16;
	}
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = 0, .spn_resource = PN_LOCATION};
	if (sendto(pn, m, n, 0, (const struct sockaddr *)&to, sizeof(to)) != (ssize_t)n) {
		note("send to the location server: %s", strerror(errno));
		return -1;
	}
	return 0;
}

/* one message from resource 0x54 within ms; its length, 0 on timeout, -1 on error or signal */
static ssize_t receive(uint8_t *m, size_t size, int ms)
{
	struct pollfd p = {.fd = pn, .events = POLLIN};
	int r = poll(&p, 1, ms);
	if (r <= 0)
		return r;
	struct sockaddr_pn from;
	socklen_t fl = sizeof(from);
	ssize_t n = recvfrom(pn, m, size, 0, (struct sockaddr *)&from, &fl);
	return n < 0 || from.spn_resource == PN_LOCATION ? n : 0;
}

static void parse_report(const uint8_t *m, size_t n, struct report *r)
{
	memset(r, 0, sizeof(*r));
	r->status = m[2];
	r->reason = m[3];
	if (n < 12)
		return;
	unsigned count = m[8];
	size_t off = 12;
	for (unsigned i = 0; i < count && off + 4 <= n; i++) {
		const uint8_t *s = m + off;
		unsigned type = s[1], len = be16(s + 2);
		if (len < 4 || off + len > n)
			break;
		if (type == 0x02 && len >= 28) {
			uint32_t la = be32(s + 4), lo = be32(s + 8);
			if (la != 0xffffffffu && lo != 0xffffffffu) {
				r->have_pos = 1;
				r->lat = la * (360.0 / 4294967296.0);
				r->lon = lo * (360.0 / 4294967296.0);
				if (r->lat > 180)
					r->lat -= 360;
				if (r->lon > 180)
					r->lon -= 360;
			}
			uint32_t e = be32(s + 16);
			r->eph = e == 0xffffffffu ? -1 : e / 100.0;
			unsigned a = be16(s + 22), b = be16(s + 26), v = be16(s + 24);
			r->have_alt = b != 0x8000;
			r->alt = ((int)a - (int)b) / 2.0;
			r->epv = v == 0xffff || v == 0xfffe ? -1 : v / 2.0;
			if (verbose)
				note("position: +12 %08x +16 %08x +20 %02x alt pair %04x %04x vert %04x", be32(s + 12),
				     e, s[20], a, b, v);
		} else if (type == 0x03 && len >= 16) {
			r->have_time = 1;
			r->year = (int)be16(s + 4);
			r->month = s[6];
			r->day = s[7];
			r->hour = s[9];
			r->minute = s[10];
			r->second = be16(s + 12) / 1000.0;
		} else if (type == 0x04 && len >= 20) {
			r->have_move = 1;
			r->course = be16(s + 4) / 100.0;
			r->speed = be16(s + 10) / 100.0;
			r->climb = (int16_t)be16(s + 14) / 100.0;
			if (verbose)
				note("movement: %04x %04x %04x %04x %04x %04x %04x", be16(s + 4), be16(s + 6),
				     be16(s + 8), be16(s + 10), be16(s + 12), be16(s + 14), be16(s + 16));
		} else if (type == 0x05 && len >= 8) {
			unsigned k = s[4];
			for (unsigned j = 0; j < k && r->nsat < MAX_SATS && 8 + 12 * (j + 1) <= len; j++) {
				const uint8_t *t = s + 8 + 12 * j;
				struct sat *x = &r->sat[r->nsat++];
				x->prn = (int)be16(t);
				x->used = t[2] != 0;
				x->cn0 = be16(t + 4) / 100.0;
				x->elevation = (int16_t)be16(t + 6) / 100.0;
				x->azimuth = be16(t + 8) / 100.0;
				memcpy(x->raw, t, 12);
			}
		} else if (verbose) {
			note("sub-packet type %02x, %u bytes, skipped", type, len);
		}
		off += len;
	}
}

/* ---- NMEA ---- */
static int nmea_fd = 1;
static void nmea(const char *f, ...)
{
	char body[200], line[220];
	va_list a;
	va_start(a, f);
	vsnprintf(body, sizeof(body), f, a);
	va_end(a);
	unsigned ck = 0;
	for (const char *c = body; *c; c++)
		ck ^= (unsigned char)*c;
	int k = snprintf(line, sizeof(line), "$%s*%02X\r\n", body, ck);
	if (out && write(nmea_fd, line, (size_t)k) < 0 && errno != EAGAIN && errno != EIO) {
		note("NMEA output: %s", strerror(errno));
		out = 0;
	}
}
static int rnd(double v) { return (int)(v + 0.5); }	/* v >= 0; no libm (build-all links none) */
static void angle(char *b, size_t size, double v, int degree_digits, char pos, char neg)
{
	double a = v < 0 ? -v : v;
	int d = (int)a;
	double mi = (a - d) * 60;
	if (mi >= 59.99995) {	/* the rounding of %07.4f must not print 60 minutes */
		d++;
		mi = 0;
	}
	snprintf(b, size, "%0*d%07.4f,%c", degree_digits, d, mi, v < 0 ? neg : pos);
}
static void emit(const struct report *r)
{
	char t[16] = "", d[12] = "", la[40] = ",", lo[40] = ",";
	if (r->have_time) {
		snprintf(t, sizeof(t), "%02d%02d%05.2f", r->hour, r->minute, r->second < 59.995 ? r->second : 59.99);
		snprintf(d, sizeof(d), "%02d%02d%02d", r->day % 100, r->month % 100, r->year % 100);
	}
	if (r->have_pos) {
		angle(la, sizeof(la), r->lat, 2, 'N', 'S');
		angle(lo, sizeof(lo), r->lon, 3, 'E', 'W');
	}
	int used = 0;
	for (int i = 0; i < r->nsat; i++)
		used += r->sat[i].used;
	char alt[24] = ",";
	if (r->have_pos && r->have_alt)
		snprintf(alt, sizeof(alt), "%.1f,M", r->alt);
	nmea("GPGGA,%s,%s,%s,%d,%02d,,%s,,M,,", t, la, lo, r->have_pos ? 1 : 0, used, alt);
	char spd[16] = "", crs[16] = "";
	if (r->have_pos && r->have_move) {
		snprintf(spd, sizeof(spd), "%.2f", r->speed * 1.943844);
		snprintf(crs, sizeof(crs), "%.1f", r->course);
	}
	nmea("GPRMC,%s,%c,%s,%s,%s,%s,%s,,,%c", t, r->have_pos ? 'A' : 'V', la, lo, spd, crs, d, r->have_pos ? 'A' : 'N');
	char prns[64] = "";
	int k = 0;
	for (int i = 0; i < r->nsat && k < 12; i++)
		if (r->sat[i].used) {
			size_t l = strlen(prns);
			snprintf(prns + l, sizeof(prns) - l, "%02d,", r->sat[i].prn);
			k++;
		}
	for (; k < 12; k++)
		strncat(prns, ",", sizeof(prns) - strlen(prns) - 1);
	nmea("GPGSA,A,%d,%s,,", r->have_pos ? (r->have_alt ? 3 : 2) : 1, prns);
	int msgs = (r->nsat + 3) / 4;
	for (int g = 0; g < msgs; g++) {
		char s[160];
		int l = snprintf(s, sizeof(s), "GPGSV,%d,%d,%02d", msgs, g + 1, r->nsat);
		for (int i = 4 * g; i < r->nsat && i < 4 * g + 4; i++) {
			const struct sat *x = &r->sat[i];
			l += snprintf(s + l, sizeof(s) - (size_t)l, ",%02d,%02d,%03d,%02d", x->prn,
				      x->elevation > 0 ? rnd(x->elevation) : 0, rnd(x->azimuth) % 360, rnd(x->cn0));
		}
		nmea("%s", s);
	}
}

/* ---- the clock from GPS (the service only) ---- */
static double dabs(double v) { return v < 0 ? -v : v; }
static int time_source_allows(void)	/* SOURCE=auto|gps (auto: the default) */
{
	FILE *f = fopen(TIME_CONF, "r");
	char l[64], src[16] = "auto";
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, "SOURCE=", 7))
			sscanf(l + 7, "%15s", src);
	if (f)
		fclose(f);
	return !strcmp(src, "gps") ? 2 : !strcmp(src, "auto") ? 1 : 0;
}
static time_t last_sync(char *src, size_t n)
{
	FILE *f = fopen(TIME_LAST, "r");
	long t = 0;
	char s[16] = "";
	if (f) {
		if (fscanf(f, "%15s %ld", s, &t) != 2)
			t = 0;
		fclose(f);
	}
	snprintf(src, n, "%s", s);
	return (time_t)t;
}
static void note_sync(time_t t)
{
	FILE *f = fopen(TIME_LAST ".tmp", "w");
	if (!f)
		return;
	fprintf(f, "gps %ld\n", (long)t);
	if (fclose(f) == 0)
		rename(TIME_LAST ".tmp", TIME_LAST);
}
static void gps_clock(const struct report *r)
{
	static int logged, far_logged;
	static time_t confirmed;
	if (!r->have_pos || !r->have_time || r->year < 2025 || r->year > 2099 || r->month < 1 || r->month > 12)
		return;
	struct tm tm = {.tm_year = r->year - 1900, .tm_mon = r->month - 1, .tm_mday = r->day, .tm_hour = r->hour,
			.tm_min = r->minute};
	double gps = (double)timegm(&tm) + r->second;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	double sys = (double)now.tv_sec + now.tv_nsec / 1e9, off = gps - sys;
	if (!logged++)
		note("GPS time - system clock: %+.2f s", off);
	int allow = time_source_allows();
	struct tm st;
	gmtime_r(&now.tv_sec, &st);
	int unset = st.tm_year + 1900 < 2025;
	if (!allow && !unset)
		return;
	if (dabs(off) <= 2) {
		if (now.tv_sec - confirmed >= 600) {	/* the clock agrees: recorded as checked by GPS */
			char src[16];
			time_t t = last_sync(src, sizeof(src));
			if (allow == 2 || strcmp(src, "ntp") || now.tv_sec - t > 3600)
				note_sync(now.tv_sec);
			confirmed = now.tv_sec;
		}
		return;
	}
	if (!unset && dabs(off) > 7 * 86400.0) {
		if (!far_logged++)
			note("GPS time %+.0f s from the clock: not taken (a GPS week roll-over?)", off);
		return;
	}
	if (allow == 1 && !unset) {
		char src[16];
		time_t t = last_sync(src, sizeof(src));
		if (!strcmp(src, "ntp") && now.tv_sec - t < 3600)
			return;	/* auto: NTP set it within the hour, NTP is the better one */
	}
	struct timespec set = {.tv_sec = (time_t)gps, .tv_nsec = (long)((gps - (double)(time_t)gps) * 1e9)};
	if (clock_settime(CLOCK_REALTIME, &set)) {
		note("set the clock: %s", strerror(errno));
		return;
	}
	note("clock set from GPS (it was %+.1f s off)", off);
	note_sync(set.tv_sec);
	confirmed = set.tv_sec;
}

/* ---- the service's state file ---- */
static void write_state(const char *st, const struct report *r, unsigned interval_ds)
{
	if (!state_path)
		return;
	char tmp[64];
	snprintf(tmp, sizeof(tmp), "%s.tmp", state_path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) {
		if (fd >= 0)
			close(fd);
		return;
	}
	fprintf(f, "state %s\ninterval %.1f\nsession %u\n", st, interval_ds / 10.0, (unsigned)session);
	if (r) {
		int used = 0;
		for (int i = 0; i < r->nsat; i++)
			used += r->sat[i].used;
		fprintf(f, "sats %d %d\n", r->nsat, used);
		if (r->have_time)
			fprintf(f, "time %04d-%02d-%02dT%02d:%02d:%05.2fZ\n", r->year, r->month, r->day, r->hour, r->minute,
				r->second < 59.995 ? r->second : 59.99);
		if (r->have_pos) {
			fprintf(f, "lat %.7f\nlon %.7f\n", r->lat, r->lon);
			if (r->eph >= 0)
				fprintf(f, "eph %.1f\n", r->eph);
			if (r->have_alt)
				fprintf(f, "alt %.1f\n", r->alt);
			if (r->epv >= 0)
				fprintf(f, "epv %.1f\n", r->epv);
			if (r->have_move)
				fprintf(f, "speed %.2f\ncourse %.1f\nclimb %.2f\n", r->speed, r->course, r->climb);
		}
		for (int i = 0; i < r->nsat; i++)
			fprintf(f, "sat %d %d %.1f %.1f %.1f\n", r->sat[i].prn, r->sat[i].used, r->sat[i].cn0,
				r->sat[i].elevation, r->sat[i].azimuth);
	}
	if (fclose(f) == 0)
		rename(tmp, state_path);
}

/* ---- the session ---- */
static int pty_link(const char *link)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (m < 0 || grantpt(m) || unlockpt(m)) {
		note("pseudo-terminal: %s", strerror(errno));
		return -1;
	}
	const char *slave = ptsname(m);
	int s = slave ? open(slave, O_RDWR | O_NOCTTY) : -1;
	struct termios tio;
	if (s >= 0 && !tcgetattr(s, &tio)) {	/* raw: no echo, no CR/LF translation for gpsd */
		cfmakeraw(&tio);
		tcsetattr(s, TCSANOW, &tio);
	}
	/* s stays open: the master's writes succeed while no reader has the slave */
	unlink(link);
	if (!slave || symlink(slave, link)) {
		note("%s -> %s: %s", link, slave ? slave : "?", strerror(errno));
		return -1;
	}
	note("NMEA on %s (%s)", link, slave);
	return m;
}

static int stop_session(uint32_t sess, int ms)
{
	uint8_t m[512];
	if (send_req(2, sess, 0, 0))
		return -1;
	for (int left = ms; left > 0; left -= 100) {
		ssize_t n = receive(m, sizeof(m), 100);
		if (n >= 12 && m[1] == GPS_POWER_STATUS_RSP && be32(m + 8) == sess)
			return m[2] == 0x21 ? 0 : -1;
	}
	return -1;
}

static int run(unsigned interval_ds, unsigned seconds, uint32_t content)
{
	uint8_t m[2048];
	write_state("starting", NULL, interval_ds);
	if (send_req(0, 0, interval_ds, content))
		return 1;
	ssize_t n = 0;
	/* not cut short by a signal: a session opened after we left would keep the GPS on */
	for (int left = 5000; left > 0; left -= 100) {
		n = receive(m, sizeof(m), 100);
		if (n >= 12 && m[1] == GPS_POWER_STATUS_RSP)
			break;
		n = 0;
	}
	if (n < 12) {
		note("no answer from the location server (resource 0x54): is e72rt running?");
		return 1;
	}
	if (m[2] != 1) {
		note("session refused: status %02x reason %02x", m[2], m[3]);
		return 1;
	}
	session = be32(m + 8);
	note("session %u started, a report every %.1f s", (unsigned)session, interval_ds / 10.0);
	time_t start = time(NULL), last = start, said = 0;
	int was_fix = -1, rc = 0;
	write_state("searching", NULL, interval_ds);
	while (!quit && !reload && (!seconds || time(NULL) - start < (time_t)seconds)) {
		n = receive(m, sizeof(m), 1000);
		time_t now = time(NULL);
		if (n >= 2 && m[1] == GPS_DATA_IND && n >= 12 && be32(m + 4) == session) {
			struct report r;
			parse_report(m, (size_t)n, &r);
			last = now;
			if (r.status != 1) {
				note("the receiver failed: status %02x reason %02x (the GPS did not answer?)", r.status, r.reason);
				rc = 1;
				break;
			}
			emit(&r);
			write_state(r.have_pos ? "fix" : "searching", &r, interval_ds);
			if (state_path)
				gps_clock(&r);
			int used = 0;
			for (int i = 0; i < r.nsat; i++)
				used += r.sat[i].used;
			if (r.have_pos != was_fix || now - said >= 30) {
				if (r.have_pos)
					note("fix: %d of %d satellites used, error %.0f m horizontal, %.0f m vertical", used,
					     r.nsat, r.eph, r.epv);
				else
					note("no fix yet: %d satellites in view", r.nsat);
				was_fix = r.have_pos;
				said = now;
			}
			if (verbose && r.nsat) {
				const uint8_t *x = r.sat[0].raw;
				note("satellite 0 raw: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", x[0], x[1],
				     x[2], x[3], x[4], x[5], x[6], x[7], x[8], x[9], x[10], x[11]);
			}
		} else if (n >= 3 && m[1] == GPS_STATUS_IND) {
			note("status: %s", m[2] == 0 ? "off" : m[2] == 1 ? "no fix" : m[2] == 2 ? "fix" : "?");
		} else if (n >= 12 && m[1] == GPS_POWER_STATUS_RSP && be32(m + 8) == session && m[2] == 0x21) {
			note("the server closed session %u", (unsigned)session);
			session = 0;
			rc = 1;
			break;
		} else if (n < 0 && !quit && errno != EINTR) {	/* EINTR: SIGHUP, the loop's test sees it */
			note("receive: %s", strerror(errno));
			rc = 1;
			break;
		}
		if (now - last > (time_t)(20 + interval_ds / 10)) {	/* the runtime went away, or the session */
			note("no report for %ld s", (long)(now - last));
			rc = 1;
			break;
		}
	}
	if (session) {
		if (stop_session(session, 3000))
			note("session %u: no stop confirmation (e72-gps -k stops it)", (unsigned)session);
		else
			note("session %u stopped", (unsigned)session);
	}
	return rc;
}

/* ---- the service (-d) ---- */
static int conf_load(unsigned *interval_ds)
{
	FILE *f = fopen(CONF, "r");
	char l[64];
	int on = 0;
	*interval_ds = 10;
	while (f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if (!strncmp(l, "GPS=", 4))
			on = !strcmp(l + 4, "on");
		else if (!strncmp(l, "INTERVAL=", 9)) {
			int v = atoi(l + 9);
			*interval_ds = (unsigned)(v < 1 ? 1 : v > 60 ? 60 : v) * 10;
		}
	}
	if (f)
		fclose(f);
	return on;
}
static int modem_up(void)
{
	char st[32] = "";
	FILE *f = access(MODEM_PID, F_OK) ? NULL : fopen(MODEM_STATE, "r");
	if (!f)
		return 0;
	if (!fgets(st, sizeof(st), f))
		st[0] = 0;
	fclose(f);
	return st[0] && strncmp(st, "stopped", 7);
}
static void pause_ms(int ms)	/* until a signal */
{
	for (; ms > 0 && !quit && !reload; ms -= 200)
		poll(NULL, 0, 200);
}
static int running(void)	/* a service already runs: its pid */
{
	FILE *f = fopen(PID_F, "r");
	int p = 0;
	char comm[32] = "", path[48];
	if (f) {
		if (fscanf(f, "%d", &p) != 1)
			p = 0;
		fclose(f);
	}
	if (p <= 0 || p == getpid() || kill(p, 0))
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/comm", p);
	f = fopen(path, "r");
	if (f) {
		if (!fgets(comm, sizeof(comm), f))
			comm[0] = 0;
		fclose(f);
	}
	return strncmp(comm, "e72-gps", 7) ? 0 : p;
}
static int service(int foreground)
{
	unsigned interval;
	if (!conf_load(&interval))
		return 0;	/* GPS=off: nothing to run */
	if (running()) {
		note("already running (%s)", PID_F);
		return 0;
	}
	if (!foreground) {
		pid_t p = fork();
		if (p < 0)
			return 1;
		if (p > 0)
			return 0;
		setsid();
		int fd = open(LOG_F, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
		}
		if (fd >= 0)
			dup2(fd, 2);
	}
	FILE *pf = fopen(PID_F, "w");
	if (pf) {
		fprintf(pf, "%d\n", (int)getpid());
		fclose(pf);
	}
	struct sigaction sa = {.sa_handler = on_signal}, sh = {.sa_handler = on_hup};
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sh, NULL);
	signal(SIGPIPE, SIG_IGN);
	nmea_fd = pty_link(NMEA_LINK);
	out = nmea_fd >= 0;
	state_path = STATE_F;
	int wait_s = 0, said_modem = 0;
	while (!quit) {
		if (reload) {
			reload = 0;
			if (!conf_load(&interval)) {
				note("switched off");
				break;
			}
		}
		if (!modem_up()) {
			if (!said_modem++)
				note("waiting for the modem runtime");
			write_state("no-modem", NULL, interval);
			pause_ms(5000);
			continue;
		}
		said_modem = 0;
		session = 0;
		if (run(interval, 0, CONTENT_SATELLITES) == 0) {
			wait_s = 0;
			continue;	/* SIGHUP (reload) or SIGTERM */
		}
		wait_s = wait_s < 10 ? 10 : wait_s < 30 ? 30 : 60;
		note("trying again in %d s", wait_s);
		write_state("failed", NULL, interval);
		pause_ms(wait_s * 1000);
	}
	unlink(STATE_F);
	unlink(NMEA_LINK);
	unlink(PID_F);
	return 0;
}

static int parse_test(const char *hex)
{
	uint8_t m[1024];
	size_t n = 0;
	for (const char *h = hex; *h && n < sizeof(m);) {
		unsigned v;
		if (*h == ' ' || *h == ':') {
			h++;
			continue;
		}
		if (sscanf(h, "%2x", &v) != 1)
			return 2;
		m[n++] = (uint8_t)v;
		h += 2;
	}
	if (n < 12 || m[1] != GPS_DATA_IND) {
		note("--parse: a 0x92 from the transaction id, at least 12 bytes");
		return 2;
	}
	struct report r;
	verbose = 1;
	parse_report(m, n, &r);
	emit(&r);
	return 0;
}

int main(int argc, char **argv)
{
	unsigned interval = 10, seconds = 0;
	uint32_t content = CONTENT_SATELLITES;
	const char *link = NULL;
	int kill_all = 0, daemon = 0, foreground = 0;
	if (argc == 3 && !strcmp(argv[1], "--parse"))
		return parse_test(argv[2]);
	for (int c; (c = getopt(argc, argv, "i:t:p:m:vkdf")) != -1;) {
		switch (c) {
		case 'i': interval = (unsigned)rnd(atof(optarg) * 10); break;
		case 't': seconds = (unsigned)atoi(optarg); break;
		case 'p': link = optarg; break;
		case 'm': content = (uint32_t)strtoul(optarg, NULL, 0) & ~2u; break;	/* never the serving cell */
		case 'v': verbose = 1; break;
		case 'k': kill_all = 1; break;
		case 'd': daemon = 1; break;
		case 'f': foreground = 1; break;
		default:
			fprintf(stderr, "usage: e72-gps [-i seconds] [-t seconds] [-p link] [-m mask] [-v] | -k | -d [-f] | --parse <hex>\n");
			return 2;
		}
	}
	if (interval < 10)
		interval = 10;	/* the server's minimum: 1 s */
	pn = socket(AF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	struct sockaddr_pn me = {.spn_family = AF_PHONET};	/* object 0: the kernel picks a free one */
	if (pn < 0 || bind(pn, (struct sockaddr *)&me, sizeof(me)) < 0) {
		note("Phonet socket: %s", strerror(errno));
		return 1;
	}
	if (kill_all) {
		int stopped = 0;
		for (uint32_t s = 1; s <= 16; s++)
			if (!stop_session(s, 300)) {
				note("session %u stopped", (unsigned)s);
				stopped++;
			}
		note("%d session(s) stopped", stopped);
		return 0;
	}
	if (daemon)
		return service(foreground);
	struct sigaction sa = {.sa_handler = on_signal};	/* no SA_RESTART: poll returns on a signal */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	if (link && (nmea_fd = pty_link(link)) < 0)
		return 1;
	int rc = run(interval, seconds, content);
	if (link)
		unlink(link);
	return rc;
}
