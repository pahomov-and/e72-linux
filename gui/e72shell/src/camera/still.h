/* SPDX-License-Identifier: MIT */
/* still.h: raw Bayer frame -> JPEG on the CPU (see still.c) */
#ifndef E72_CAM_STILL_H
#define E72_CAM_STILL_H
#include <stdint.h>
#include <stdio.h>

struct still {
	const uint8_t *raw;	/* SGRBG, 8 or 16 bits per sample */
	int w, h, stride, bits, black, white, quality;
	float wb_r, wb_b, sat;
	const uint8_t *app1;	/* optional APP1 payload (Exif) */
	const uint8_t *tone;	/* optional tone curve, 1024 entries (10-bit linear -> 8-bit); default sRGB */
	int app1_len;
};

void still_grey_world(const struct still *s, float *wb_r, float *wb_b);
int still_encode(const struct still *s, FILE *f);

#endif
