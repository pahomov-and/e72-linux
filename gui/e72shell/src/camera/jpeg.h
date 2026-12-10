/* SPDX-License-Identifier: MIT */
/* jpeg.h: a small baseline JPEG encoder for the camera (photos and MJPEG video frames).
 * Rows go in one at a time (Y full width, Cb/Cr already halved horizontally); the encoder keeps one MCU row
 * (16 or 8 lines) and writes the file as it goes, so a 5 Mpixel photo needs no full-size image in memory.
 * Standard quantisation tables scaled by quality (as libjpeg), standard Huffman tables, integer AAN DCT.
 * Sampling: 4:2:0 (photos) or 4:2:2 (video from the ISP's UYVY). */
#ifndef E72_CAM_JPEG_H
#define E72_CAM_JPEG_H
#include <stdint.h>
#include <stdio.h>

enum jpg_sampling { JPG_420, JPG_422 };

struct jpg {
	FILE *f;
	int w, h, mcu_h, cw, pw, rows, done_rows;
	enum jpg_sampling samp;
	uint8_t *ys, *cbs, *crs;	/* one MCU row: padded width pw (chroma pw / 2) x mcu_h */
	int32_t rq[2][64];		/* 2^16 / (quantiser x AAN scale), natural order */
	int dc[3];
	uint32_t bits;
	int nbits;
	uint8_t out[4096];
	int nout, err;
};

/* starts the file: headers (SOI, JFIF, optional APP1 payload such as Exif, DQT, SOF0, DHT, SOS) */
int jpg_begin(struct jpg *j, FILE *f, int w, int h, int quality, enum jpg_sampling s,
	      const uint8_t *app1, int app1_len);
/* one row: y has w samples, cb and cr (w + 1) / 2 */
void jpg_row(struct jpg *j, const uint8_t *y, const uint8_t *cb, const uint8_t *cr);
/* pads the last MCU row, writes EOI; returns 0 or -1 on a write error */
int jpg_end(struct jpg *j);

#endif
