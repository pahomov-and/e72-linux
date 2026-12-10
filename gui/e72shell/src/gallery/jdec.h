/* SPDX-License-Identifier: MIT */
/* jdec.h: JPEG pictures for the gallery. TJpgDec (LVGL's copy, built by build.sh with a configuration of its own)
 * is driven one MCU at a time and its YCbCr blocks become XRGB8888 here, at 1/1, 1/2, 1/4 or 1/8 of the size: the
 * averaging is done here (LVGL's copy of the decoder has no descaling of its own), at 1/8 the decoder skips the IDCT.
 * Baseline JPEG only, as TJpgDec: no progressive or arithmetic coding; 4:4:4, 4:2:2, 4:2:0 and grey; restart
 * markers are fine. Thread-safe: no state between calls. Plus the scaling of the decoded pictures. */
#ifndef E72_JDEC_H
#define E72_JDEC_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
	JDEC_EOPEN = -1,	/* the file cannot be read */
	JDEC_EFORMAT = -2,	/* not a JPEG */
	JDEC_EPROGRESSIVE = -3,	/* a progressive JPEG */
	JDEC_EUNSUPPORTED = -4,	/* another kind TJpgDec does not decode (12-bit, CMYK, 4:1:1 ...) */
	JDEC_EDAMAGED = -5,	/* broken or cut short: the picture may be there in part */
	JDEC_ETOOBIG = -6,	/* the scaled picture would not fit in memory */
	JDEC_EABORT = -7,	/* the abort flag was set */
};

/* where a JPEG comes from: a file (path) or a block of memory (data, len) */
typedef struct {
	const char * path;
	const uint8_t * data;
	size_t len;
} jdec_src_t;

typedef struct {
	int w, h;		/* the picture */
	/* from Exif when the file has it: 0 or "" otherwise */
	char date[20];		/* "YYYY:MM:DD HH:MM:SS" */
	char model[40];		/* make and model */
	double exposure_s;
	int iso;
	int flash;		/* the Exif Flash value + 1 (bit 0 of the value: fired), 0 = none */
} jdec_info_t;

/* where the picture goes: pixel (x, y) of the scaled picture to px[(y0 + y) * stride + x0 + x]; what falls outside
 * the w x h buffer is left out, the rest of the buffer stays as it was */
typedef struct {
	uint32_t * px;
	int w, h, stride;
	int x0, y0;
} jdec_out_t;

/* the headers only: 0 or JDEC_E* (the size is filled in for a progressive JPEG too) */
int jdec_info(const jdec_src_t * src, jdec_info_t * info);
static inline int jdec_scaled(int v, int scale) { return v >> scale > 0 ? v >> scale : 1; }	/* a side at 1/2^scale */
/* decodes at 1/2^scale (0..3); abort: a flag polled between MCU rows (NULL: none); 0 or JDEC_E* */
int jdec_decode(const jdec_src_t * src, int scale, const jdec_out_t * out, volatile const int * abort);
/* a new malloc'd picture at 1/2^scale, *w x *h, black where nothing was decoded; NULL with *err set (with
 * JDEC_EDAMAGED the part that was decoded is returned) */
uint32_t * jdec_load(const jdec_src_t * src, int scale, int * w, int * h, int * err, volatile const int * abort);
const char * jdec_error(int e);	/* a short English message (the caller translates it) */

/* scaling XRGB8888. shrink: the area average of the source rectangle (x, y, w, h) into dw x dh (2:1 or more).
 * bilinear: dst pixel (i, j) from the source point (fx + i * sx, fy + j * sy) in 16.16 fixed point (pixel centres
 * at .5), the edge pixels repeated outside the sw x sh source. resize: the rectangle into dw x dh by either. */
void jdec_shrink(const uint32_t * src, int stride, int x, int y, int w, int h, uint32_t * dst, int dw, int dh,
                 int dstride);
void jdec_bilinear(const uint32_t * src, int sw, int sh, int stride, int32_t fx, int32_t fy, int32_t sx, int32_t sy,
                   uint32_t * dst, int dw, int dh, int dstride);
void jdec_resize(const uint32_t * src, int sw, int sh, int stride, int x, int y, int w, int h, uint32_t * dst, int dw,
                 int dh, int dstride);

#endif
