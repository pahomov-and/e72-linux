/* SPDX-License-Identifier: MIT */
/* avi.h: Motion-JPEG AVI files for the camera's video (AVI 1.0: RIFF 'AVI ', hdrl, movi, idx1; one video
 * stream, no sound yet). Frames are written straight into the file: avi_frame_begin() writes the chunk
 * header and returns the FILE for the JPEG encoder, avi_frame_end() fixes the chunk size. The frame rate in
 * the header is the measured average, written by avi_end(). Files stay under 1 GB (AVI 1.0 limit, about
 * half an hour at 640x480). */
#ifndef E72_CAM_AVI_H
#define E72_CAM_AVI_H
#include <stdint.h>
#include <stdio.h>

struct avi {
	FILE *f;
	int w, h;
	uint32_t frames, max_len;
	long riff_len_at, avih_at, strh_at, movi_len_at, movi_start, frame_at;
	uint32_t *idx;		/* offset and length per frame */
	uint32_t idx_cap;
	uint64_t first_us, last_us;
	int err;
};

int avi_begin(struct avi *a, FILE *f, int w, int h);
FILE *avi_frame_begin(struct avi *a);
/* t_us: the frame's capture time (for the average frame rate) */
int avi_frame_end(struct avi *a, uint64_t t_us);
/* true when the file nears the 1 GB limit: start a new one */
int avi_full(const struct avi *a);
int avi_end(struct avi *a);

#endif
