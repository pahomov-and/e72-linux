/* SPDX-License-Identifier: MIT */
/* e72-latency: wake-up latency of a real-time thread on the E72 (a small cyclictest).
 *
 * A SCHED_FIFO thread (priority 50 = e72rt's E5RT_FIFO) sleeps to absolute deadlines every
 * <interval> us (clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME) and measures how late it wakes up:
 * timer resolution (HZ) + the time the kernel keeps it off the cpu (preemption model).
 * Reference: the modem runtime has 3.2 ms to serve the SIM RX FIFO (32 bytes at ~10 bytes/ms); a
 * later wake-up there loses card bytes (docs/mobile.md, rec/007).
 *
 *   e72-latency [-p prio] [-i interval_us] [-d seconds] [-q]
 * Prints a histogram (powers of two, us), the maximum and the count over 3200 us; with -q only
 * the summary line. Run it with a load (SD writes, network, the desktop) to see the bad cases. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SIM_DEADLINE_US 3200

static int64_t ns(const struct timespec *t) { return (int64_t)t->tv_sec * 1000000000 + t->tv_nsec; }

int main(int argc, char **argv)
{
	int prio = 50, interval = 1000, seconds = 60, quiet = 0, c;
	while ((c = getopt(argc, argv, "p:i:d:q")) != -1) {
		switch (c) {
		case 'p': prio = atoi(optarg); break;
		case 'i': interval = atoi(optarg); break;
		case 'd': seconds = atoi(optarg); break;
		case 'q': quiet = 1; break;
		default:
			fprintf(stderr, "usage: e72-latency [-p prio] [-i interval_us] [-d seconds] [-q]\n");
			return 2;
		}
	}
	if (interval < 100 || seconds < 1 || prio < 0 || prio > 99) {
		fprintf(stderr, "e72-latency: interval >= 100 us, seconds >= 1, prio 0..99\n");
		return 2;
	}
	if (mlockall(MCL_CURRENT | MCL_FUTURE))
		perror("mlockall");
	if (prio) {
		struct sched_param sp = {.sched_priority = prio};
		if (sched_setscheduler(0, SCHED_FIFO, &sp)) {
			perror("SCHED_FIFO (root?)");
			return 1;
		}
	}
	unsigned long hist[24] = {0}, n = 0, over = 0;
	int64_t max = 0, sum = 0;
	struct timespec next, now;
	clock_gettime(CLOCK_MONOTONIC, &next);
	int64_t end = ns(&next) + (int64_t)seconds * 1000000000;
	for (;;) {
		next.tv_nsec += interval * 1000L;
		while (next.tv_nsec >= 1000000000) {
			next.tv_nsec -= 1000000000;
			next.tv_sec++;
		}
		int e;
		while ((e = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)) == EINTR) {}
		if (e) {
			fprintf(stderr, "clock_nanosleep: %s\n", strerror(e));
			return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		int64_t lat = (ns(&now) - ns(&next)) / 1000;	/* us */
		if (lat < 0)
			lat = 0;
		int b = 0;
		while (b < 23 && (1LL << b) <= lat)
			b++;
		hist[b]++;
		n++;
		sum += lat;
		if (lat > max)
			max = lat;
		if (lat > SIM_DEADLINE_US)
			over++;
		if (ns(&now) >= end)
			break;
		/* a late wake-up skips the deadlines it missed, like a periodic task would */
		if (ns(&now) > ns(&next) + interval * 1000L) {
			int64_t t = ns(&now);
			next.tv_sec = t / 1000000000;
			next.tv_nsec = t % 1000000000;
		}
	}
	if (!quiet) {
		printf("latency histogram (us):\n");
		for (int b = 0; b < 24; b++)
			if (hist[b])
				printf("  %7lld..%-7lld %lu\n", b ? 1LL << (b - 1) : 0LL, (1LL << b) - 1, hist[b]);
	}
	printf("e72-latency: prio %d interval %d us, %lu wake-ups in %d s: avg %lld us, max %lld us, over %d us: %lu\n",
	       prio, interval, n, seconds, n ? (long long)(sum / (int64_t)n) : 0LL, (long long)max, SIM_DEADLINE_US, over);
	return 0;
}
