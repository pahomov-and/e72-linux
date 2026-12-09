/* SPDX-License-Identifier: MIT */
/* e72-hwstate: a snapshot of the peripheral set-up Linux finds (clocks, PLLs, pin functions, the voice
 * codec), one "block address value" line each, for a diff between two boots: Linux started early in
 * Symbian's boot (e72rec, ~16 s) against Linux started late (from the menu, Symbian fully up). Every
 * difference is a piece of set-up Symbian does that Linux has to take over.
 *
 * usage (root):  e72-hwstate [-c] > /card/linux/hwstate-<name>.txt
 *   -c  also the AIC3254 voice codec (I2C 1, 0x18): pages 0, 1, 8, 44 and the miniDSP pages 152-154.
 *       This writes its page register (and puts the old value back): only outside a call (checked:
 *       /run/e72-phoned.call must say "idle").
 * Only blocks that are always clocked and were read before without faults: the clock generator
 * (CGC 0x20032f00-0x200333ff), the PLLs (0x20032600-0x2003267f), the pin functions (0x20031800-0x200318ff). */
#include <errno.h>
#include <stdbool.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static const struct { const char * name; uint32_t start, len; } blocks[] = {
	{"pll", 0x20032600, 0x80},
	{"cgc", 0x20032f00, 0x500},
	{"pinmux", 0x20031800, 0x100},
};

static int dump_mmio(void) {
	int fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
	if(fd < 0) { perror("/dev/mem"); return 1; }
	for(size_t b = 0; b < sizeof(blocks) / sizeof(blocks[0]); b++) {
		uint32_t page = blocks[b].start & ~0xfffu, off = blocks[b].start - page;
		size_t len = (off + blocks[b].len + 0xfff) & ~0xfffu;
		volatile uint32_t * m = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, page);
		if(m == MAP_FAILED) { fprintf(stderr, "%s: mmap: %s\n", blocks[b].name, strerror(errno)); continue; }
		for(uint32_t a = 0; a < blocks[b].len; a += 4)
			printf("%s %08x %08x\n", blocks[b].name, blocks[b].start + a, m[(off + a) / 4]);
		munmap((void *)m, len);
	}
	close(fd);
	return 0;
}

static int i2c = -1;

static int rd(uint8_t reg) {
	uint8_t v;
	if(write(i2c, &reg, 1) != 1 || read(i2c, &v, 1) != 1) return -1;
	return v;
}

static int wr(uint8_t reg, uint8_t v) {
	uint8_t b[2] = {reg, v};
	return write(i2c, b, 2) == 2 ? 0 : -1;
}

static int dump_codec(void) {
	char st[16] = "";
	FILE * f = fopen("/run/e72-phoned.call", "r");
	if(f) { if(!fgets(st, sizeof(st), f)) st[0] = 0; fclose(f); }
	if(strncmp(st, "idle", 4)) { fprintf(stderr, "codec: not idle (\"%s\"): skipped\n", st); return 1; }
	i2c = open("/dev/i2c-1", O_RDWR | O_CLOEXEC);
	if(i2c < 0 || ioctl(i2c, I2C_SLAVE_FORCE, 0x18) < 0) { perror("/dev/i2c-1"); return 1; }
	int old = rd(0);
	if(old < 0) { fprintf(stderr, "codec: no answer\n"); close(i2c); return 1; }
	static const int pages[] = {0, 1, 8, 44, 152, 153, 154};
	for(size_t p = 0; p < sizeof(pages) / sizeof(pages[0]); p++) {
		if(wr(0, (uint8_t)pages[p])) break;
		for(int r = 1; r < 128; r++) printf("aic3254 p%03d.%02x %02x\n", pages[p], r, rd((uint8_t)r) & 0xff);
	}
	wr(0, (uint8_t)old);
	close(i2c);
	return 0;
}

int main(int argc, char ** argv) {
	bool codec = argc > 1 && !strcmp(argv[1], "-c");
	if(argc > 1 && !codec) { fprintf(stderr, "usage: e72-hwstate [-c]\n"); return 2; }
	int r = dump_mmio();
	if(codec) r |= dump_codec();
	return r;
}
