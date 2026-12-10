/* SPDX-License-Identifier: MIT */
/* still.c: a raw Bayer frame (SGRBG) from the camera -> JPEG photo.
 * Row by row, five raw rows in memory: black level, white balance gains, Malvar-He-Cutler 5x5 demosaic,
 * saturation matrix (as the viewfinder's preview engine setting), sRGB gamma, full-range BT.601 YCbCr,
 * 4:2:0 JPEG (jpeg.c). The phone captures 8-bit raw (the ISP lane shifter keeps the top 8 of the 10
 * bits): half the memory of a 16-bit frame; 16-bit input is for host tests.
 *
 * still_grey_world() gives white balance gains from the frame itself when the viewfinder's are not wanted. */
#include "jpeg.h"
#include "still.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


/* the raw row y (mirrored at the edges, keeping the Bayer phase) as balanced values 0..sat:
 * (raw - black) x gain, clipped at the sensor's saturation so clipped highlights stay white */
static void balance_row(const struct still *s, int y, int16_t *out, const int32_t gq[2][2], int32_t top)
{
	if(y < 0)
		y = -y;
	if(y >= s->h)
		y = 2 * (s->h - 1) - y;
	const uint8_t *r8 = s->raw + (size_t)y * s->stride;
	const uint16_t *r16 = (const uint16_t *)r8;
	const int32_t *g = gq[y & 1];
	for(int x = 0; x < s->w; x++) {
		int32_t v = (s->bits == 8 ? r8[x] : r16[x]) - s->black;
		v = v < 0 ? 0 : (v * g[x & 1]) >> 8;
		out[x + 2] = (int16_t)(v > top ? top : v);
	}
	out[0] = out[4];	/* mirror two columns on each side */
	out[1] = out[3];
	out[s->w + 2] = out[s->w];
	out[s->w + 3] = out[s->w - 1];
}

/* grey-world white balance from the raw frame itself (every 4th 2x2 cell, no clipped or dark cells):
 * gains that make the mean R and B equal to the mean G */
void still_grey_world(const struct still *s, float *wb_r, float *wb_b)
{
	double sr = 0, sg = 0, sb = 0;
	int lim = s->white - (s->white - s->black) / 16;
	for(int y = 0; y + 1 < s->h; y += 8)
		for(int x = 0; x + 1 < s->w; x += 8) {
			const uint8_t *r0 = s->raw + (size_t)y * s->stride, *r1 = r0 + s->stride;
			int gr, r, b, gb;
			if(s->bits == 8) {
				gr = r0[x], r = r0[x + 1], b = r1[x], gb = r1[x + 1];
			} else {
				gr = ((const uint16_t *)r0)[x], r = ((const uint16_t *)r0)[x + 1];
				b = ((const uint16_t *)r1)[x], gb = ((const uint16_t *)r1)[x + 1];
			}
			if(gr >= lim || r >= lim || b >= lim || gb >= lim)
				continue;
			sr += r - s->black, sg += (gr + gb) / 2.0 - s->black, sb += b - s->black;
		}
	*wb_r = sr > 0 ? (float)(sg / sr) : 1;
	*wb_b = sb > 0 ? (float)(sg / sb) : 1;
	*wb_r = *wb_r < 0.5f ? 0.5f : *wb_r > 8 ? 8 : *wb_r;
	*wb_b = *wb_b < 0.5f ? 0.5f : *wb_b > 8 ? 8 : *wb_b;
}


/* linear r, g, b (0..top) -> saturation matrix (1/4096, result x4) -> sRGB gamma table -> full-range
 * BT.601 Y and the chroma before subsampling (1/65536) */
static inline void pixel(int32_t r, int32_t g, int32_t b, const int32_t m[3][3], int32_t top, const uint8_t *gam,
			 int ng, uint8_t *y, int16_t *cb, int16_t *cr)
{
	r = r < 0 ? 0 : r > top ? top : r;
	g = g < 0 ? 0 : g > top ? top : g;
	b = b < 0 ? 0 : b > top ? top : b;
	int32_t R = (m[0][0] * r + m[0][1] * g + m[0][2] * b) >> 10;
	int32_t G = (m[1][0] * r + m[1][1] * g + m[1][2] * b) >> 10;
	int32_t B = (m[2][0] * r + m[2][1] * g + m[2][2] * b) >> 10;
	R = gam[R < 0 ? 0 : R >= ng ? ng - 1 : R];
	G = gam[G < 0 ? 0 : G >= ng ? ng - 1 : G];
	B = gam[B < 0 ? 0 : B >= ng ? ng - 1 : B];
	*y = (uint8_t)((19595 * R + 38470 * G + 7471 * B + 32768) >> 16);
	*cb = (int16_t)((-11059 * R - 21709 * G + 32768 * B + 32768) >> 16);
	*cr = (int16_t)((32768 * R - 27439 * G - 5329 * B + 32768) >> 16);
}

int still_encode(const struct still *s, FILE *f)
{
	/* gains in 1/256: GRBG = row 0: Gr R, row 1: B Gb */
	int32_t gq[2][2] = {{256, (int32_t)lroundf(s->wb_r * 256)}, {(int32_t)lroundf(s->wb_b * 256), 256}};
	int32_t top = s->white - s->black;
	/* saturation matrix around the BT.601 luma, rows sum to 1, in 1/4096 */
	static const float l[3] = {0.299f, 0.587f, 0.114f};
	int32_t m[3][3];
	for(int i = 0; i < 3; i++)
		for(int k = 0; k < 3; k++)
			m[i][k] = (int32_t)lroundf(((i == k ? s->sat : 0) - (s->sat - 1) * l[k]) * 4096);
	/* sRGB gamma: linear 0..top -> 0..255, a table with 4 steps per input unit */
	int ng = 4 * top + 1;
	uint8_t *gam = malloc((size_t)ng);
	int16_t *rows[5], *buf = malloc(sizeof(int16_t) * (size_t)(s->w + 4) * 5);
	uint8_t *yr = malloc((size_t)s->w), *cbr = malloc((size_t)(s->w + 1) / 2), *crr = malloc((size_t)(s->w + 1) / 2);
	int16_t *cbf = malloc(sizeof(int16_t) * (size_t)s->w), *crf = malloc(sizeof(int16_t) * (size_t)s->w);
	if(!gam || !buf || !yr || !cbr || !crr || !cbf || !crf)
		return -1;
	for(int i = 0; i < ng; i++) {
		if(s->tone) {	/* the camera's tone curve, indexed by the 10-bit linear value */
			gam[i] = s->tone[(int)((long)i * 1023 / (ng - 1))];
			continue;
		}
		double v = (double)i / (ng - 1);
		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		gam[i] = (uint8_t)lround(v * 255);
	}
	struct jpg j;
	if(jpg_begin(&j, f, s->w, s->h, s->quality, JPG_420, s->app1, s->app1_len) < 0)
		return -1;
	for(int i = 0; i < 5; i++) {
		rows[i] = buf + i * (s->w + 4);
		balance_row(s, i - 2, rows[i], gq, top);
	}
	for(int y = 0; y < s->h; y++) {
		/* rows a..e = y-2..y+2. Malvar-He-Cutler 5x5 kernels (weights x2, / 16), two pixels at a time so
		 * the Bayer phase is fixed and the window is read once: 18 loads per pair */
		const int16_t *a = rows[0] + 2, *b = rows[1] + 2, *c = rows[2] + 2, *d = rows[3] + 2, *e = rows[4] + 2;
		for(int x = 0; x + 1 < s->w; x += 2) {
			int32_t cm2 = c[x - 2], cm1 = c[x - 1], c0 = c[x], c1 = c[x + 1], c2 = c[x + 2], c3 = c[x + 3];
			int32_t bm1 = b[x - 1], b0 = b[x], b1 = b[x + 1], b2 = b[x + 2];
			int32_t dm1 = d[x - 1], d0 = d[x], d1 = d[x + 1], d2 = d[x + 2];
			int32_t a0 = a[x], a1 = a[x + 1], e0 = e[x], e1 = e[x + 1];
			int32_t diag0 = bm1 + b1 + dm1 + d1, diag1 = b0 + b2 + d0 + d2;	/* around x, x + 1 */
			int32_t r0, g0, bl0, r1, g1, bl1;
			if(!(y & 1)) {	/* Gr R: R left/right of Gr, B above/below */
				g0 = c0;
				r0 = (10 * c0 + 8 * (cm1 + c1) - 2 * (cm2 + c2) - 2 * diag0 + a0 + e0) >> 4;
				bl0 = (10 * c0 + 8 * (b0 + d0) - 2 * (a0 + e0) - 2 * diag0 + cm2 + c2) >> 4;
				r1 = c1;
				g1 = (8 * c1 + 4 * (b1 + d1 + c0 + c2) - 2 * (a1 + e1 + cm1 + c3)) >> 4;
				bl1 = (12 * c1 + 4 * diag1 - 3 * (a1 + e1 + cm1 + c3)) >> 4;
			} else {	/* B Gb: B left/right of Gb, R above/below */
				bl0 = c0;
				g0 = (8 * c0 + 4 * (b0 + d0 + cm1 + c1) - 2 * (a0 + e0 + cm2 + c2)) >> 4;
				r0 = (12 * c0 + 4 * diag0 - 3 * (a0 + e0 + cm2 + c2)) >> 4;
				g1 = c1;
				bl1 = (10 * c1 + 8 * (c0 + c2) - 2 * (cm1 + c3) - 2 * diag1 + a1 + e1) >> 4;
				r1 = (10 * c1 + 8 * (b1 + d1) - 2 * (a1 + e1) - 2 * diag1 + cm1 + c3) >> 4;
			}
			pixel(r0, g0, bl0, m, top, gam, ng, yr + x, cbf + x, crf + x);
			pixel(r1, g1, bl1, m, top, gam, ng, yr + x + 1, cbf + x + 1, crf + x + 1);
		}
		if(s->w & 1) {	/* an odd width: the last column as its left neighbour */
			yr[s->w - 1] = yr[s->w - 2];
			cbf[s->w - 1] = cbf[s->w - 2];
			crf[s->w - 1] = crf[s->w - 2];
		}
		for(int x = 0; x < s->w; x += 2) {	/* chroma: average horizontal pairs */
			int x1 = x + 1 < s->w ? x + 1 : x;
			int cb = 128 + ((cbf[x] + cbf[x1] + 1) >> 1), cr = 128 + ((crf[x] + crf[x1] + 1) >> 1);
			cbr[x / 2] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
			crr[x / 2] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
		}
		jpg_row(&j, yr, cbr, crr);
		/* slide the window down one row */
		int16_t *t = rows[0];
		memmove(rows, rows + 1, 4 * sizeof(rows[0]));
		rows[4] = t;
		balance_row(s, y + 3, rows[4], gq, top);
	}
	int rc = jpg_end(&j);
	free(gam);
	free(buf);
	free(yr);
	free(cbr);
	free(crr);
	free(cbf);
	free(crf);
	return rc;
}
