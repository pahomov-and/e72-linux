/* SPDX-License-Identifier: MIT */
/* jpeg.c: baseline JPEG encoder, see jpeg.h. Tables from ITU-T T.81 Annex K. */
#include "jpeg.h"
#include <stdlib.h>
#include <string.h>

static const uint8_t zigzag[64] = {	/* zigzag position -> natural (row-major) index */
	0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

static const uint8_t qbase[2][64] = {	/* natural order: luminance, chrominance (K.1, K.2) */
	{16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
	 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
	 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
	 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
	{17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
	 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
	 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99},
};

/* Huffman tables (K.3): code counts per length 1..16, then the symbols */
static const uint8_t dc_bits[2][16] = {
	{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
	{0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
};
static const uint8_t dc_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t ac_bits[2][16] = {
	{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
	{0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
};
static const uint8_t ac_vals[2][162] = {
	{0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
	 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
	 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
	 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
	 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
	 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
	 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
	 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
	 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
	 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
	 0xf9, 0xfa},
	{0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
	 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
	 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
	 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
	 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
	 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
	 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
	 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
	 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
	 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
	 0xf9, 0xfa},
};

/* code and length per symbol: [table][symbol]; tables 0/1 = DC lum/chrom, 2/3 = AC lum/chrom */
static uint16_t hcode[4][256];
static uint8_t hsize[4][256];

static void build_codes(int t, const uint8_t bits[16], const uint8_t *vals)
{
	int k = 0, code = 0;
	for(int len = 1; len <= 16; len++) {
		for(int i = 0; i < bits[len - 1]; i++, k++, code++) {
			hcode[t][vals[k]] = (uint16_t)code;
			hsize[t][vals[k]] = (uint8_t)len;
		}
		code <<= 1;
	}
}

/* ---------- output ---------- */

static void flush_out(struct jpg *j)
{
	if(j->nout && fwrite(j->out, 1, (size_t)j->nout, j->f) != (size_t)j->nout)
		j->err = 1;
	j->nout = 0;
}

static inline void put_byte(struct jpg *j, uint8_t b)
{
	if(j->nout == (int)sizeof(j->out))
		flush_out(j);
	j->out[j->nout++] = b;
}

static void put_u16(struct jpg *j, int v)
{
	put_byte(j, (uint8_t)(v >> 8));
	put_byte(j, (uint8_t)v);
}

/* entropy-coded bits, MSB first, 0xff followed by a stuffed 0x00 */
static inline void put_bits(struct jpg *j, uint32_t code, int n)
{
	j->bits = j->bits << n | (code & ((1u << n) - 1));
	j->nbits += n;
	while(j->nbits >= 8) {
		uint8_t b = (uint8_t)(j->bits >> (j->nbits - 8));
		put_byte(j, b);
		if(b == 0xff)
			put_byte(j, 0);
		j->nbits -= 8;
	}
}

/* ---------- DCT and blocks ---------- */

/* AAN forward DCT in integers, as libjpeg's jfdctfst.c ("ifast", 8-bit constants): no float on the
 * ARM11, whose VFP is slow at int<->float moves. Output scaled by 8 * s[u] * s[v], folded into the
 * quantiser reciprocals. Inputs -128..127, outputs within +-2^14. */
#define FIX_0_382683433 98
#define FIX_0_541196100 139
#define FIX_0_707106781 181
#define FIX_1_306562965 334
#define MUL8(v, c) (((v) * (c)) >> 8)

/* one 1-D 8-point AAN pass on p0..p7 into out[0], out[k], ..., out[7k] */
#define AAN_PASS(p0, p1, p2, p3, p4, p5, p6, p7, out, k) do { \
	int32_t t0 = p0 + p7, t7 = p0 - p7, t1 = p1 + p6, t6 = p1 - p6; \
	int32_t t2 = p2 + p5, t5 = p2 - p5, t3 = p3 + p4, t4 = p3 - p4; \
	int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2; \
	(out)[0] = t10 + t11; \
	(out)[4 * (k)] = t10 - t11; \
	int32_t z1 = MUL8(t12 + t13, FIX_0_707106781); \
	(out)[2 * (k)] = t13 + z1; \
	(out)[6 * (k)] = t13 - z1; \
	t10 = t4 + t5; \
	t11 = t5 + t6; \
	t12 = t6 + t7; \
	int32_t z5 = MUL8(t10 - t12, FIX_0_382683433); \
	int32_t z2 = MUL8(t10, FIX_0_541196100) + z5; \
	int32_t z4 = MUL8(t12, FIX_1_306562965) + z5; \
	int32_t z3 = MUL8(t11, FIX_0_707106781); \
	int32_t z11 = t7 + z3, z13 = t7 - z3; \
	(out)[5 * (k)] = z13 + z2; \
	(out)[3 * (k)] = z13 - z2; \
	(out)[k] = z11 + z4; \
	(out)[7 * (k)] = z11 - z4; \
} while(0)

/* 8x8 samples (stride bytes apart) -> AAN DCT in d. The level shift (-128) only changes the DC term of
 * each row (8 x 128), so the samples go in as they are. */
static void fdct_u8(const uint8_t *s, int stride, int32_t *d)
{
	for(int i = 0; i < 8; i++, s += stride) {
		int32_t *o = d + 8 * i;
		AAN_PASS((int32_t)s[0], (int32_t)s[1], (int32_t)s[2], (int32_t)s[3], (int32_t)s[4], (int32_t)s[5],
			 (int32_t)s[6], (int32_t)s[7], o, 1);
		o[0] -= 8 * 128;
	}
	for(int i = 0; i < 8; i++) {
		int32_t *o = d + i;
		AAN_PASS(o[0], o[8], o[16], o[24], o[32], o[40], o[48], o[56], o, 8);
	}
}

static inline int nbits_of(int v)
{
	if(v < 0)
		v = -v;
	return v ? 32 - __builtin_clz((unsigned)v) : 0;
}

/* one 8x8 block of samples (stride bytes apart); c = component (0 Y, 1 Cb, 2 Cr) */
static void block(struct jpg *j, const uint8_t *src, int stride, int c)
{
	int t = c ? 1 : 0, q[64];
	int32_t d[64];
	const int32_t *rq = j->rq[t];
	fdct_u8(src, stride, d);
	for(int i = 0; i < 64; i++) {	/* x reciprocal / 2^16, rounded half away from zero, no branches */
		int32_t v = d[zigzag[i]], sg = v >> 31;
		int32_t a = (int32_t)(((uint32_t)((v ^ sg) - sg) * (uint32_t)rq[zigzag[i]] + 32768) >> 16);
		q[i] = (a ^ sg) - sg;
	}
	int diff = q[0] - j->dc[c], n = nbits_of(diff);
	j->dc[c] = q[0];
	put_bits(j, hcode[t][n], hsize[t][n]);
	if(n)
		put_bits(j, (uint32_t)(diff < 0 ? diff - 1 : diff), n);
	int last = 63;
	while(last > 0 && !q[last])
		last--;
	for(int i = 1, run = 0; i <= last; i++) {
		if(!q[i]) {
			run++;
			continue;
		}
		while(run >= 16) {
			put_bits(j, hcode[2 + t][0xf0], hsize[2 + t][0xf0]);
			run -= 16;
		}
		n = nbits_of(q[i]);
		int s = run << 4 | n;
		put_bits(j, hcode[2 + t][s], hsize[2 + t][s]);
		put_bits(j, (uint32_t)(q[i] < 0 ? q[i] - 1 : q[i]), n);
		run = 0;
	}
	if(last < 63)
		put_bits(j, hcode[2 + t][0], hsize[2 + t][0]);
}

/* the buffered MCU row; chroma rows of 4:2:0 are averaged in pairs first */
static void encode_strip(struct jpg *j)
{
	uint8_t avg[64];
	int cpw = j->pw / 2;
	for(int x = 0; x < j->pw; x += 16) {
		block(j, j->ys + x, j->pw, 0);
		block(j, j->ys + x + 8, j->pw, 0);
		if(j->samp == JPG_420) {
			block(j, j->ys + 8 * j->pw + x, j->pw, 0);
			block(j, j->ys + 8 * j->pw + x + 8, j->pw, 0);
		}
		for(int c = 1; c <= 2; c++) {
			const uint8_t *s = (c == 1 ? j->cbs : j->crs) + x / 2;
			if(j->samp == JPG_420) {
				for(int r = 0; r < 8; r++)
					for(int k = 0; k < 8; k++)
						avg[r * 8 + k] = (uint8_t)((s[2 * r * cpw + k] + s[(2 * r + 1) * cpw + k] + 1) >> 1);
				block(j, avg, 8, c);
			} else {
				block(j, s, cpw, c);
			}
		}
	}
	j->rows = 0;
}

/* ---------- API ---------- */

int jpg_begin(struct jpg *j, FILE *f, int w, int h, int quality, enum jpg_sampling s,
	      const uint8_t *app1, int app1_len)
{
	static int built;
	static const double aan[8] = {1.0, 1.387039845, 1.306562965, 1.175875602,
				      1.0, 0.785694958, 0.541196100, 0.275899379};
	if(!built) {
		build_codes(0, dc_bits[0], dc_vals);
		build_codes(1, dc_bits[1], dc_vals);
		build_codes(2, ac_bits[0], ac_vals[0]);
		build_codes(3, ac_bits[1], ac_vals[1]);
		built = 1;
	}
	memset(j, 0, sizeof(*j));
	j->f = f;
	j->w = w;
	j->h = h;
	j->samp = s;
	j->mcu_h = s == JPG_420 ? 16 : 8;
	j->pw = (w + 15) & ~15;
	j->cw = (w + 1) / 2;
	j->ys = malloc((size_t)j->pw * j->mcu_h);
	j->cbs = malloc((size_t)j->pw / 2 * j->mcu_h);
	j->crs = malloc((size_t)j->pw / 2 * j->mcu_h);
	if(!j->ys || !j->cbs || !j->crs)
		return -1;
	quality = quality < 1 ? 1 : quality > 100 ? 100 : quality;
	int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
	uint8_t qt[2][64];
	for(int t = 0; t < 2; t++)
		for(int i = 0; i < 64; i++) {
			int v = (qbase[t][i] * scale + 50) / 100;
			qt[t][i] = (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
			j->rq[t][i] = (int32_t)(65536.0 / (qt[t][i] * aan[i >> 3] * aan[i & 7] * 8.0) + 0.5);
		}

	put_u16(j, 0xffd8);				/* SOI */
	static const uint8_t jfif[] = {'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
	put_u16(j, 0xffe0);
	put_u16(j, 2 + (int)sizeof(jfif));
	for(size_t i = 0; i < sizeof(jfif); i++)
		put_byte(j, jfif[i]);
	if(app1 && app1_len > 0 && app1_len <= 65533) {
		put_u16(j, 0xffe1);
		put_u16(j, 2 + app1_len);
		for(int i = 0; i < app1_len; i++)
			put_byte(j, app1[i]);
	}
	put_u16(j, 0xffdb);				/* DQT: both tables, zigzag order */
	put_u16(j, 2 + 2 * 65);
	for(int t = 0; t < 2; t++) {
		put_byte(j, (uint8_t)t);
		for(int i = 0; i < 64; i++)
			put_byte(j, qt[t][zigzag[i]]);
	}
	put_u16(j, 0xffc0);				/* SOF0 */
	put_u16(j, 17);
	put_byte(j, 8);
	put_u16(j, h);
	put_u16(j, w);
	put_byte(j, 3);
	put_byte(j, 1);
	put_byte(j, s == JPG_420 ? 0x22 : 0x21);
	put_byte(j, 0);
	put_byte(j, 2);
	put_byte(j, 0x11);
	put_byte(j, 1);
	put_byte(j, 3);
	put_byte(j, 0x11);
	put_byte(j, 1);
	put_u16(j, 0xffc4);				/* DHT */
	put_u16(j, 2 + 2 * (17 + 12) + 2 * (17 + 162));
	for(int t = 0; t < 2; t++) {
		put_byte(j, (uint8_t)t);		/* DC table t */
		for(int i = 0; i < 16; i++)
			put_byte(j, dc_bits[t][i]);
		for(int i = 0; i < 12; i++)
			put_byte(j, dc_vals[i]);
		put_byte(j, (uint8_t)(0x10 | t));	/* AC table t */
		for(int i = 0; i < 16; i++)
			put_byte(j, ac_bits[t][i]);
		for(int i = 0; i < 162; i++)
			put_byte(j, ac_vals[t][i]);
	}
	put_u16(j, 0xffda);				/* SOS */
	put_u16(j, 12);
	put_byte(j, 3);
	put_byte(j, 1);
	put_byte(j, 0x00);
	put_byte(j, 2);
	put_byte(j, 0x11);
	put_byte(j, 3);
	put_byte(j, 0x11);
	put_byte(j, 0);
	put_byte(j, 63);
	put_byte(j, 0);
	return j->err ? -1 : 0;
}

void jpg_row(struct jpg *j, const uint8_t *y, const uint8_t *cb, const uint8_t *cr)
{
	if(j->done_rows >= j->h)
		return;
	uint8_t *dy = j->ys + j->rows * j->pw, *dcb = j->cbs + j->rows * (j->pw / 2),
		*dcr = j->crs + j->rows * (j->pw / 2);
	memcpy(dy, y, (size_t)j->w);
	for(int x = j->w; x < j->pw; x++)	/* pad: repeat the last column */
		dy[x] = y[j->w - 1];
	memcpy(dcb, cb, (size_t)j->cw);
	memcpy(dcr, cr, (size_t)j->cw);
	for(int x = j->cw; x < j->pw / 2; x++) {
		dcb[x] = cb[j->cw - 1];
		dcr[x] = cr[j->cw - 1];
	}
	j->done_rows++;
	if(++j->rows == j->mcu_h)
		encode_strip(j);
}

int jpg_end(struct jpg *j)
{
	if(j->rows) {	/* pad the last MCU row by repeating its last line */
		int last = j->rows - 1;
		while(j->rows < j->mcu_h) {
			memcpy(j->ys + j->rows * j->pw, j->ys + last * j->pw, (size_t)j->pw);
			memcpy(j->cbs + j->rows * (j->pw / 2), j->cbs + last * (j->pw / 2), (size_t)j->pw / 2);
			memcpy(j->crs + j->rows * (j->pw / 2), j->crs + last * (j->pw / 2), (size_t)j->pw / 2);
			j->rows++;
		}
		encode_strip(j);
	}
	if(j->nbits)	/* fill the last byte with ones */
		put_bits(j, 0x7f, 8 - j->nbits);
	put_u16(j, 0xffd9);				/* EOI */
	flush_out(j);
	free(j->ys);
	free(j->cbs);
	free(j->crs);
	j->ys = j->cbs = j->crs = NULL;
	return j->err ? -1 : 0;
}
