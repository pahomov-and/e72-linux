/* SPDX-License-Identifier: MIT */
/* jdec.c: JPEG pictures for the gallery, see jdec.h. No LVGL header here: the copy of TJpgDec that build.sh makes
 * has its own lvgl_public.h, which switches the decoder on (LVGL's lv_conf.h keeps LV_USE_TJPGD off). */
#include "jdec.h"
#include "tjpgd/libs/tjpgd/tjpgd.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define POOL 24576			/* TJpgDec's work memory: about 10 KB with the Huffman lookup tables */
#define MAX_PIXELS (4 * 1024 * 1024)	/* the largest picture jdec_load makes: 16 MB */

/* ---------- the input: a file or memory ---------- */

typedef struct {
	FILE * f;
	const uint8_t * p;
	size_t n, at;
} in_t;

static int in_open(in_t * in, const jdec_src_t * src) {
	memset(in, 0, sizeof(*in));
	if(src->path) {
		in->f = fopen(src->path, "rb");
		return in->f ? 0 : JDEC_EOPEN;
	}
	in->p = src->data;
	in->n = src->data ? src->len : 0;
	return 0;
}

static void in_close(in_t * in) {
	if(in->f) fclose(in->f);
	in->f = NULL;
}

static void in_rewind(in_t * in) {
	if(in->f) rewind(in->f);
	in->at = 0;
}

/* n bytes into b, or skipped when b is NULL; returns how many there were */
static size_t in_read(in_t * in, uint8_t * b, size_t n) {
	if(in->f) {
		if(b) return fread(b, 1, n, in->f);
		return fseek(in->f, (long)n, SEEK_CUR) == 0 ? n : 0;	/* past the end: the next read fails */
	}
	if(n > in->n - in->at) n = in->n - in->at;
	if(b) memcpy(b, in->p + in->at, n);
	in->at += n;
	return n;
}

static size_t infunc(JDEC * jd, uint8_t * b, size_t n) { return in_read(jd->device, b, n); }

/* ---------- the headers and Exif ---------- */

typedef struct {
	const uint8_t * t;	/* the TIFF block: offsets count from its start */
	size_t n;
	bool le;
} tiff_t;

static uint32_t t16(const tiff_t * t, size_t at) {
	if(at + 2 > t->n || at + 2 < at) return 0;
	const uint8_t * p = t->t + at;
	return t->le ? (uint32_t)(p[0] | p[1] << 8) : (uint32_t)(p[0] << 8 | p[1]);
}

static uint32_t t32(const tiff_t * t, size_t at) {
	return t->le ? t16(t, at) | t16(t, at + 2) << 16 : t16(t, at) << 16 | t16(t, at + 2);
}

/* an ASCII value into d (n bytes), trailing spaces dropped */
static void tstr(const tiff_t * t, size_t at, uint32_t count, char * d, size_t n) {
	size_t k = 0;
	for(; k + 1 < n && k < count && at + k < t->n && t->t[at + k]; k++) d[k] = (char)t->t[at + k];
	while(k > 0 && d[k - 1] == ' ') k--;
	d[k] = 0;
}

/* the entries we want of the IFD at off; returns the Exif IFD's offset (tag 0x8769) or 0 */
static uint32_t tifd(const tiff_t * t, uint32_t off, jdec_info_t * info, char * make, size_t mn) {
	static const uint8_t tsize[13] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};	/* bytes per value of a type */
	uint32_t sub = 0, cnt = t16(t, off);
	for(uint32_t i = 0; i < cnt && i < 256; i++) {
		size_t e = off + 2 + 12 * (size_t)i;
		if(e + 12 > t->n) break;
		uint32_t tag = t16(t, e), type = t16(t, e + 2), count = t32(t, e + 4);
		uint64_t len = (uint64_t)count * (type < 13 ? tsize[type] : 0);
		size_t v = len > 4 ? t32(t, e + 8) : e + 8;	/* the value, or where it is */
		if(len > t->n || v + len > t->n) continue;
		switch(tag) {
		case 0x010f: tstr(t, v, count, make, mn); break;
		case 0x0110: tstr(t, v, count, info->model, sizeof(info->model)); break;
		case 0x0132: if(!info->date[0]) tstr(t, v, count, info->date, sizeof(info->date)); break;
		case 0x9003: tstr(t, v, count, info->date, sizeof(info->date)); break;	/* when it was taken: first */
		case 0x829a:
			if(type == 5 && t32(t, v + 4)) info->exposure_s = (double)t32(t, v) / t32(t, v + 4);
			break;
		case 0x8827: info->iso = type == 3 ? (int)t16(t, v) : type == 4 ? (int)t32(t, v) : 0; break;
		case 0x9209: if(type == 3) info->flash = (int)t16(t, v) + 1; break;
		case 0x8769: if(type == 4 || type == 13) sub = t32(t, v); break;
		}
	}
	return sub;
}

static void exif(const uint8_t * p, size_t n, jdec_info_t * info) {
	if(n < 8 || !((p[0] == 'I' && p[1] == 'I') || (p[0] == 'M' && p[1] == 'M'))) return;
	tiff_t t = {p, n, p[0] == 'I'};
	char make[24] = "";
	if(t16(&t, 2) != 42) return;
	uint32_t sub = tifd(&t, t32(&t, 4), info, make, sizeof(make));
	if(sub) tifd(&t, sub, info, make, sizeof(make));
	size_t ml = strlen(make), dl = strlen(info->model);	/* "Nokia" + "E72"; "Canon" + "Canon EOS" stays */
	if(ml && strncmp(info->model, make, ml) && ml + 1 + dl < sizeof(info->model)) {
		memmove(info->model + ml + 1, info->model, dl + 1);
		memcpy(info->model, make, ml);
		info->model[ml] = ' ';
	}
}

static int u16be(const uint8_t * b) { return b[0] << 8 | b[1]; }

/* from SOI up to the start of the scan: the size, the kind, Exif */
static int parse(in_t * in, jdec_info_t * info) {
	uint8_t b[8];
	int sof = 0, bits = 0, ncomp = 0;
	memset(info, 0, sizeof(*info));
	if(in_read(in, b, 2) != 2 || b[0] != 0xff || b[1] != 0xd8) return JDEC_EFORMAT;
	for(int seg = 0; seg < 1000; seg++) {
		do {	/* the next marker: 0xff, fill bytes, the code */
			if(in_read(in, b, 1) != 1) return JDEC_EDAMAGED;
		} while(b[0] != 0xff);
		do {
			if(in_read(in, b, 1) != 1) return JDEC_EDAMAGED;
		} while(b[0] == 0xff);
		int m = b[0];
		if(m == 0x00 || m == 0x01 || (m >= 0xd0 && m <= 0xd8)) continue;	/* no length */
		if(m == 0xd9 || in_read(in, b, 2) != 2 || u16be(b) < 2) return JDEC_EDAMAGED;
		size_t len = (size_t)u16be(b) - 2;
		if(m == 0xda) break;	/* the scan: the pixels follow */
		if(m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {	/* a frame header */
			if(len < 6 || in_read(in, b, 6) != 6) return JDEC_EDAMAGED;
			sof = m;
			bits = b[0];
			info->h = u16be(b + 1);
			info->w = u16be(b + 3);
			ncomp = b[5];
			len -= 6;
		} else if(m == 0xe1 && len > 14 && !info->date[0] && !info->model[0]) {	/* APP1: Exif? */
			uint8_t * a = malloc(len);
			if(a && in_read(in, a, len) == len) {
				if(!memcmp(a, "Exif\0\0", 6)) exif(a + 6, len - 6, info);
				len = 0;
			}
			free(a);
		}
		if(len && in_read(in, NULL, len) != len) return JDEC_EDAMAGED;
	}
	if(!sof || !info->w || !info->h) return JDEC_EDAMAGED;
	if(sof == 0xc2 || sof == 0xc6 || sof == 0xca || sof == 0xce) return JDEC_EPROGRESSIVE;
	if(sof != 0xc0 || bits != 8 || (ncomp != 1 && ncomp != 3)) return JDEC_EUNSUPPORTED;
	return 0;
}

int jdec_info(const jdec_src_t * src, jdec_info_t * info) {
	in_t in;
	int e = in_open(&in, src);
	if(e) {
		memset(info, 0, sizeof(*info));
		return e;
	}
	e = parse(&in, info);
	in_close(&in);
	return e;
}

/* ---------- YCbCr -> XRGB8888 (full-range BT.601, JFIF) ---------- */

static int16_t t_rv[256], t_gu[256], t_gv[256], t_bu[256];
static uint8_t t_clip[1024];
static pthread_once_t tables_once = PTHREAD_ONCE_INIT;
#define CLIP(v) t_clip[(v) + 384]

static void tables_init(void) {
	for(int i = 0; i < 256; i++) {
		int c = i - 128;
		t_rv[i] = (int16_t)((91881 * c + 32768) >> 16);
		t_gu[i] = (int16_t)((-22554 * c + 32768) >> 16);
		t_gv[i] = (int16_t)((-46802 * c + 32768) >> 16);
		t_bu[i] = (int16_t)((116130 * c + 32768) >> 16);
	}
	for(int i = 0; i < 1024; i++) t_clip[i] = (uint8_t)(i < 384 ? 0 : i > 384 + 255 ? 255 : i - 384);
}

/* the decoder does not clip (int16 samples): a broken file may give anything */
static inline int c8(int v) { return (unsigned)v > 255 ? (v < 0 ? 0 : 255) : v; }

static inline uint32_t rgb(int y, int u, int v) {
	y = c8(y);
	u = c8(u);
	v = c8(v);
	return 0xff000000u | (uint32_t)CLIP(y + t_rv[v]) << 16 | (uint32_t)CLIP(y + t_gu[u] + t_gv[v]) << 8 |
	       CLIP(y + t_bu[u]);
}

/* ---------- decoding ---------- */

typedef struct {
	const jdec_out_t * o;
	int s;		/* the scale: 1/2^s */
	int sw, sh;	/* the scaled picture */
} sink_t;

/* the MCU at (mx, my) of the picture, its blocks in jd->mcubuf (Y blocks left to right, top to bottom, then Cb,
 * Cr), to the output: each output pixel is the average of a 2^s square, which never crosses a block */
static void mcu_out(const JDEC * jd, const sink_t * k, unsigned mx, unsigned my) {
	const int s = k->s, msx = jd->msx, cxs = jd->msx - 1, cys = jd->msy - 1;	/* chroma: x >> cxs, y >> cys */
	const jd_yuv_t * mcu = jd->mcubuf, * cb = mcu + jd->msx * jd->msy * 64;
	const jdec_out_t * o = k->o;
	int ox = o->x0 + (int)(mx >> s), oy = o->y0 + (int)(my >> s);	/* where this MCU's first pixel goes */
	int ow = jd->msx * 8 >> s, oh = jd->msy * 8 >> s;
	if(ow > k->sw - (int)(mx >> s)) ow = k->sw - (int)(mx >> s);	/* the right and bottom edges */
	if(oh > k->sh - (int)(my >> s)) oh = k->sh - (int)(my >> s);
	int x0 = ox < 0 ? -ox : 0, x1 = ox + ow > o->w ? o->w - ox : ow;	/* the part inside the buffer */
	/* s >= 1: the chroma square (2^s at half the rate across, and down for 4:2:0) and the shifts of the means */
	const int n = 1 << s, cw = n >> cxs, ch = n >> cys, ysh = 2 * s, csh = 2 * s - cxs - cys;
	for(int y = 0; y < oh; y++) {
		if(oy + y < 0 || oy + y >= o->h) continue;
		uint32_t * d = o->px + (size_t)(oy + y) * o->stride;
		int ly = y << s;	/* the square's top row in the MCU */
		const jd_yuv_t * yrow = mcu + (ly >> 3) * msx * 64 + (ly & 7) * 8, * crow = cb + (ly >> cys) * 8;
		for(int x = x0; x < x1; x++) {
			int lx = x << s, yv, uv, vv;
			const jd_yuv_t * yp = yrow + (lx >> 3) * 64 + (lx & 7), * up = crow + (lx >> cxs);
#if JD_USE_SCALE
			if(s == 0 || s == 3) {	/* one sample: at 1/8 the decoder filled every block with its DC value */
#else
			if(s == 0) {
#endif
				yv = yp[0];
				uv = up[0];
				vv = up[64];
			} else {
				int sy = 0, su = 0, sv = 0;
				for(int j = 0; j < n; j++)
					for(int i = 0; i < n; i++) sy += yp[j * 8 + i];
				for(int j = 0; j < ch; j++)
					for(int i = 0; i < cw; i++) {
						su += up[j * 8 + i];
						sv += up[64 + j * 8 + i];
					}
				yv = (sy + (1 << ysh >> 1)) >> ysh;
				uv = (su + (1 << csh >> 1)) >> csh;
				vv = (sv + (1 << csh >> 1)) >> csh;
			}
			d[ox + x] = rgb(yv, uv, vv);
		}
	}
}

static int jres(JRESULT r) {
	switch(r) {
	case JDR_OK: return 0;
	case JDR_INP: case JDR_FMT1: return JDEC_EDAMAGED;	/* cut short, bad data */
	default: return JDEC_EUNSUPPORTED;	/* too large tables, an unsupported kind */
	}
}

/* in is at the start of the file; *rows: the output rows done */
static int decode(in_t * in, int scale, const jdec_out_t * o, volatile const int * abort, int * rows) {
	JDEC jd;
	void * pool = malloc(POOL);
	*rows = 0;
	if(!pool) return JDEC_ETOOBIG;
	pthread_once(&tables_once, tables_init);
	scale = scale < 0 ? 0 : scale > 3 ? 3 : scale;
	int e = jres(jd_prepare(&jd, infunc, pool, POOL, in));
	if(!e) {
		sink_t k = {o, scale, jdec_scaled(jd.width, scale), jdec_scaled(jd.height, scale)};
		unsigned mw = jd.msx * 8u, mh = jd.msy * 8u, rst = 0, rsc = 0;
		jd.scale = (uint8_t)scale;	/* 3 (with JD_USE_SCALE): DC values only, no IDCT */
		jd.dcv[0] = jd.dcv[1] = jd.dcv[2] = 0;
		for(unsigned y = 0; y < jd.height && !e; y += mh) {
			if(abort && *abort) { e = JDEC_EABORT; break; }
			for(unsigned x = 0; x < jd.width && !e; x += mw) {
				if(jd.nrst && rst++ == jd.nrst) {	/* as jd_decomp: a restart marker, DC values from 0 */
					e = jres(jd_restart(&jd, (uint16_t)rsc++));
					rst = 1;
				}
				if(!e) e = jres(jd_mcu_load(&jd));
				if(!e) mcu_out(&jd, &k, x, y);
			}
			if(!e) *rows = (int)((y + mh) >> scale);
		}
	}
	free(pool);
	return e;
}

int jdec_decode(const jdec_src_t * src, int scale, const jdec_out_t * out, volatile const int * abort) {
	in_t in;
	jdec_info_t info;
	int rows, e = in_open(&in, src);
	if(e) return e;
	e = parse(&in, &info);	/* first: a clear answer for a progressive JPEG and the like */
	if(!e) {
		in_rewind(&in);
		e = decode(&in, scale, out, abort, &rows);
	}
	in_close(&in);
	return e;
}

uint32_t * jdec_load(const jdec_src_t * src, int scale, int * w, int * h, int * err, volatile const int * abort) {
	in_t in;
	jdec_info_t info;
	uint32_t * px = NULL;
	int rows = 0, e = in_open(&in, src);
	if(!e) e = parse(&in, &info);
	if(!e) {
		scale = scale < 0 ? 0 : scale > 3 ? 3 : scale;
		*w = jdec_scaled(info.w, scale);
		*h = jdec_scaled(info.h, scale);
		px = (size_t)*w * *h <= MAX_PIXELS ? malloc((size_t)*w * *h * 4) : NULL;
		if(px) {
			for(size_t i = 0; i < (size_t)*w * *h; i++) px[i] = 0xff000000u;
			jdec_out_t o = {px, *w, *h, *w, 0, 0};
			in_rewind(&in);
			e = decode(&in, scale, &o, abort, &rows);
			if(e && (e != JDEC_EDAMAGED || !rows)) {
				free(px);
				px = NULL;
			}
		} else {
			e = JDEC_ETOOBIG;
		}
	}
	in_close(&in);
	*err = e;
	return px;
}

const char * jdec_error(int e) {
	switch(e) {
	case 0: return "";
	case JDEC_EOPEN: return "cannot read the file";
	case JDEC_EFORMAT: return "not a JPEG file";
	case JDEC_EPROGRESSIVE: return "progressive JPEG, not supported";
	case JDEC_EUNSUPPORTED: return "this kind of JPEG is not supported";
	case JDEC_EDAMAGED: return "the file is damaged";
	case JDEC_ETOOBIG: return "too large";
	case JDEC_EABORT: return "stopped";
	}
	return "error";
}

/* ---------- scaling ---------- */

void jdec_shrink(const uint32_t * src, int stride, int x, int y, int w, int h, uint32_t * dst, int dw, int dh,
                 int dstride) {
	if(dw <= 0 || dh <= 0 || w < dw || h < dh) return;
	int * xs = malloc(sizeof(int) * (size_t)(dw + 1));
	if(!xs) return;
	for(int i = 0; i <= dw; i++) xs[i] = x + (int)((int64_t)i * w / dw);	/* the column edges */
	for(int j = 0; j < dh; j++) {
		int y0 = y + (int)((int64_t)j * h / dh), y1 = y + (int)((int64_t)(j + 1) * h / dh);
		uint32_t * d = dst + (size_t)j * dstride;
		for(int i = 0; i < dw; i++) {
			uint32_t r = 0, g = 0, b = 0, cnt = (uint32_t)((xs[i + 1] - xs[i]) * (y1 - y0));
			for(int yy = y0; yy < y1; yy++) {
				const uint32_t * s = src + (size_t)yy * stride;
				for(int xx = xs[i]; xx < xs[i + 1]; xx++) {
					r += s[xx] >> 16 & 0xff;
					g += s[xx] >> 8 & 0xff;
					b += s[xx] & 0xff;
				}
			}
			uint32_t inv = 65536u / cnt;	/* one division for the three channels */
			r = (r * inv + 32768) >> 16;
			g = (g * inv + 32768) >> 16;
			b = (b * inv + 32768) >> 16;
			d[i] = 0xff000000u | r << 16 | g << 8 | b;
		}
	}
	free(xs);
}

/* a + (b - a) * w / 256, two channels at a time */
static inline uint32_t mix(uint32_t a, uint32_t b, uint32_t w) {
	uint32_t rb = ((a & 0xff00ffu) * (256 - w) + (b & 0xff00ffu) * w) >> 8 & 0xff00ffu;
	uint32_t g = ((a & 0x00ff00u) * (256 - w) + (b & 0x00ff00u) * w) >> 8 & 0x00ff00u;
	return rb | g;
}

void jdec_bilinear(const uint32_t * src, int sw, int sh, int stride, int32_t fx, int32_t fy, int32_t sx, int32_t sy,
                   uint32_t * dst, int dw, int dh, int dstride) {
	if(sw <= 0 || sh <= 0) return;
	for(int j = 0; j < dh; j++) {
		int32_t py = fy + j * sy - 32768;	/* from pixel centres to the grid */
		int y0 = py >> 16, wy = py >> 8 & 0xff, y1 = y0 + 1;
		if(y0 < 0) y0 = y1 = 0, wy = 0;
		if(y1 >= sh) y1 = sh - 1;
		if(y0 >= sh) y0 = sh - 1, wy = 0;
		const uint32_t * r0 = src + (size_t)y0 * stride, * r1 = src + (size_t)y1 * stride;
		uint32_t * d = dst + (size_t)j * dstride;
		int32_t px = fx - 32768;
		for(int i = 0; i < dw; i++, px += sx) {
			int x0 = px >> 16, wx = px >> 8 & 0xff, x1 = x0 + 1;
			if(x0 < 0) x0 = x1 = 0, wx = 0;
			if(x1 >= sw) x1 = sw - 1;
			if(x0 >= sw) x0 = sw - 1, wx = 0;
			d[i] = 0xff000000u | mix(mix(r0[x0], r0[x1], (uint32_t)wx), mix(r1[x0], r1[x1], (uint32_t)wx), (uint32_t)wy);
		}
	}
}

void jdec_resize(const uint32_t * src, int sw, int sh, int stride, int x, int y, int w, int h, uint32_t * dst, int dw,
                 int dh, int dstride) {
	if(w <= 0 || h <= 0 || dw <= 0 || dh <= 0) return;
	if(w >= 2 * dw && h >= 2 * dh) {
		jdec_shrink(src, stride, x, y, w, h, dst, dw, dh, dstride);
		return;
	}
	int32_t sx = (int32_t)(((int64_t)w << 16) / dw), sy = (int32_t)(((int64_t)h << 16) / dh);
	jdec_bilinear(src, sw, sh, stride, (x << 16) + sx / 2, (y << 16) + sy / 2, sx, sy, dst, dw, dh, dstride);
}
