/* SPDX-License-Identifier: MIT */
/* e72-clock.h: the clock policy of the programs that may set the system clock: e72-gps (GPS), e72-phoned (the
 * cell network's time, NITZ); e72shell's timesrc.c runs NTP by the same rules. The E72 has no RTC: the boot
 * sets the clock from Symbian's, these correct it.
 *
 *   /etc/e72-time.conf   SOURCE=auto|ntp|gps|network|symbian (written by e72shell Settings; auto by default)
 *   /run/e72-time.last   "<ntp|gps|network|manual> <unix time>": the last set or confirmation
 *
 * A source may set the clock when SOURCE names it, or with SOURCE=auto when no source ranked above it
 * (manual = ntp > gps > network) set or confirmed it within the last hour, or always when the clock is not set
 * at all (before 2025). Only when the clock is more than 2 s off, and never by more than a week once it is set
 * (a GPS week roll-over, a wrong network time). Header-only: each program is one C file. */
#ifndef E72_CLOCK_H
#define E72_CLOCK_H
#include <stdio.h>
#include <string.h>
#include <time.h>

#define E72_CLOCK_CONF "/etc/e72-time.conf"
#define E72_CLOCK_LAST "/run/e72-time.last"

static int e72_clock_rank(const char *src)
{
	return !strcmp(src, "manual") || !strcmp(src, "ntp") ? 3 : !strcmp(src, "gps") ? 2 : !strcmp(src, "network") ? 1 : 0;
}

static void e72_clock_source(char *out, size_t n)
{
	FILE *f = fopen(E72_CLOCK_CONF, "r");
	char l[64], v[16];
	snprintf(out, n, "auto");
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, "SOURCE=", 7) && sscanf(l + 7, "%15s", v) == 1)
			snprintf(out, n, "%s", v);
	if (f)
		fclose(f);
}

static time_t e72_clock_last(char *src, size_t n)
{
	FILE *f = fopen(E72_CLOCK_LAST, "r");
	char s[16] = "";
	long t = 0;
	if (f) {
		if (fscanf(f, "%15s %ld", s, &t) != 2)
			t = 0;
		fclose(f);
	}
	snprintf(src, n, "%s", t ? s : "");
	return (time_t)t;
}

static void e72_clock_note(const char *src, time_t t)
{
	FILE *f = fopen(E72_CLOCK_LAST ".tmp", "w");
	if (!f)
		return;
	fprintf(f, "%s %ld\n", src, (long)t);
	if (fclose(f) == 0)
		rename(E72_CLOCK_LAST ".tmp", E72_CLOCK_LAST);
}

/* `src` says the time is `t` (UTC, seconds). Returns 1 = the clock was set, 0 = left as it is; *off = t minus
 * the clock, *why = the reason when 0 (NULL: it agreed within 2 s). An agreeing source is recorded as a
 * confirmation unless a higher ranked one is more recent than an hour; `confirm_every` limits how often. */
static int e72_clock_offer(const char *src, double t, double *off, const char **why, int confirm_every)
{
	static time_t confirmed;
	char source[16], last[16];
	struct timespec now;
	struct tm tm;
	clock_gettime(CLOCK_REALTIME, &now);
	double d = t - ((double)now.tv_sec + now.tv_nsec / 1e9), ad = d < 0 ? -d : d;
	*off = d;
	*why = NULL;
	gmtime_r(&now.tv_sec, &tm);
	int unset = tm.tm_year + 1900 < 2025;
	e72_clock_source(source, sizeof(source));
	time_t lt = e72_clock_last(last, sizeof(last));
	int higher_recent = e72_clock_rank(last) > e72_clock_rank(src) && now.tv_sec - lt < 3600;
	if (!unset && strcmp(source, src) && (strcmp(source, "auto") || higher_recent)) {
		*why = strcmp(source, "auto") ? "not the time source (Settings)" : "a better source set it within the hour";
		return 0;
	}
	if (ad <= 2) {
		if (now.tv_sec - confirmed >= confirm_every) {
			e72_clock_note(src, now.tv_sec);
			confirmed = now.tv_sec;
		}
		return 0;
	}
	if (!unset && ad > 7 * 86400.0) {
		*why = "more than a week from the clock: not taken";
		return 0;
	}
	struct timespec set = {.tv_sec = (time_t)t, .tv_nsec = (long)((t - (double)(time_t)t) * 1e9)};
	if (clock_settime(CLOCK_REALTIME, &set)) {
		*why = "clock_settime failed";
		return 0;
	}
	e72_clock_note(src, set.tv_sec);
	confirmed = set.tv_sec;
	return 1;
}
#endif
