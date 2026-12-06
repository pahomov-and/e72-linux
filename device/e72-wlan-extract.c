// SPDX-License-Identifier: MIT
/* On-phone port of ext/nokia-e72-linux/tools/wlan/extract_fw_nvs.py:
 * cut the WL1251 firmware + this phone's NVS out of an e72dump RAM dump
 * (E:\e72ram.bin = /card/e72ram.bin under Linux) without moving 128 MB to the host.
 *
 * usage: e72-wlan-extract <e72ram.bin> <outdir>
 *   -> <outdir>/wl1251-fw.bin (200460 B, CRC32 0x38a5a30d), <outdir>/wl1251-nvs.bin (729+3 B)
 * Same algorithm as the python: chunk at VA 0x00600000 (56 pages), L1 entry index 6
 * (offset 0x18) of every 16 KB-aligned L1 table candidate -> L2 -> pages, check CRC.
 *
 * Freestanding (no libc, raw ARM EABI syscalls) -> a few KB, quick to push over the serial shell.
 * Build: arm-linux-gnueabi-gcc -static -nostdlib -ffreestanding -O2 -march=armv5te -marm \
 *          -o e72-wlan-extract e72-wlan-extract.c -lgcc
 * Output files are Nokia/TI property; NVS has the phone's WLAN MAC: keep private. */
typedef unsigned int u32; typedef unsigned char u8; typedef unsigned long ul;

#define BASE    0x10000000u
#define FW_OFF  0x42f8u
#define FW_LEN  200460u
#define FW_CRC  0x38a5a30du
#define NVS_OFF 0x584u
#define NVS_LEN 729u
#define PAGES   56u

static long sys(long n, long a, long b, long c, long d, long e, long f) {
	register long r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c,
		r3 __asm__("r3") = d, r4 __asm__("r4") = e, r5 __asm__("r5") = f, r7 __asm__("r7") = n;
	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r7) : "memory");
	return r0;
}
#define SYS_exit 1
#define SYS_write 4
#define SYS_open 5
#define SYS_close 6
#define SYS_lseek 19
#define SYS_mmap2 192

static void wr(int fd, const char *s) { int n = 0; while (s[n]) n++; sys(SYS_write, fd, (long)s, n, 0, 0, 0); }
static void hex(u32 v) { char b[11] = "0x"; for (int i = 0; i < 8; i++) b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15]; b[10] = 0; wr(1, b); }
static void dec(u32 v) { char b[12]; int i = 11; b[i] = 0; do b[--i] = '0' + v % 10; while (v /= 10); wr(1, b + i); }
static __attribute__((noreturn)) void die(const char *s, int rc) { wr(2, s); wr(2, "\n"); sys(SYS_exit, rc, 0, 0, 0, 0, 0); for (;;); }
void *memcpy(void *d, const void *s, ul n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, ul n) { u8 *a = d; while (n--) *a++ = (u8)c; return d; }

static const u8 *M; static u32 SIZE;
static u8 buf[PAGES * 0x1000];
static u32 crctab[256];

static u32 crc32(const u8 *p, u32 n) {
	u32 c = 0xffffffffu;
	while (n--) c = crctab[(c ^ *p++) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffffu;
}
static u32 rd32(u32 off) { const u8 *p = M + off; return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

static int chunk(u32 l2) {
	if (l2 < BASE || l2 - BASE + 4 * PAGES > SIZE) return 0;
	for (u32 j = 0; j < PAGES; j++) {
		u32 e = rd32(l2 - BASE + 4 * j);
		if (!(e & 2)) return 0;
		u32 pa = e & 0xfffff000u;
		if (pa < BASE || pa - BASE + 0x1000 > SIZE) return 0;
		memcpy(buf + j * 0x1000, M + (pa - BASE), 0x1000);
	}
	return 1;
}

static void put(const char *dir, const char *name, const u8 *p, u32 n, u32 pad) {
	char path[256]; int i = 0, k = 0;
	while (dir[k] && i < 200) path[i++] = dir[k++];
	path[i++] = '/'; k = 0;
	while (name[k]) path[i++] = name[k++];
	path[i] = 0;
	long fd = sys(SYS_open, (long)path, 01 | 0100 | 01000 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644, 0, 0, 0);
	if (fd < 0) die("cannot create output file", 1);
	static const u8 z[8];
	if (sys(SYS_write, fd, (long)p, n, 0, 0, 0) != (long)n) die("write failed", 1);
	if (pad && sys(SYS_write, fd, (long)z, pad, 0, 0, 0) != (long)pad) die("write failed", 1);
	sys(SYS_close, fd, 0, 0, 0, 0, 0);
	wr(1, "wrote "); wr(1, path); wr(1, " ("); dec(n + pad); wr(1, " bytes)\n");
}

static int main2(int argc, char **argv) {
	if (argc < 3) die("usage: e72-wlan-extract e72ram.bin outdir", 2);
	for (u32 i = 0; i < 256; i++) {
		u32 c = i;
		for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crctab[i] = c;
	}
	long fd = sys(SYS_open, (long)argv[1], 0, 0, 0, 0, 0);
	if (fd < 0) die("cannot open dump", 1);
	long sz = sys(SYS_lseek, fd, 0, 2 /* SEEK_END */, 0, 0, 0);
	if (sz <= 0) die("cannot size dump", 1);
	SIZE = (u32)sz;
	long m = sys(SYS_mmap2, 0, SIZE, 1 /* PROT_READ */, 2 /* MAP_PRIVATE */, fd, 0);
	if ((ul)m > 0xfffff000ul) die("mmap failed", 1);
	M = (const u8 *)m;
	wr(1, "dump "); dec(SIZE); wr(1, " bytes\n");

	u32 found = 0; int have = 0;
	for (u32 off = 0x18; off + 4 <= SIZE; off += 0x4000) {
		u32 d = rd32(off);
		if ((d & 3) != 1) continue;
		if (chunk(d & ~0x3ffu) && crc32(buf + FW_OFF, FW_LEN) == FW_CRC) { found = d & ~0x3ffu; have = 1; break; }
	}
	if (!have) die("firmware not found (different firmware version or layout?)", 3);
	chunk(found);
	wr(1, "L2 table at "); hex(found); wr(1, ", firmware CRC ok\n");
	put(argv[2], "wl1251-fw.bin", buf + FW_OFF, FW_LEN, 0);
	put(argv[2], "wl1251-nvs.bin", buf + NVS_OFF, NVS_LEN, 3);
	return 0;
}

/* entry: sp -> argc, argv[0..] */
__attribute__((naked, noreturn)) void _start(void) {
	__asm__ volatile("mov r0, sp\n bl cstart\n");
}
__attribute__((noreturn, used)) void cstart(long *sp) {
	int rc = main2((int)sp[0], (char **)(sp + 1));
	sys(SYS_exit, rc, 0, 0, 0, 0, 0);
	for (;;);
}
