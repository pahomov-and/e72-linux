/* SPDX-License-Identifier: MIT */
#ifndef E72_PSF_H
#define E72_PSF_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
	uint32_t w, h, count, bytes, stride;  /* glyph size in px; bytes per glyph; bytes per row */
	const uint8_t * glyphs;
	uint16_t * map;                       /* BMP code point -> glyph, 0xffff = none */
	uint32_t fallback;
	uint8_t * blob;
} psf_t;

bool psf_load(psf_t * f, const char * path);
void psf_free(psf_t * f);
const uint8_t * psf_glyph(const psf_t * f, uint32_t cp);
#endif
