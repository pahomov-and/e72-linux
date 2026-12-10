/* SPDX-License-Identifier: MIT */
/* avir.h: reading Motion-JPEG AVI files for the gallery: the camera's videos (camera/avi.c) and others of the kind
 * (RIFF 'AVI ': avih, strh/strf of the first video stream, movi '##dc' chunks, idx1). A file whose recording was cut
 * short (no idx1, sizes left at 0) is read by walking the movi list. Sound streams are skipped. */
#ifndef E72_AVIR_H
#define E72_AVIR_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
	int fd;
	int w, h;		/* the frame size of the headers (each JPEG has its own too) */
	uint32_t n;		/* frames */
	double fps;		/* the header's frame rate, 10 when it has none */
	uint64_t * off;		/* per frame: where its JPEG starts in the file */
	uint32_t * len;		/* and its length; 0: a dropped frame (the previous one stays) */
	uint8_t * buf;		/* the frame read last */
	size_t cap;
} avir_t;

/* 0; -1: not an AVI it can read, -2: not Motion JPEG (then nothing to close) */
int avir_open(avir_t * a, const char * path);
/* frame i's JPEG into the reader's buffer (valid until the next read): 0, or -1 when it cannot be read */
int avir_read(avir_t * a, uint32_t i, const uint8_t ** data, size_t * len);
void avir_close(avir_t * a);

#endif
