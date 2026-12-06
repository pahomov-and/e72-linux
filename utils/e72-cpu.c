// SPDX-License-Identifier: MIT
/* e72-cpu: the CPU frequency of the Nokia E72 (kernel driver rapuyama-cpufreq: 192 / 450 / 597 MHz).
 *
 * usage: e72-cpu                 the current frequency, governor and mode
 *        e72-cpu low|mid|high    192 / 450 / 597 MHz (userspace governor)
 *        e72-cpu auto            the ondemand governor picks the frequency by load
 *        e72-cpu keep            leave the frequency alone (the one Symbian chose at boot)
 *        e72-cpu default MODE    the mode for the desktop and for programs without their own
 *                                (/etc/e72-cpu.conf, MODE=keep|auto|low|mid|high; e72shell applies it)
 *        e72-cpu apply           apply the default mode (at boot)
 *
 * Shortcuts can ask for their own mode with X-E72-CPU=low|mid|high|auto (e72shell switches while the
 * program runs). The kernel rescales its delay loops; the modem runtime keeps its own clocks.
 * Changing the frequency while the modem runs is still being tested (docs/mobile.md). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYS "/sys/devices/system/cpu/cpu0/cpufreq/"
#define CONF "/etc/e72-cpu.conf"

static const char * const modes[] = {"keep", "auto", "low", "mid", "high"};
static const char * const khz[] = {NULL, NULL, "192000", "449800", "597300"};

static int rd(const char * name, char * buf, size_t n) {
	FILE * f = fopen(name, "r");
	if(!f) return -1;
	if(!fgets(buf, (int)n, f)) buf[0] = 0;
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static int wr(const char * name, const char * v) {
	FILE * f = fopen(name, "w");
	if(!f || fputs(v, f) < 0 || fclose(f)) {
		fprintf(stderr, "e72-cpu: %s: %s\n", name, strerror(errno));
		return -1;
	}
	return 0;
}

static int mode_index(const char * m) {
	for(int i = 0; i < 5; i++)
		if(!strcmp(m, modes[i])) return i;
	return -1;
}

static int apply(int m) {
	if(m == 0) return 0;   /* keep */
	if(m == 1) return wr(SYS "scaling_governor", "ondemand");
	if(wr(SYS "scaling_governor", "userspace")) return -1;
	return wr(SYS "scaling_setspeed", khz[m]);
}

static int conf_mode(void) {
	char l[64];
	FILE * f = fopen(CONF, "r");
	int m = 0;
	while(f && fgets(l, sizeof(l), f))
		if(!strncmp(l, "MODE=", 5)) { l[strcspn(l, "\n")] = 0; m = mode_index(l + 5); if(m < 0) m = 0; }
	if(f) fclose(f);
	return m;
}

int main(int argc, char ** argv) {
	char cur[32], gov[32], avail[128];
	if(rd(SYS "scaling_cur_freq", cur, sizeof(cur))) {
		fprintf(stderr, "e72-cpu: no CPU frequency driver (" SYS ")\n");
		return 1;
	}
	if(argc == 1) {
		rd(SYS "scaling_governor", gov, sizeof(gov));
		rd(SYS "scaling_available_frequencies", avail, sizeof(avail));
		printf("%ld MHz, governor %s, default mode %s (available kHz: %s)\n", atol(cur) / 1000, gov, modes[conf_mode()], avail);
		return 0;
	}
	if(!strcmp(argv[1], "apply")) return apply(conf_mode()) ? 1 : 0;
	if(!strcmp(argv[1], "default") && argc == 3) {
		int m = mode_index(argv[2]);
		if(m < 0) { fprintf(stderr, "e72-cpu: mode keep|auto|low|mid|high\n"); return 2; }
		FILE * f = fopen(CONF ".tmp", "w");
		if(!f || fprintf(f, "# e72-cpu / e72shell Settings: keep|auto|low|mid|high\nMODE=%s\n", modes[m]) < 0 || fclose(f) ||
		   rename(CONF ".tmp", CONF)) { perror("e72-cpu: " CONF); return 1; }
		return apply(m) ? 1 : 0;
	}
	int m = mode_index(argv[1]);
	if(m < 0 || argc > 2) {
		fprintf(stderr, "usage: e72-cpu [low|mid|high|auto|keep | default MODE | apply]\n");
		return 2;
	}
	if(apply(m)) return 1;
	if(!rd(SYS "scaling_cur_freq", cur, sizeof(cur))) printf("%ld MHz\n", atol(cur) / 1000);
	return 0;
}
