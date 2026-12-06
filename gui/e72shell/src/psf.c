/* SPDX-License-Identifier: MIT */
/* Console fonts (PSF1/PSF2, plain or .gz via `gzip -dc`) for the terminal:
 * Terminus from Alpine's font-terminus has Latin, Cyrillic, Greek, box drawing. */
#include "psf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t * slurp(const char * path, size_t * len) {
	char cmd[300];
	size_t n = strlen(path);
	FILE * f;
	bool gz = n > 3 && !strcmp(path + n - 3, ".gz");
	if(gz) { snprintf(cmd, sizeof(cmd), "gzip -dc '%s' 2>/dev/null", path); f = popen(cmd, "r"); }
	else f = fopen(path, "rb");
	if(!f) return NULL;
	size_t cap = 1 << 16, got = 0;
	uint8_t * b = malloc(cap);
	for(size_t r; b && (r = fread(b + got, 1, cap - got, f)) > 0;) {
		got += r;
		if(got == cap) { cap *= 2; b = realloc(b, cap); }
	}
	if(gz) pclose(f); else fclose(f);
	*len = got;
	return b;
}

static uint32_t rd32(const uint8_t * p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* one UTF-8 sequence -> code point, advances *p */
static uint32_t utf8(const uint8_t ** p, const uint8_t * end) {
	const uint8_t * s = *p;
	uint32_t c = *s++;
	int n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if(n) c &= 0x3f >> n;
	while(n-- && s < end) c = c << 6 | (*s++ & 0x3f);
	*p = s;
	return c;
}

static void map_set(psf_t * f, uint32_t cp, uint32_t g) {
	if(cp < 0x10000 && f->map[cp] == 0xffff) f->map[cp] = (uint16_t)g;
}

bool psf_load(psf_t * f, const char * path) {
	size_t len = 0;
	uint8_t * b = slurp(path, &len);
	if(!b) return false;
	memset(f, 0, sizeof(*f));
	f->map = malloc(0x10000 * sizeof(uint16_t));
	memset(f->map, 0xff, 0x10000 * sizeof(uint16_t));
	const uint8_t * tab = NULL, * end = b + len;
	bool v2 = false;
	if(len > 32 && rd32(b) == 0x864ab572) {           /* PSF2 */
		uint32_t hs = rd32(b + 8), flags = rd32(b + 12);
		f->count = rd32(b + 16); f->bytes = rd32(b + 20); f->h = rd32(b + 24); f->w = rd32(b + 28);
		f->glyphs = b + hs;
		if(flags & 1) tab = f->glyphs + f->count * f->bytes;
		v2 = true;
	} else if(len > 4 && b[0] == 0x36 && b[1] == 0x04) { /* PSF1 */
		f->count = (b[2] & 1) ? 512 : 256; f->h = f->bytes = b[3]; f->w = 8;
		f->glyphs = b + 4;
		if(b[2] & 2) tab = f->glyphs + f->count * f->bytes;
	} else { free(b); free(f->map); return false; }
	if(f->glyphs + f->count * f->bytes > end) { free(b); free(f->map); return false; }
	f->stride = (f->w + 7) / 8;
	f->blob = b;
	if(tab) {
		for(uint32_t g = 0; g < f->count && tab < end; g++) {
			if(v2) {   /* utf-8 chars, 0xfe starts a sequence (skipped), 0xff ends the glyph */
				bool seq = false;
				while(tab < end && *tab != 0xff) {
					if(*tab == 0xfe) { seq = true; tab++; continue; }
					uint32_t cp = utf8(&tab, end);
					if(!seq) map_set(f, cp, g);
				}
				tab++;
			} else {
				bool seq = false;
				for(; tab + 1 < end; tab += 2) {
					uint16_t u = tab[0] | tab[1] << 8;
					if(u == 0xffff) { tab += 2; break; }
					if(u == 0xfffe) seq = true;
					else if(!seq) map_set(f, u, g);
				}
			}
		}
	} else {
		for(uint32_t g = 0; g < f->count && g < 256; g++) f->map[g] = (uint16_t)g;
	}
	f->fallback = f->map['?'] != 0xffff ? f->map['?'] : 0;
	return true;
}

void psf_free(psf_t * f) {
	free(f->blob); free(f->map);
	memset(f, 0, sizeof(*f));
}

const uint8_t * psf_glyph(const psf_t * f, uint32_t cp) {
	uint32_t g = cp < 0x10000 ? f->map[cp] : 0xffff;
	if(g == 0xffff) g = f->fallback;
	return f->glyphs + g * f->bytes;
}
