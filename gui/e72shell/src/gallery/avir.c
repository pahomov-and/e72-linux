/* SPDX-License-Identifier: MIT */
/* avir.c: Motion-JPEG AVI reader, see avir.h. Every read is checked against the file's size: a broken file gives
 * fewer frames or none, never a read outside it. */
#include "avir.h"
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_FRAMES 2000000		/* about 18 hours at 30 fps: more is a broken index */
#define MAX_FRAME_LEN (8u << 20)

static uint32_t le32(const uint8_t * p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static bool is(const uint8_t * p, const char * cc) { return !memcmp(p, cc, 4); }

/* n bytes at off: true when they were all there */
static bool rd(int fd, uint64_t off, void * b, size_t n) { return pread(fd, b, n, (off_t)off) == (ssize_t)n; }

typedef struct {
	uint64_t size;			/* the file */
	uint64_t movi, movi_end;	/* the 'movi' fourcc, the end of its list */
	uint64_t idx, idx_len;		/* idx1's data */
	int stream, k;			/* the video stream's number; streams seen */
	uint32_t us, scale, rate;	/* avih's time per frame, the video strh's scale and rate */
	char codec[4];			/* the video's compression (strf) */
	uint32_t cap;
} scan_t;

/* Motion JPEG under the names writers give it */
static bool mjpeg(const char * c) {
	static const char * const names[] = {"MJPG", "JPEG", "AVRN", "DMB1", "AVDJ"};
	for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		size_t k = 0;
		while(k < 4 && (c[k] & ~0x20) == (names[i][k] & ~0x20)) k++;
		if(k == 4) return true;
	}
	return false;
}

static bool add(avir_t * a, scan_t * s, uint64_t off, uint32_t len) {
	if(a->n >= s->cap) {
		uint32_t cap = s->cap ? s->cap * 2 : 1024;
		uint64_t * o = cap <= MAX_FRAMES ? realloc(a->off, cap * sizeof(*o)) : NULL;
		if(o) a->off = o;
		uint32_t * l = o ? realloc(a->len, cap * sizeof(*l)) : NULL;
		if(!l) return false;
		a->len = l;
		s->cap = cap;
	}
	a->off[a->n] = off;
	a->len[a->n++] = len;
	return true;
}

/* a chunk id of the video stream: "00dc", "00db" (the stream's number in two digits) */
static bool video_chunk(const scan_t * s, const uint8_t * id) {
	return id[0] == '0' + s->stream / 10 && id[1] == '0' + s->stream % 10 && id[2] == 'd' && (id[3] == 'c' || id[3] == 'b');
}

/* the headers between from and to: hdrl's avih, and in each strl list a stream's strh and strf */
static void headers(avir_t * a, scan_t * s, uint64_t from, uint64_t to, int depth) {
	uint8_t h[64];
	bool video = false;	/* this list is the first video stream's strl */
	for(uint64_t p = from; p + 8 <= to;) {
		if(!rd(a->fd, p, h, 8)) return;
		uint32_t len = le32(h + 4);
		uint64_t end = p + 8 + len + (len & 1);
		if(is(h, "LIST") && len >= 4 && depth < 3) {
			if(!rd(a->fd, p + 8, h, 4)) return;
			headers(a, s, p + 12, end < to ? end : to, depth + 1);
			if(is(h, "strl")) s->k++;
		} else if(is(h, "avih") && len >= 40 && rd(a->fd, p + 8, h, 40)) {
			s->us = le32(h);
			if(le32(h + 32) < 65536 && le32(h + 36) < 65536) {
				a->w = (int)le32(h + 32);
				a->h = (int)le32(h + 36);
			}
		} else if(is(h, "strh") && len >= 36 && rd(a->fd, p + 8, h, 36)) {
			if(is(h, "vids") && s->stream < 0) {
				s->stream = s->k;
				s->scale = le32(h + 20);
				s->rate = le32(h + 24);
				video = true;
			}
		} else if(is(h, "strf") && video && len >= 20 && rd(a->fd, p + 8, h, 20)) {	/* BITMAPINFOHEADER */
			int32_t w = (int32_t)le32(h + 4), ht = (int32_t)le32(h + 8);	/* a top-down picture: < 0 */
			a->w = w > 0 && w < 65536 ? w : 0;
			a->h = ht > -65536 && ht < 65536 ? (ht < 0 ? -ht : ht) : 0;
			memcpy(s->codec, h + 16, 4);
		}
		if(end <= p) return;
		p = end;
	}
}

/* idx1: offsets from the 'movi' fourcc (as camera/avi.c and most writers) or from the file's start */
static void index_read(avir_t * a, scan_t * s) {
	uint32_t n = (uint32_t)(s->idx_len / 16 > MAX_FRAMES ? MAX_FRAMES : s->idx_len / 16);
	uint8_t * t = n ? malloc((size_t)n * 16) : NULL;
	if(!t || !rd(a->fd, s->idx, t, (size_t)n * 16)) {
		free(t);
		return;
	}
	int64_t base = -1;
	for(uint32_t i = 0; i < n; i++) {
		const uint8_t * e = t + 16 * i;
		uint64_t off = le32(e + 8);
		uint32_t len = le32(e + 12);
		if(!video_chunk(s, e)) continue;
		if(base < 0) {	/* the first frame decides */
			uint8_t id[4];
			if(rd(a->fd, s->movi + off, id, 4) && is(id, (const char *)e)) base = (int64_t)s->movi;
			else if(rd(a->fd, off, id, 4) && is(id, (const char *)e)) base = 0;
			else break;
		}
		off += (uint64_t)base + 8;
		if(len > MAX_FRAME_LEN || off + len > s->size || !add(a, s, off, len)) break;	/* the rest is cut off */
	}
	free(t);
}

/* no usable index: the chunks of movi one after another */
static void movi_walk(avir_t * a, scan_t * s) {
	uint8_t h[12];
	for(uint64_t p = s->movi + 4; p + 8 <= s->movi_end;) {
		if(!rd(a->fd, p, h, 8)) return;
		uint32_t len = le32(h + 4);
		if(is(h, "LIST")) {	/* 'rec ' groups: their chunks follow */
			p += 12;
			continue;
		}
		if(is(h, "idx1")) return;
		for(int i = 0; i < 4; i++)
			if(h[i] < 0x20 || h[i] > 0x7e) return;	/* not a chunk id: the recording stopped here */
		if(video_chunk(s, h)) {
			if(len > MAX_FRAME_LEN || p + 8 + len > s->size || !add(a, s, p + 8, len)) return;
		}
		p += 8 + (uint64_t)len + (len & 1);
	}
}

int avir_open(avir_t * a, const char * path) {
	uint8_t h[12];
	struct stat st;
	scan_t s = {.stream = -1};
	memset(a, 0, sizeof(*a));
	a->fd = open(path, O_RDONLY | O_CLOEXEC);
	if(a->fd < 0) return -1;
	if(fstat(a->fd, &st) || !rd(a->fd, 0, h, 12) || !is(h, "RIFF") || !is(h + 8, "AVI ")) goto bad;
	s.size = (uint64_t)st.st_size;
	/* the top level: the RIFF size may be 0 (a recording cut short), the file's size bounds the walk */
	for(uint64_t p = 12; p + 8 <= s.size;) {
		if(!rd(a->fd, p, h, 12)) break;
		uint32_t len = le32(h + 4);
		uint64_t end = p + 8 + len + (len & 1);
		if(is(h, "LIST") && is(h + 8, "hdrl")) {
			headers(a, &s, p + 12, end < s.size ? end : s.size, 0);
		} else if(is(h, "LIST") && is(h + 8, "movi")) {
			s.movi = p + 8;
			s.movi_end = len >= 4 && end <= s.size ? p + 8 + len : s.size;
			if(len < 4 || end > s.size) break;	/* unfinished: nothing after it */
		} else if(is(h, "idx1")) {
			s.idx = p + 8;
			s.idx_len = end <= s.size ? len : s.size - s.idx;
		}
		if(end <= p) break;
		p = end;
	}
	if(s.stream < 0 || !s.movi) goto bad;
	if(!mjpeg(s.codec)) {	/* MPEG-4, H.264 ...: no decoder here */
		avir_close(a);
		return -2;
	}
	if(s.idx_len >= 16) index_read(a, &s);
	if(!a->n) movi_walk(a, &s);
	if(!a->n) goto bad;
	a->fps = s.scale && s.rate ? (double)s.rate / s.scale : s.us ? 1e6 / s.us : 10;
	if(a->fps < 1 || a->fps > 120) a->fps = 10;
	return 0;
bad:
	avir_close(a);
	return -1;
}

int avir_read(avir_t * a, uint32_t i, const uint8_t ** data, size_t * len) {
	if(i >= a->n) return -1;
	*len = a->len[i];
	if(*len > a->cap) {
		uint8_t * b = realloc(a->buf, *len);
		if(!b) return -1;
		a->buf = b;
		a->cap = *len;
	}
	*data = a->buf;
	return !*len || rd(a->fd, a->off[i], a->buf, *len) ? 0 : -1;
}

void avir_close(avir_t * a) {
	if(a->fd >= 0) close(a->fd);
	free(a->off);
	free(a->len);
	free(a->buf);
	memset(a, 0, sizeof(*a));
	a->fd = -1;
}
