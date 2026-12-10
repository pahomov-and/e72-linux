/* SPDX-License-Identifier: MIT */
/* exif.c: see exif.h. Layout: "Exif\0\0", TIFF header, IFD0 (make, model, orientation, resolution,
 * software, date, Exif pointer), Exif IFD (exposure, ISO, version, dates, components, flash, colour space, size),
 * then the values that do not fit in 4 bytes. Offsets count from the TIFF header. */
#include "exif.h"
#include <stdio.h>
#include <string.h>

enum { BYTE = 1, ASCII = 2, SHORT = 3, LONG = 4, RATIONAL = 5, UNDEFINED = 7 };

struct w {
	uint8_t *b;
	int cap, tiff;	/* tiff: where the TIFF header starts in b */
	int ifd, n;	/* the IFD being written: its entry count position, entries so far */
	int data;	/* the next free byte for out-of-line values */
	int bad;
};

static void put16(struct w *w, int at, unsigned v)
{
	if(at + 2 > w->cap) {
		w->bad = 1;
		return;
	}
	w->b[at] = (uint8_t)v;
	w->b[at + 1] = (uint8_t)(v >> 8);
}

static void put32(struct w *w, int at, uint32_t v)
{
	put16(w, at, v & 0xffff);
	put16(w, at + 2, v >> 16);
}

/* an entry; values up to 4 bytes go inline, longer ones to the data area */
static void entry(struct w *w, unsigned tag, unsigned type, uint32_t count, const void *val, int len)
{
	int at = w->ifd + 2 + 12 * w->n++;
	put16(w, at, tag);
	put16(w, at + 2, type);
	put32(w, at + 4, count);
	if(len <= 4) {
		put32(w, at + 8, 0);
		if(at + 8 + len <= w->cap)
			memcpy(w->b + at + 8, val, (size_t)len);
	} else {
		put32(w, at + 8, (uint32_t)(w->data - w->tiff));
		if(w->data + len > w->cap) {
			w->bad = 1;
			return;
		}
		memcpy(w->b + w->data, val, (size_t)len);
		w->data += (len + 1) & ~1;	/* word aligned */
	}
}

static void e_short(struct w *w, unsigned tag, unsigned v)
{
	uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
	entry(w, tag, SHORT, 1, b, 2);
}

static void e_long(struct w *w, unsigned tag, uint32_t v)
{
	uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
	entry(w, tag, LONG, 1, b, 4);
}

static void e_rational(struct w *w, unsigned tag, uint32_t num, uint32_t den)
{
	uint8_t b[8];
	for(int i = 0; i < 4; i++) {
		b[i] = (uint8_t)(num >> 8 * i);
		b[4 + i] = (uint8_t)(den >> 8 * i);
	}
	entry(w, tag, RATIONAL, 1, b, 8);
}

static void e_ascii(struct w *w, unsigned tag, const char *s)
{
	entry(w, tag, ASCII, (uint32_t)strlen(s) + 1, s, (int)strlen(s) + 1);
}

/* starts an IFD of n entries at w->data; returns its offset from the TIFF header */
static int ifd_begin(struct w *w, int n)
{
	w->ifd = w->data;
	w->n = 0;
	put16(w, w->ifd, (unsigned)n);
	put32(w, w->ifd + 2 + 12 * n, 0);	/* no next IFD */
	w->data = w->ifd + 2 + 12 * n + 4;
	return w->ifd - w->tiff;
}

int exif_build(uint8_t *buf, int cap, int w_px, int h_px, const struct tm *t, double exposure_s, int iso, int flash)
{
	struct w w = {.b = buf, .cap = cap, .tiff = 6};
	char date[32];
	snprintf(date, sizeof(date), "%04u:%02u:%02u %02u:%02u:%02u", (unsigned)(t->tm_year + 1900) % 10000,
		 (unsigned)(t->tm_mon + 1) % 100, (unsigned)t->tm_mday % 100, (unsigned)t->tm_hour % 100,
		 (unsigned)t->tm_min % 100, (unsigned)t->tm_sec % 100);
	if(cap < 64)
		return 0;
	memcpy(buf, "Exif\0\0II\x2a\0\x08\0\0\0", 14);	/* TIFF: little endian, IFD0 at 8 */
	w.data = w.tiff + 8;
	ifd_begin(&w, 9);	/* IFD0, entries in tag order */
	e_ascii(&w, 0x010f, "Nokia");
	e_ascii(&w, 0x0110, "E72");
	e_short(&w, 0x0112, 1);			/* orientation: top left */
	e_rational(&w, 0x011a, 72, 1);
	e_rational(&w, 0x011b, 72, 1);
	e_short(&w, 0x0128, 2);			/* inches */
	e_ascii(&w, 0x0131, "e72-linux camera");
	e_ascii(&w, 0x0132, date);
	int exif_at = w.ifd + 2 + 12 * w.n;	/* the Exif IFD pointer, filled below */
	e_long(&w, 0x8769, 0);
	int exif_off = ifd_begin(&w, 11);
	put32(&w, exif_at + 8, (uint32_t)exif_off);
	/* exposure as a fraction: 1/x for short times, else in 1/100 s */
	uint32_t num = 1, den = 1;
	if(exposure_s > 0 && exposure_s < 1) {
		den = (uint32_t)(1 / exposure_s + 0.5);
	} else if(exposure_s >= 1) {
		num = (uint32_t)(exposure_s * 100 + 0.5);
		den = 100;
	}
	e_rational(&w, 0x829a, num, den);
	e_short(&w, 0x8827, (unsigned)(iso > 65535 ? 65535 : iso));
	entry(&w, 0x9000, UNDEFINED, 4, "0230", 4);
	e_ascii(&w, 0x9003, date);
	e_ascii(&w, 0x9004, date);
	entry(&w, 0x9101, UNDEFINED, 4, "\x01\x02\x03\x00", 4);	/* Y Cb Cr */
	e_short(&w, 0x9209, (unsigned)flash & 0x7f);
	e_short(&w, 0xa001, 1);			/* sRGB */
	e_long(&w, 0xa002, (uint32_t)w_px);
	e_long(&w, 0xa003, (uint32_t)h_px);
	e_short(&w, 0xa402, 0);			/* exposure mode: auto */
	return w.bad ? 0 : w.data;
}
