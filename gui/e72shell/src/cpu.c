/* SPDX-License-Identifier: MIT */
/* CPU frequency: the desktop's mode (Settings, /etc/e72-cpu.conf, the same file as the e72-cpu utility)
 * and the per-program one (X-E72-CPU in a shortcut), through the kernel's cpufreq sysfs (driver
 * rapuyama-cpufreq: 192 / 450 / 597 MHz). Without the driver everything here does nothing.
 *   keep  leave the frequency alone: a program's mode ends with the governor and frequency that were
 *         there just before it (another tool, e72-cpu, may have set them after e72shell started)
 *   auto  the ondemand governor
 *   low / mid / high  192 / 450 / 597 MHz with the userspace governor
 * A program's mode holds while it runs (full screen) or while its terminal tab is shown; then the
 * desktop's mode comes back. */
#include "shell.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYS "/sys/devices/system/cpu/cpu0/cpufreq/"
#define CONF "/etc/e72-cpu.conf"

static const char * const names[] = {"keep", "auto", "low", "mid", "high"};
static const char * const khz[] = {NULL, NULL, "192000", "449800", "597300"};
static int desktop = CPU_KEEP, active = -2;
static char boot_gov[32], boot_khz[16];   /* what "keep" goes back to */
static bool present;

static bool rd(const char * name, char * buf, size_t n) {
	FILE * f = fopen(name, "r");
	if(!f) return false;
	if(!fgets(buf, (int)n, f)) buf[0] = 0;
	fclose(f);
	buf[strcspn(buf, "\n")] = 0;
	return true;
}

static void wr(const char * name, const char * v) {
	FILE * f = fopen(name, "w");
	if(f) { fputs(v, f); fclose(f); }
}

int cpu_mode_parse(const char * s) {
	for(int i = 0; i < CPU_NMODES; i++)
		if(!strcmp(s, names[i])) return i;
	return -1;
}

const char * cpu_mode_name(int m) { return m >= 0 && m < CPU_NMODES ? names[m] : "?"; }

static void apply(int m) {
	if(!present) return;
	if(m == CPU_KEEP) {   /* back to what we found */
		if(boot_gov[0]) wr(SYS "scaling_governor", boot_gov);
		if(!strcmp(boot_gov, "userspace") && boot_khz[0]) wr(SYS "scaling_setspeed", boot_khz);
	} else if(m == CPU_AUTO) {
		wr(SYS "scaling_governor", "ondemand");
	} else {
		wr(SYS "scaling_governor", "userspace");
		wr(SYS "scaling_setspeed", khz[m]);
	}
}

void cpu_set_active(int m) {
	if(m < 0) m = desktop;
	if(m == active) return;
	/* leaving "keep" for a program's mode: what is there now is what "keep" goes back to */
	if(active == CPU_KEEP && present) {
		char g[32], k[16];
		if(rd(SYS "scaling_governor", g, sizeof(g)) && rd(SYS "scaling_cur_freq", k, sizeof(k))) {
			snprintf(boot_gov, sizeof(boot_gov), "%s", g);
			snprintf(boot_khz, sizeof(boot_khz), "%s", k);
		}
	}
	active = m;
	apply(m);
}

void cpu_init(void) {
	char l[64];
	present = rd(SYS "scaling_governor", boot_gov, sizeof(boot_gov)) && rd(SYS "scaling_cur_freq", boot_khz, sizeof(boot_khz));
	FILE * f = fopen(CONF, "r");
	while(f && fgets(l, sizeof(l), f))
		if(!strncmp(l, "MODE=", 5)) { l[strcspn(l, "\n")] = 0; int m = cpu_mode_parse(l + 5); if(m >= 0) desktop = m; }
	if(f) fclose(f);
	cpu_set_active(-1);
}

bool cpu_present(void) { return present; }
int cpu_default(void) { return desktop; }

void cpu_set_default(int m) {
	desktop = m;
	FILE * f = fopen(CONF ".tmp", "w");
	if(f) {
		fprintf(f, "# e72-cpu / e72shell Settings: keep|auto|low|mid|high\nMODE=%s\n", names[m]);
		if(!fclose(f)) rename(CONF ".tmp", CONF);
	}
	active = -2;
	cpu_set_active(-1);
}

int cpu_mhz(void) {
	char b[16];
	return rd(SYS "scaling_cur_freq", b, sizeof(b)) ? (int)(strtol(b, NULL, 10) / 1000) : 0;
}
