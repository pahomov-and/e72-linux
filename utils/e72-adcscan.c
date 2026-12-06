/* SPDX-License-Identifier: MIT */
/* e72-adcscan: read every Gazoo PMIC ADC channel (0..18) through /dev/rapuyama-sim (ISI_SIM_ADC,
 * e72-kernel drivers/misc/rapuyama_sim.c). Read only. The device has one opener: the modem
 * runtime e72rt holds it while it runs, so this works with the modem stopped.
 *   e72-adcscan [rounds [interval_ms]]   default 1 round
 * Known channels (rapuyama-battery.c): 2 battery NTC, 8 battery voltage, 9 charger voltage. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/ioctl.h>

struct isi_sim_adc { uint32_t channel, value; };
#define ISI_SIM_ADC _IOWR('S', 3, struct isi_sim_adc)
#define NCH 19

int main(int argc, char ** argv) {
	int rounds = argc > 1 ? atoi(argv[1]) : 1, ms = argc > 2 ? atoi(argv[2]) : 1000;
	int fd = open("/dev/rapuyama-sim", O_RDWR | O_NONBLOCK);
	if(fd < 0) { perror("/dev/rapuyama-sim (modem runtime running?)"); return 1; }
	printf("ch:");
	for(int c = 0; c < NCH; c++) printf(" %4d", c);
	printf("\n");
	for(int r = 0; r < rounds; r++) {
		printf("   ");
		for(int c = 0; c < NCH; c++) {
			struct isi_sim_adc a = {(uint32_t)c, 0};
			if(ioctl(fd, ISI_SIM_ADC, &a)) printf("  err");
			else printf(" %4u", a.value);
		}
		printf("\n");
		fflush(stdout);
		if(r + 1 < rounds) {
			struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
			nanosleep(&ts, NULL);
		}
	}
	close(fd);
	return 0;
}
