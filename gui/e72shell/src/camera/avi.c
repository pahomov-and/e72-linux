/* SPDX-License-Identifier: MIT */
/* avi.c: Motion-JPEG AVI writer, see avi.h. Layout:
 *   RIFF 'AVI ' { LIST 'hdrl' { avih, LIST 'strl' { strh 'vids' 'MJPG', strf BITMAPINFOHEADER } },
 *                 LIST 'movi' { '00dc' JPEG ... }, idx1 } */
#include "avi.h"
#include <stdlib.h>
#include <string.h>

#define AVI_LIMIT 0x3f000000u	/* stay well under 1 GB: players differ on AVI 1.0 files above it */

static void u32(struct avi *a, uint32_t v)
{
	uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
	if(fwrite(b, 1, 4, a->f) != 4)
		a->err = 1;
}

static void u16(struct avi *a, uint16_t v)
{
	uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
	if(fwrite(b, 1, 2, a->f) != 2)
		a->err = 1;
}

static void cc(struct avi *a, const char *s) { u32(a, (uint32_t)s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)s[3] << 24); }

static void patch(struct avi *a, long at, uint32_t v)
{
	long here = ftell(a->f);
	if(fseek(a->f, at, SEEK_SET) == 0) {
		u32(a, v);
		fseek(a->f, here, SEEK_SET);
	} else {
		a->err = 1;
	}
}

int avi_begin(struct avi *a, FILE *f, int w, int h)
{
	memset(a, 0, sizeof(*a));
	a->f = f;
	a->w = w;
	a->h = h;
	cc(a, "RIFF");
	a->riff_len_at = ftell(f);
	u32(a, 0);
	cc(a, "AVI ");
	cc(a, "LIST");
	u32(a, 4 + 8 + 56 + 12 + 8 + 56 + 8 + 40);	/* hdrl: 'hdrl' avih strl{strh strf} */
	cc(a, "hdrl");
	cc(a, "avih");				/* MainAVIHeader */
	u32(a, 56);
	a->avih_at = ftell(f);
	u32(a, 100000);				/* microseconds per frame, fixed at the end */
	u32(a, 0);				/* max bytes per second */
	u32(a, 0);				/* padding granularity */
	u32(a, 0x10);				/* flags: AVIF_HASINDEX */
	u32(a, 0);				/* total frames, at the end */
	u32(a, 0);				/* initial frames */
	u32(a, 1);				/* streams */
	u32(a, 0);				/* suggested buffer size, at the end */
	u32(a, (uint32_t)w);
	u32(a, (uint32_t)h);
	for(int i = 0; i < 4; i++)
		u32(a, 0);
	cc(a, "LIST");
	u32(a, 4 + 8 + 56 + 8 + 40);
	cc(a, "strl");
	cc(a, "strh");				/* AVIStreamHeader */
	u32(a, 56);
	cc(a, "vids");
	cc(a, "MJPG");
	u32(a, 0);				/* flags */
	u16(a, 0);				/* priority */
	u16(a, 0);				/* language */
	u32(a, 0);				/* initial frames */
	a->strh_at = ftell(f);
	u32(a, 1000);				/* scale, rate: frames per second = rate / scale, at the end */
	u32(a, 10000);
	u32(a, 0);				/* start */
	u32(a, 0);				/* length in frames, at the end */
	u32(a, 0);				/* suggested buffer size, at the end */
	u32(a, 0xffffffff);			/* quality: default */
	u32(a, 0);				/* sample size: variable */
	u16(a, 0);				/* frame rectangle */
	u16(a, 0);
	u16(a, (uint16_t)w);
	u16(a, (uint16_t)h);
	cc(a, "strf");				/* BITMAPINFOHEADER */
	u32(a, 40);
	u32(a, 40);
	u32(a, (uint32_t)w);
	u32(a, (uint32_t)h);
	u16(a, 1);				/* planes */
	u16(a, 24);				/* bits per pixel after decoding */
	cc(a, "MJPG");
	u32(a, (uint32_t)(w * h * 3));
	for(int i = 0; i < 4; i++)
		u32(a, 0);
	cc(a, "LIST");
	a->movi_len_at = ftell(f);
	u32(a, 0);
	a->movi_start = ftell(f);
	cc(a, "movi");
	return a->err ? -1 : 0;
}

FILE *avi_frame_begin(struct avi *a)
{
	if(a->frames >= a->idx_cap) {
		uint32_t cap = a->idx_cap ? a->idx_cap * 2 : 1024;
		uint32_t *n = realloc(a->idx, sizeof(uint32_t) * 2 * cap);
		if(!n) {
			a->err = 1;
			return NULL;
		}
		a->idx = n;
		a->idx_cap = cap;
	}
	a->frame_at = ftell(a->f);
	cc(a, "00dc");
	u32(a, 0);
	return a->f;
}

int avi_frame_end(struct avi *a, uint64_t t_us)
{
	long end = ftell(a->f);
	uint32_t len = (uint32_t)(end - a->frame_at - 8);
	patch(a, a->frame_at + 4, len);
	if(len & 1 && fputc(0, a->f) == EOF)	/* chunks are word aligned */
		a->err = 1;
	a->idx[2 * a->frames] = (uint32_t)(a->frame_at - a->movi_start);	/* from the 'movi' fourcc */
	a->idx[2 * a->frames + 1] = len;
	if(len > a->max_len)
		a->max_len = len;
	if(!a->frames)
		a->first_us = t_us;
	a->last_us = t_us;
	a->frames++;
	return a->err ? -1 : 0;
}

int avi_full(const struct avi *a)
{
	long here = ftell(a->f);
	return here < 0 || (uint64_t)here + 16ull * a->frames + 4 * (uint64_t)a->max_len > AVI_LIMIT;
}

int avi_end(struct avi *a)
{
	long movi_end = ftell(a->f);
	patch(a, a->movi_len_at, (uint32_t)(movi_end - a->movi_start));
	cc(a, "idx1");
	u32(a, 16 * a->frames);
	for(uint32_t i = 0; i < a->frames; i++) {
		cc(a, "00dc");
		u32(a, 0x10);				/* AVIIF_KEYFRAME */
		u32(a, a->idx[2 * i]);
		u32(a, a->idx[2 * i + 1]);
	}
	long end = ftell(a->f);
	patch(a, a->riff_len_at, (uint32_t)(end - 8));
	/* the measured average frame rate (rate / scale, scale 1000) */
	uint32_t us = 100000, rate = 10000;
	if(a->frames > 1 && a->last_us > a->first_us) {
		double fps = (a->frames - 1) * 1e6 / (double)(a->last_us - a->first_us);
		us = (uint32_t)(1e6 / fps + 0.5);
		rate = (uint32_t)(fps * 1000 + 0.5);
	}
	patch(a, a->avih_at, us);
	patch(a, a->avih_at + 16, a->frames);
	patch(a, a->avih_at + 28, a->max_len + 8);
	patch(a, a->strh_at + 4, rate);
	patch(a, a->strh_at + 12, a->frames);
	patch(a, a->strh_at + 16, a->max_len + 8);
	free(a->idx);
	a->idx = NULL;
	if(fflush(a->f) != 0)
		a->err = 1;
	return a->err ? -1 : 0;
}
