/* SPDX-License-Identifier: MIT */
/* Gallery: `e72shell --gallery`, the camera's photos (Images/, .jpg) and videos (Videos/, .avi) in one list, newest
 * first, by days; a full-screen program like the camera (fsapp.c). The folders are on /data when the card's data
 * partition is mounted there, else on /card (fsapp_media_dir).
 *
 * The list has four views; V (or Menu -> View) goes to the next one, the last one is kept in
 * ~/.config/e72shell/gallery.conf ("view=N"):
 *   details  the chosen file large (192 x 144, black bands for another shape), beside it its time, picture and file
 *            size, exposure, ISO, flash (a video: its length and frame rate); under it a strip of 5 thumbnails, the
 *            chosen one framed in the middle, a line between two days; the day on the top line (the first start)
 *            Left / Right: previous / next   Up / Down: the first file of the day before / after
 *   grid     3 thumbnails across (100 x 75), the chosen one's time, sizes, ISO on the bottom line
 *   small    5 across (60 x 45), the chosen one's time and sizes on the top line
 *   list     5 rows: a small thumbnail (48 x 36), the name, the time, sizes (a video: its length)
 *            grid, small, list: a header row before each day ("Today, 10 December", its files' count at the right),
 *            each day from a new row; Left / Right: previous / next (over the days)   Up / Down: the row above /
 *            below (the nearest column, a short row: its last)
 *   in each  centre / Enter: open   V: next view   Menu: delete, info, view   D, C, Backspace: delete (Y confirms)
 *            Esc (left soft key), End: close
 *   photo    fitted to the screen  Left / Right: previous / next   Up, Z: zoom in (x2, x4)   X: zoom out
 *                                  zoomed: the arrows move the picture   centre: info   Esc: back (zoomed: to x1)
 *   video    the first frame       centre: play / pause   Left / Right: 5 s back / on   Esc: back
 *   (back from a photo or video: the same view and file)
 *
 * Pictures are decoded by jdec.c (TJpgDec) at the size the screen needs, never the full 5 Mpix, in a worker thread
 * (lower priority): the photo on the screen (or the details view's picture) first, then the chosen file's thumbnail
 * and the ones in view, then those around them and a neighbour photo, then the rest for the cache
 * (~/.cache/e72shell/thumbs: one file per photo or video, checked by size and time, with what is shown about it:
 * the picture's size, exposure, ISO, a video's length; so the next start is quick). The smaller thumbnails of the
 * small grid, list and strip are made once per file from the 100 x 75 ones. Videos (avir.c) play in the main thread
 * at the file's frame rate, skipping frames when decoding falls behind; the worker waits meanwhile. LVGL is used
 * from the main thread only, and a label or style is set only when it changes (each set redraws). */
#include "../shell.h"
#include "../fsapp.h"
#include "avir.h"
#include "jdec.h"
#include "layout.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define TOP_H 18
#define BOT_H 16
#define AREA_H (SCR_H - TOP_H - BOT_H)	/* the list views' rows between the bars: 206 */
#define HEAD_H 16		/* a day's header */
#define TW 100			/* a thumbnail, 4:3 */
#define TH 75
#define PW 192			/* the details view's picture, 4:3 */
#define PH 144
#define STRIP 5			/* the details view's thumbnails, the chosen one in the middle */
#define ST_Y (4 + PH + 8)	/* the strip in the view (the screen's y - TOP_H) */
#define INFO_X (4 + PW + 8)	/* the details view's column */
#define KEEP_ITEMS 40		/* thumbnails kept in memory: files before and after the view */
#define KEEP_SMALL 15		/* the smaller ones made from them (quick to make again) */
#define NFIT 3			/* fitted photos kept: the one shown and its neighbours */
#define NPREV 3			/* the details view's pictures kept: the one shown and the last ones before */
#define OSD_MS 2500		/* the bars over a photo or video after a key */
#define CACHE_MAGIC 0x55473745u	/* "E7GU" (with the facts; "E7GT" files are made again) */
#define E_CODEC (-100)		/* a video that is not Motion JPEG */
#define C_LINE lv_color_hex(0x1d498b)	/* the day headers' line, the strip's day marks: the accent, dimmed */
#define SEP " \xc2\xb7 "	/* " · " */
#define TIMES "\xc3\x97"	/* "×" */

/* ---------- the list ---------- */

enum { TS_NONE, TS_OK, TS_BAD };	/* a thumbnail: not made yet, in the cache file, the file cannot be shown */

/* what the thumbnail job learns about a file (kept in its cache file too); 0: not known */
typedef struct {
	int32_t iw, ih;		/* the picture's size, a video's frames' */
	int32_t vlen;		/* a video's length in s, -1: not known yet */
	int32_t iso, flash;	/* Exif: ISO, the Flash value + 1 (bit 0 of the value: fired) */
	float exp_s, fps;	/* Exif: the exposure time in s; a video's frame rate */
} facts_t;

typedef struct {
	char path[320];
	uint16_t noff;		/* the name in path */
	bool video;
	int64_t size, mtime;	/* with the name, the cache key */
	char key[16];		/* YYYYMMDDhhmmss: the order */
	int day;		/* key's date as days since 1970 (layout.c): the day headers */
	uint32_t id;
	uint32_t * thumb;	/* TW x TH in memory, or NULL */
	uint32_t * small;	/* the thumbnail at the view's smaller size (sm_w x sm_h), made from it, or NULL */
	uint8_t state;		/* TS_* */
	bool pend;		/* the worker has it */
	int err;		/* TS_BAD: why */
	facts_t f;
} item_t;

static item_t * items;
static int nitems, nphotos, nvideos, sel;
static uint32_t next_id = 1;
static char cache_dir[256];
static int g_today;		/* the day the list was read on */

static const char * name(const item_t * it) { return it->path + it->noff; }

static int digits(const char * s, int n) {
	int v = 0;
	while(n-- > 0) v = v * 10 + *s++ - '0';
	return v;
}

/* IMG_20261210_101400.jpg, VID_...: the time in the name */
static bool name_key(const char * n, char * key) {
	const char * u = strchr(n, '_');
	if(!u || u - n > 8) return false;
	u++;
	for(int i = 0; i < 15; i++)
		if(i == 8 ? u[i] != '_' : u[i] < '0' || u[i] > '9') return false;
	int m = digits(u + 4, 2), d = digits(u + 6, 2);
	if(m < 1 || m > 12 || d < 1 || d > 31) return false;	/* not a date: the file's time */
	memcpy(key, u, 8);
	memcpy(key + 8, u + 9, 6);
	key[14] = 0;
	return true;
}

/* the day of a key "YYYYMMDD..." */
static int key_day(const char * k) { return glay_days(digits(k, 4), digits(k + 4, 2), digits(k + 6, 2)); }

static int today(void) {
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	return glay_days(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static bool ext_is(const char * n, const char * a, const char * b) {
	const char * d = strrchr(n, '.');
	return d && (!strcasecmp(d + 1, a) || (b && !strcasecmp(d + 1, b)));
}

static int item_cmp(const void * a, const void * b) {
	const item_t * x = a, * y = b;
	int c = strcmp(y->key, x->key);
	return c ? c : strcmp(name(y), name(x));
}

/* both folders, newest first (the time in the name, else the file's, local time); ok[d]: folder d could be read */
static item_t * scan(int * n, bool ok[2]) {
	const char * const dirs[2] = {fsapp_media_dir(false), fsapp_media_dir(true)};	/* /data or /card */
	item_t * v = NULL;
	int cap = 0;
	bool full = false;	/* no memory for more: the list so far, the other folder not read (not pruned) */
	*n = 0;
	g_today = today();
	for(int d = 0; d < 2; d++) {
		DIR * dir = full ? NULL : opendir(dirs[d]);
		struct dirent * e;
		ok[d] = dir != NULL;
		while(dir && (e = readdir(dir))) {
			bool photo = ext_is(e->d_name, "jpg", "jpeg"), video = ext_is(e->d_name, "avi", NULL);
			struct stat st;
			if((!photo && !video) || e->d_name[0] == '.' || strlen(e->d_name) > 200) continue;
			if(*n == cap) {	/* cap grows only with the block: v[*n] must stay inside it */
				int c = cap ? cap * 2 : 64;
				item_t * m = realloc(v, sizeof(*v) * (size_t)c);
				if(!m) {
					full = true;
					break;
				}
				v = m;
				cap = c;
			}
			item_t * it = &v[*n];
			memset(it, 0, sizeof(*it));
			snprintf(it->path, sizeof(it->path), "%s/%s", dirs[d], e->d_name);
			if(stat(it->path, &st) || !S_ISREG(st.st_mode)) continue;
			it->noff = (uint16_t)(strlen(dirs[d]) + 1);
			it->video = video;
			it->size = st.st_size;
			it->mtime = st.st_mtime;
			if(!name_key(e->d_name, it->key)) {
				struct tm tm;
				time_t t = st.st_mtime;
				localtime_r(&t, &tm);
				strftime(it->key, sizeof(it->key), "%Y%m%d%H%M%S", &tm);
			}
			it->day = key_day(it->key);
			it->f.vlen = -1;
			it->id = next_id++;
			(*n)++;
		}
		if(dir) closedir(dir);
	}
	if(*n) qsort(v, (size_t)*n, sizeof(*v), item_cmp);
	return v;
}

static void count(void) {
	nphotos = nvideos = 0;
	for(int i = 0; i < nitems; i++) items[i].video ? nvideos++ : nphotos++;
}

static int find_id(uint32_t id) {
	for(int i = 0; i < nitems; i++)
		if(items[i].id == id) return i;
	return -1;
}

/* an item's pixels leave the memory (the thumbnail comes back from its cache file when wanted) */
static void pixels_free(item_t * it) {
	free(it->thumb);
	free(it->small);
	it->thumb = it->small = NULL;
}

/* ---------- the thumbnail cache: <cache_dir>/<folder>_<name>.thm ---------- */

typedef struct {
	uint32_t magic;
	uint16_t w, h;
	int64_t size, mtime;	/* the source file's: an older thumbnail does not match */
	int32_t err;		/* 0: the pixels follow; < 0: the file cannot be shown */
	facts_t f;
} thumb_hdr_t;

static void cache_init(void) {
	const char * h = getenv("HOME");
	char p[256];
	snprintf(p, sizeof(p), "%s/.cache", h ? h : "/root");
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/.cache/e72shell", h ? h : "/root");
	mkdir(p, 0755);
	snprintf(cache_dir, sizeof(cache_dir), "%s/.cache/e72shell/thumbs", h ? h : "/root");
	if(mkdir(cache_dir, 0755) && errno != EEXIST) cache_dir[0] = 0;	/* no cache: everything is decoded each time */
}

static bool cache_path(const char * path, char * out, size_t n) {
	const char * s = strrchr(path, '/'), * d = s;
	if(!cache_dir[0] || !s) return false;
	while(d > path && d[-1] != '/') d--;
	return snprintf(out, n, "%s/%.*s_%s.thm", cache_dir, (int)(s - d), d, s + 1) < (int)n;
}

/* the thumbnails of files that are gone (the folders that could be read only: no card, no pruning) */
static void cache_prune(const bool ok[2]) {
	const char * const dirs[2] = {fsapp_media_dir(false), fsapp_media_dir(true)};	/* /data or /card */
	DIR * dir = cache_dir[0] ? opendir(cache_dir) : NULL;
	struct dirent * e;
	while(dir && (e = readdir(dir))) {
		size_t l = strlen(e->d_name);
		if(l < 5 || strcmp(e->d_name + l - 4, ".thm")) continue;
		for(int d = 0; d < 2; d++) {
			const char * base = strrchr(dirs[d], '/') + 1;
			size_t bl = strlen(base);
			char p[320], c[320];
			if(!ok[d] || strncmp(e->d_name, base, bl) || e->d_name[bl] != '_') continue;
			if(snprintf(p, sizeof(p), "%s/%.*s", dirs[d], (int)(l - bl - 5), e->d_name + bl + 1) >= (int)sizeof(p))
				continue;
			if(access(p, F_OK) && snprintf(c, sizeof(c), "%s/%s", cache_dir, e->d_name) < (int)sizeof(c)) unlink(c);
		}
	}
	if(dir) closedir(dir);
}

/* ---------- the worker ---------- */

/* a thumbnail, a photo fitted to the screen, a photo for a zoom, the details view's picture */
enum { J_NONE, J_THUMB, J_FIT, J_ZOOM, J_PREV };
/* who wants it: the screen (the photo, the details picture), the list's view and around it, a neighbour photo, the
 * cache only */
enum { Q_VIEW, Q_GRID, Q_NEAR, Q_REST };
enum { M_LIST, M_PHOTO, M_VIDEO };	/* the screen: the list (in one of the views), a photo, a video */
enum { V_DETAILS, V_GRID, V_SMALL, V_LIST, V_N };
static int mode, view;

typedef struct {
	int kind, q;
	uint32_t id, gen;
	char path[320];
	bool video, keep;	/* a thumbnail: keep the pixels (else the cache file only) */
	bool prev;		/* a thumbnail: when it has to decode, the details view's picture too */
	int64_t size, mtime;
	int level;		/* J_ZOOM: x2 (1), x4 (2) */
} job_t;

typedef struct {
	int kind, q;
	uint32_t id, gen;
	uint32_t * px;		/* a thumbnail, the fitted photo, the photo for the zoom */
	uint32_t * ppx;		/* the details view's picture, PW x PH */
	int w, h, err, level;
	bool keep;
	facts_t f;
	jdec_info_t info;
} result_t;

static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;	/* the items' worker fields, the requests, the results */
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t worker_th;
static bool worker_on, w_quit, w_pause;
static volatile int w_abort;	/* the job running gives up */
static int w_kind, w_q, w_level;	/* the job running */
static uint32_t w_id;
static result_t res[32];
static int nres;
static int wake[2] = {-1, -1};	/* the worker -> the main loop */
static int g_first, g_last = -1, g_sel;	/* the list's view: the items on the screen, the chosen one (the worker's too) */
static uint32_t g_prev_id;	/* its thumbnail job makes the details view's picture too (0: none) */
static job_t want_view, want_near;	/* kind J_NONE: nothing wanted */
static uint32_t view_gen, view_taken, near_gen, near_taken;

/* the largest 1/2^s of iw x ih that still covers tw x th */
static int scale_for(int iw, int ih, int tw, int th) {
	int s = 3;
	while(s > 0 && (iw >> s < tw || ih >> s < th)) s--;
	return s;
}

/* iw x ih fitted into bw x bh, the aspect kept */
static void fit_into(int iw, int ih, int bw, int bh, int * fw, int * fh) {
	if((int64_t)iw * bh >= (int64_t)ih * bw) {
		*fw = bw;
		*fh = (int)((int64_t)ih * bw / iw);
	} else {
		*fh = bh;
		*fw = (int)((int64_t)iw * bh / ih);
	}
	if(*fw < 1) *fw = 1;
	if(*fh < 1) *fh = 1;
}

/* iw x ih fitted into the screen */
static void fit_size(int iw, int ih, int * fw, int * fh) { fit_into(iw, ih, SCR_W, SCR_H, fw, fh); }

/* a decoded picture (w x h): its middle 4:3 part as a TW x TH thumbnail */
static uint32_t * crop_thumb(const uint32_t * px, int w, int h, int * err) {
	int cw = w, ch = h;
	if((int64_t)w * 3 > (int64_t)h * 4) cw = h * 4 / 3 > 0 ? h * 4 / 3 : 1;
	else ch = w * 3 / 4 > 0 ? w * 3 / 4 : 1;
	uint32_t * t = malloc(TW * TH * 4);
	if(t) jdec_resize(px, w, h, w, (w - cw) / 2, (h - ch) / 2, cw, ch, t, TW, TH, TW);
	else *err = JDEC_ETOOBIG;
	return t;
}

/* a decoded picture (w x h) whole, fw x fh in the middle of a black PW x PH: the details view's picture */
static uint32_t * boxed(const uint32_t * px, int w, int h, int fw, int fh, int * err) {
	uint32_t * b = malloc(PW * PH * 4);
	if(!b) {
		*err = JDEC_ETOOBIG;
		return NULL;
	}
	for(int p = 0; p < PW * PH; p++) b[p] = 0xff000000u;
	jdec_resize(px, w, h, w, 0, 0, w, h, b + (PH - fh) / 2 * PW + (PW - fw) / 2, fw, fh, PW);
	return b;
}

/* src (iw x ih) decoded once, at the scale the larger of the two needs: the thumbnail (thumb), the details view's
 * picture (prev) */
static void pictures(const jdec_src_t * src, int iw, int ih, bool thumb, bool prev, result_t * r) {
	int cw = iw, ch = ih, fw, fh, w, h, s = 3;
	if((int64_t)iw * 3 > (int64_t)ih * 4) cw = ih * 4 / 3;
	else ch = iw * 3 / 4;
	fit_into(iw, ih, PW, PH, &fw, &fh);
	if(thumb) s = scale_for(cw > 0 ? cw : 1, ch > 0 ? ch : 1, TW, TH);
	if(prev && scale_for(iw, ih, fw, fh) < s) s = scale_for(iw, ih, fw, fh);
	uint32_t * px = jdec_load(src, s, &w, &h, &r->err, &w_abort);
	if(!px) return;
	if(r->err == JDEC_EDAMAGED) r->err = 0;	/* the part there is */
	if(thumb) r->px = crop_thumb(px, w, h, &r->err);
	if(prev) r->ppx = boxed(px, w, h, fw, fh, &r->err);
	free(px);
}

/* a photo: its size and Exif, the pictures asked for */
static void photo_pictures(const job_t * j, bool thumb, bool prev, result_t * r) {
	jdec_src_t src = {.path = j->path};
	jdec_info_t in;
	r->err = jdec_info(&src, &in);
	r->f.iw = in.w;
	r->f.ih = in.h;
	r->f.exp_s = (float)in.exposure_s;
	r->f.iso = in.iso;
	r->f.flash = in.flash;
	if(!r->err) pictures(&src, in.w, in.h, thumb, prev, r);
}

/* a video: its length and rate, the pictures of its first frame that can be decoded */
static void video_pictures(const job_t * j, bool thumb, bool prev, result_t * r) {
	avir_t a;
	int e = avir_open(&a, j->path);
	if(e) {
		r->err = e == -2 ? E_CODEC : JDEC_EDAMAGED;
		return;
	}
	r->f.vlen = (int)(a.n / a.fps + 0.5);
	r->f.fps = (float)a.fps;
	r->err = JDEC_EDAMAGED;
	for(uint32_t i = 0; i < a.n && i < 8 && !r->px && !r->ppx && r->err != JDEC_EABORT; i++) {
		const uint8_t * d;
		size_t n;
		jdec_info_t in;
		if(avir_read(&a, i, &d, &n) || !n) continue;
		jdec_src_t src = {.data = d, .len = n};
		if((r->err = jdec_info(&src, &in))) continue;
		r->f.iw = in.w;
		r->f.ih = in.h;
		pictures(&src, in.w, in.h, thumb, prev, r);
	}
	avir_close(&a);
}

/* only lasting answers go to the cache: not "cannot read now" or "no memory now" */
static bool lasting(int err) { return err != JDEC_EOPEN && err != JDEC_ETOOBIG && err != JDEC_EABORT; }

static bool cache_read(const char * cp, const job_t * j, result_t * r) {
	thumb_hdr_t h;
	FILE * f = fopen(cp, "rb");
	bool ok = f && fread(&h, sizeof(h), 1, f) == 1 && h.magic == CACHE_MAGIC && h.w == TW && h.h == TH &&
	          h.size == j->size && h.mtime == j->mtime;
	if(ok && !h.err && j->keep) {
		r->px = malloc(TW * TH * 4);
		ok = r->px && fread(r->px, 4, TW * TH, f) == TW * TH;
		if(!ok) {
			free(r->px);
			r->px = NULL;
		}
	}
	if(f) fclose(f);
	if(ok) {
		r->err = h.err;
		r->f = h.f;
	}
	return ok;
}

static void cache_write(const char * cp, const job_t * j, const result_t * r) {
	char tmp[600];
	thumb_hdr_t h = {CACHE_MAGIC, TW, TH, j->size, j->mtime, r->px ? 0 : r->err, r->f};
	if(snprintf(tmp, sizeof(tmp), "%s.tmp", cp) >= (int)sizeof(tmp)) return;
	FILE * f = fopen(tmp, "wb");
	if(!f) return;
	bool ok = fwrite(&h, sizeof(h), 1, f) == 1 && (!r->px || fwrite(r->px, 4, TW * TH, f) == TW * TH);
	if(fclose(f) || !ok || rename(tmp, cp)) unlink(tmp);
}

/* the thumbnail and the facts: from the cache file, else decoded (with the details view's picture when asked: the
 * same decoding; from the cache file that picture comes with a J_PREV job) */
static void thumb_job(const job_t * j, result_t * r) {
	char cp[600];
	bool cached = cache_path(j->path, cp, sizeof(cp));
	if(cached && cache_read(cp, j, r)) return;
	if(j->video) video_pictures(j, true, j->prev, r);
	else photo_pictures(j, true, j->prev, r);
	if(cached && (r->px || lasting(r->err))) cache_write(cp, j, r);
	if(!j->keep) {
		free(r->px);
		r->px = NULL;
	}
}

/* the details view's picture */
static void prev_job(const job_t * j, result_t * r) {
	if(j->video) video_pictures(j, false, true, r);
	else photo_pictures(j, false, true, r);
}

/* a photo for the screen: fitted (J_FIT), or at the scale a zoom needs (J_ZOOM) */
static void view_job(const job_t * j, result_t * r) {
	jdec_src_t src = {.path = j->path};
	int fw, fh, w, h;
	r->err = jdec_info(&src, &r->info);
	r->f.iw = r->info.w;
	r->f.ih = r->info.h;
	if(r->err) return;
	fit_size(r->f.iw, r->f.ih, &fw, &fh);
	int s = scale_for(r->f.iw, r->f.ih, fw << j->level, fh << j->level);
	uint32_t * px = jdec_load(&src, s, &w, &h, &r->err, &w_abort);
	if(!px) return;
	if(j->kind == J_ZOOM) {
		r->px = px;
		r->w = w;
		r->h = h;
		return;
	}
	r->px = malloc((size_t)fw * fh * 4);
	if(r->px) jdec_resize(px, w, h, w, 0, 0, w, h, r->px, fw, fh, fw);
	else r->err = JDEC_ETOOBIG;
	r->w = fw;
	r->h = fh;
	free(px);
}

static void job_from(job_t * j, const item_t * it, int kind, int q) {
	memset(j, 0, sizeof(*j));
	j->kind = kind;
	j->q = q;
	j->id = it->id;
	memcpy(j->path, it->path, sizeof(j->path));
	j->video = it->video;
	j->size = it->size;
	j->mtime = it->mtime;
}

/* the next job (mx held): the photo or details picture on the screen, the chosen file's thumbnail and the ones in
 * view, those around them (glay_order), a neighbour photo, the cache files of the rest */
static bool pick(job_t * j) {
	if(want_view.kind && view_taken != view_gen) {
		*j = want_view;
		j->gen = view_taken = view_gen;
		return true;
	}
	for(int k = 0; k < 1 + (g_last - g_first + 1) + 2 * KEEP_ITEMS; k++) {
		int i = glay_order(k, g_sel, g_first, g_last);
		if(i < 0 || i >= nitems) continue;
		item_t * it = &items[i];
		if(it->thumb || it->pend || it->state == TS_BAD) continue;
		job_from(j, it, J_THUMB, Q_GRID);
		j->keep = it->pend = true;
		j->prev = it->id == g_prev_id;
		return true;
	}
	if(want_near.kind && near_taken != near_gen) {
		*j = want_near;
		j->gen = near_taken = near_gen;
		return true;
	}
	for(int i = 0; i < nitems; i++) {
		item_t * it = &items[i];
		if(it->state != TS_NONE || it->pend) continue;
		job_from(j, it, J_THUMB, Q_REST);
		it->pend = true;
		return true;
	}
	return false;
}

static void * worker(void * arg) {
	(void)arg;
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);	/* the keys and a playing video first */
	pthread_mutex_lock(&mx);
	while(!w_quit) {
		job_t j;
		result_t r;
		if(w_pause || nres == (int)(sizeof(res) / sizeof(res[0])) || !pick(&j)) {
			pthread_cond_wait(&cv, &mx);
			continue;
		}
		w_kind = j.kind;
		w_q = j.q;
		w_level = j.level;
		w_id = j.id;
		w_abort = 0;
		pthread_mutex_unlock(&mx);
		memset(&r, 0, sizeof(r));
		r.kind = j.kind;
		r.q = j.q;
		r.id = j.id;
		r.gen = j.gen;
		r.level = j.level;
		r.keep = j.keep;
		r.f.vlen = -1;
		if(j.kind == J_THUMB) thumb_job(&j, &r);
		else if(j.kind == J_PREV) prev_job(&j, &r);
		else view_job(&j, &r);
		pthread_mutex_lock(&mx);
		w_kind = J_NONE;
		if(j.kind == J_THUMB && find_id(j.id) < 0) {	/* deleted meanwhile: no thumbnail left behind */
			char cp[600];
			if(cache_path(j.path, cp, sizeof(cp))) unlink(cp);
		}
		if(r.err == JDEC_EABORT) {	/* again when it is still wanted */
			free(r.px);
			free(r.ppx);
			int i = j.kind == J_THUMB ? find_id(j.id) : -1;
			if(i >= 0) items[i].pend = false;
			if(j.q == Q_VIEW && j.gen == view_gen) view_taken = view_gen - 1;
			if(j.q == Q_NEAR && j.gen == near_gen) near_taken = near_gen - 1;
			continue;
		}
		res[nres++] = r;
		if(write(wake[1], "", 1) < 0) {}
	}
	pthread_mutex_unlock(&mx);
	return NULL;
}

/* the job running is a thumbnail on the screen (mx held): the details view's picture lets it finish, it is shown too
 * and done soon; one for further ahead (the worker's prefetch) gives up and comes again later */
static bool thumb_on_screen(void) {
	int i = w_kind == J_THUMB && w_q == Q_GRID ? find_id(w_id) : -1;
	return i >= 0 && i >= g_first && i <= g_last;
}

/* the screen wants this (kind J_NONE: nothing); the job running gives up unless it makes the same (or it is a
 * thumbnail on the screen and the details view's picture is wanted) */
static void want(job_t * j, int kind, const item_t * it, int level) {
	pthread_mutex_lock(&mx);
	if(kind == J_NONE) {
		/* the details view's picture no longer wanted (another file chosen, waiting for its thumbnail; another
		 * view): its decoding stops, the chosen file's thumbnail comes first */
		if(j == &want_view && j->kind == J_PREV && w_kind == J_PREV) w_abort = 1;
		j->kind = J_NONE;
	} else {
		int q = j == &want_view ? Q_VIEW : Q_NEAR;
		job_from(j, it, kind, q);
		j->level = level;
		/* a job told to give up is not the same: the decoder may have seen the flag, and only a new gen asks again */
		bool same = !w_abort && w_kind == kind && w_id == it->id &&
		            (kind == J_FIT || (w_q == q && w_level == level));
		if(q == Q_VIEW) {
			if(same) view_taken = ++view_gen;	/* the one running (a neighbour made ahead) will do */
			else view_gen++;
			if(!same && w_kind != J_NONE && !(kind == J_PREV && thumb_on_screen())) w_abort = 1;
		} else if(!same) {
			near_gen++;
		}
	}
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mx);
}

static void worker_pause(bool on) {
	pthread_mutex_lock(&mx);
	w_pause = on;
	if(on && w_kind != J_NONE) w_abort = 1;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mx);
}

/* the list's view: items first .. last on the screen (last < first: none); the pixels far from it leave the memory
 * (the cells showing them are drawn again or hidden before LVGL draws: the list is drawn next, or not on the screen) */
static void set_window(int first, int last) {
	pthread_mutex_lock(&mx);
	g_first = first;
	g_last = last;
	g_sel = sel;
	g_prev_id = mode == M_LIST && view == V_DETAILS && nitems ? items[sel].id : 0;
	for(int i = 0; i < nitems; i++) {
		item_t * it = &items[i];
		if(i < first - KEEP_ITEMS || i > last + KEEP_ITEMS) {
			pixels_free(it);
		} else if(it->small && (i < first - KEEP_SMALL || i > last + KEEP_SMALL)) {
			free(it->small);
			it->small = NULL;
		}
	}
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mx);
}

/* ---------- the screen ---------- */

/* a thumbnail on the screen: in a view's rows or the details view's strip; the canvas shows the item's own pixels
 * (no copy): a cell is drawn again whenever the pixels it shows may have gone */
struct cell {
	lv_obj_t * box;		/* the thumbnail's place, in the placeholder's colour */
	lv_obj_t * cv, * icon, * badge;
	lv_obj_t * name, * line;	/* the list view's two lines */
	uint32_t id;		/* the item drawn, 0: none (after a delete its index and freed pixels' address return) */
	const uint32_t * drawn;	/* the pixels the canvas shows */
	int look;		/* the placeholder drawn: TS_* + 1, 0 = a thumbnail */
	bool used;		/* in this drawing */
};

/* a day's header: its name, a line, its files' count */
struct head {
	lv_obj_t * box, * text, * count, * line;
	int day, n, today;	/* drawn: the day, the count, the day it was named on */
	bool used;
};

/* the views; the pools hold the most one screen can show (the PC tests of layout.c check it) */
static struct view {
	int cols, row_h;	/* the layout */
	int tw, th;		/* its thumbnails */
	int x0, pitch, ty;	/* the first column's x, the columns' pitch, a thumbnail's y in its row */
	int pad;		/* the frame around the chosen one */
	int ncell, nhead;
	struct cell * cells;
	struct head * heads;
	lv_obj_t * root, * sel;	/* the view (made when first shown); the frame (the list: the bar) of the chosen one */
} views[V_N] = {
	[V_DETAILS] = {.cols = 1, .row_h = 1, .tw = 56, .th = 42, .x0 = 4, .pitch = 64, .ty = ST_Y, .pad = 3},
	[V_GRID] = {.cols = 3, .row_h = 80, .tw = TW, .th = TH, .x0 = 4, .pitch = 106, .ty = 3, .pad = 3},
	[V_SMALL] = {.cols = 5, .row_h = 50, .tw = 60, .th = 45, .x0 = 2, .pitch = 64, .ty = 3, .pad = 2},
	[V_LIST] = {.cols = 1, .row_h = 40, .tw = 48, .th = 36, .x0 = 4, .pitch = 0, .ty = 2, .pad = 0},
};

static glay_t lay;		/* the current view's rows (the details view: the days only) */
static int g_scroll;		/* the rows' pixel at the top of the area */
static int sm_w, sm_h;		/* the items' smaller thumbnails' size */
static lv_obj_t * list_root, * g_left, * g_right, * g_bot, * g_empty;
static lv_obj_t * d_cv, * d_icon, * d_play, * d_time, * d_info, * d_div[STRIP - 1];
static uint32_t * d_buf;	/* PW x PH: the thumbnail scaled up, or the placeholder */
static uint32_t d_id;		/* the details picture drawn: the item and what the picture was made from: the */
static const uint32_t * d_src;	/* worker's picture (shown as it is), the thumbnail (scaled up into d_buf), NULL */
static bool d_ok;		/* (the placeholder); false: drawn again */
static lv_obj_t * view_root, * v_canvas, * v_top, * v_name, * v_pos, * v_bot, * v_hint, * v_msg, * v_zoom, * v_play;
static lv_obj_t * v_prog, * v_fill, * v_time;
static lv_obj_t * info_box, * info_l, * toast, * dlg, * dlg_q, * dlg_name;
static uint32_t * v_buf;	/* the photo or video frame, SCR_W x SCR_H */
static uint32_t osd_until, toast_until, zoom_until;
static bool info_on, asking;

/* LVGL redraws a label on every set, even of the same text or colour: set them only when they change */
static void label_text(lv_obj_t * l, const char * s) {
	const char * o = lv_label_get_text(l);
	if(!o || strcmp(o, s)) lv_label_set_text(l, s);
}

static void label_color(lv_obj_t * l, lv_color_t c) {
	if(!lv_color_eq(lv_obj_get_style_text_color(l, 0), c)) lv_obj_set_style_text_color(l, c, 0);
}

/* printf at the end of b */
static void add(char * b, size_t n, const char * fmt, ...) __attribute__((format(printf, 3, 4)));
static void add(char * b, size_t n, const char * fmt, ...) {
	size_t l = strlen(b);
	va_list ap;
	va_start(ap, fmt);
	if(l + 1 < n) vsnprintf(b + l, n - l, fmt, ap);
	va_end(ap);
}

static void show_toast(const char * fmt, ...) __attribute__((format(printf, 1, 2)));
static void show_toast(const char * fmt, ...) {
	char b[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	lv_label_set_text(toast, b);
	/* the list: over its bottom line (the keys, the chosen file's facts), not over the thumbnails and the chosen
	 * one's frame; a photo or video: above its bars */
	lv_obj_align(toast, LV_ALIGN_BOTTOM_MID, 0, mode == M_LIST ? 0 : -BOT_H - 28);
	lv_obj_set_hidden(toast, false);
	toast_until = fsapp_tick() + 2500;
}

static const char * err_text(int e) {
	switch(e) {
	case JDEC_EOPEN: return _("the file cannot be read");
	case JDEC_EFORMAT: return _("not a JPEG file");
	case JDEC_EPROGRESSIVE: return _("progressive JPEG is not supported");
	case JDEC_EUNSUPPORTED: return _("this kind of JPEG is not supported");
	case JDEC_EDAMAGED: return _("the file is damaged");
	case JDEC_ETOOBIG: return _("too large for the memory");
	case E_CODEC: return _("not a Motion JPEG video");
	}
	return "";
}

/* "2026-12-10 10:14:00" from the item's key */
static void when(const item_t * it, char * b, size_t n) {
	const char * k = it->key;
	snprintf(b, n, "%.4s-%.2s-%.2s %.2s:%.2s:%.2s", k, k + 4, k + 6, k + 8, k + 10, k + 12);
}

static void file_size(int64_t s, char * b, size_t n) {
	if(s >= 1000000) snprintf(b, n, _("%.1f MB"), s / 1e6);
	else snprintf(b, n, _("%d KB"), (int)((s + 999) / 1000));
}

/* "1/15 s", "2.0 s"; "" without one */
static void exposure_text(double e, char * b, size_t n) {
	b[0] = 0;
	if(e > 0 && e < 1) snprintf(b, n, _("1/%d s"), (int)lround(1 / e));
	else if(e >= 1) snprintf(b, n, _("%.1f s"), e);
}

/* the days' names from the catalog's parts (the Ukrainian month names are its genitive forms) */
static const char * month_name(int m) {
	const char * const n[12] = {_("January"), _("February"), _("March"), _("April"), _("May"), _("June"),
	                            _("July"), _("August"), _("September"), _("October"), _("November"), _("December")};
	return m >= 1 && m <= 12 ? n[m - 1] : "";
}

static const char * weekday_name(int w) {
	const char * const n[7] = {_("Mon"), _("Tue"), _("Wed"), _("Thu"), _("Fri"), _("Sat"), _("Sun")};
	return w >= 0 && w < 7 ? n[w] : "";
}

/* "Today, 10 December", "Yesterday, 9 December", "Mon, 8 December" (this week), "8 December", "8 December 2025" */
static void day_text(int day, char * b, size_t n) {
	int y, m, d;
	glay_civil(day, &y, &m, &d);
	switch(glay_day_kind(day, g_today)) {
	case GDAY_TODAY: snprintf(b, n, "%s, %d %s", _("Today"), d, month_name(m)); break;
	case GDAY_YESTERDAY: snprintf(b, n, "%s, %d %s", _("Yesterday"), d, month_name(m)); break;
	case GDAY_WEEK: snprintf(b, n, "%s, %d %s", weekday_name(glay_weekday(day)), d, month_name(m)); break;
	case GDAY_YEAR: snprintf(b, n, "%d %s", d, month_name(m)); break;
	default: snprintf(b, n, "%d %s %d", d, month_name(m), y);
	}
}

enum { INFO_ISO = 1, INFO_ERR = 2 };

/* the chosen file in one line, what is known of it so far: "18:05 · 2560×1920 · 880 KB · ISO 800", a video
 * "16:25 · ▶ 0:07 · 320×240 · 530 KB" */
static void info_line(const item_t * it, char * b, size_t n, int what) {
	char sz[24];
	const char * k = it->key;
	file_size(it->size, sz, sizeof(sz));
	snprintf(b, n, "%.2s:%.2s", k + 8, k + 10);
	if(it->video && it->f.vlen >= 0) add(b, n, SEP LV_SYMBOL_PLAY " %d:%02d", it->f.vlen / 60, it->f.vlen % 60);
	if(it->f.iw > 0) add(b, n, SEP "%d" TIMES "%d", it->f.iw, it->f.ih);
	add(b, n, SEP "%s", sz);
	if(what & INFO_ISO && !it->video && it->f.iso > 0) add(b, n, SEP "ISO %d", it->f.iso);
	if(what & INFO_ERR && it->state == TS_BAD) add(b, n, SEP LV_SYMBOL_WARNING " %s", err_text(it->err));
}

/* the details view's column under the time: the picture's size, the file's, how it was taken (a video: its length
 * and frame rate) */
static void details_facts(const item_t * it, char * b, size_t n) {
	char t[32];
	b[0] = 0;
	if(it->f.iw > 0) add(b, n, "%d" TIMES "%d\n", it->f.iw, it->f.ih);
	file_size(it->size, t, sizeof(t));
	add(b, n, "%s", t);
	if(it->state == TS_BAD) {
		add(b, n, "\n" LV_SYMBOL_WARNING " %s", err_text(it->err));
	} else if(it->video) {
		if(it->f.vlen >= 0) add(b, n, "\n" LV_SYMBOL_PLAY " %d:%02d", it->f.vlen / 60, it->f.vlen % 60);
		if(it->f.fps > 0) {
			add(b, n, "\n");
			add(b, n, _("%.1f fps"), it->f.fps);
		}
	} else {
		exposure_text(it->f.exp_s, t, sizeof(t));
		if(t[0]) add(b, n, "\n%s", t);
		if(it->f.iso > 0) add(b, n, "\nISO %d", it->f.iso);
		if(it->f.flash && (it->f.flash - 1) & 1) add(b, n, "%s" LV_SYMBOL_CHARGE, it->f.iso > 0 ? "   " : "\n");
	}
}

static const char * view_name(int v) {
	switch(v) {
	case V_GRID: return _("Grid");
	case V_SMALL: return _("Small grid");
	case V_LIST: return _("List");
	}
	return _("Details");
}

/* ~/.config/e72shell/gallery.conf: "view=N" */
static void conf_path(char * p, size_t n, const char * tail) {
	const char * h = getenv("HOME");
	snprintf(p, n, "%s/.config%s", h ? h : "/root", tail);
}

static void conf_load(void) {
	char p[256], line[64];
	int v;
	conf_path(p, sizeof(p), "/e72shell/gallery.conf");
	FILE * f = fopen(p, "r");
	while(f && fgets(line, sizeof(line), f))
		if(sscanf(line, "view=%d", &v) == 1 && v >= 0 && v < V_N) view = v;
	if(f) fclose(f);
}

static void conf_save(void) {
	char p[256], t[260];
	conf_path(p, sizeof(p), "");
	mkdir(p, 0755);
	conf_path(p, sizeof(p), "/e72shell");
	mkdir(p, 0755);
	conf_path(p, sizeof(p), "/e72shell/gallery.conf");
	snprintf(t, sizeof(t), "%s.tmp", p);
	FILE * f = fopen(t, "w");
	if(!f) return;
	fprintf(f, "view=%d\n", view);
	if(fclose(f) || rename(t, p)) unlink(t);
}

static lv_obj_t * bar(lv_obj_t * parent, int y, int h, lv_color_t c, lv_opa_t opa) {
	lv_obj_t * b = fsapp_box(parent, 0, y, SCR_W, h, opa);
	lv_obj_set_style_bg_color(b, c, 0);
	return b;
}

static void ui_build(void) {
	lv_obj_t * scr = lv_screen_active();
	lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
	lv_obj_set_scrollable(scr, false);
	/* the list: its bars; the views are made when first shown (view_build) */
	list_root = bar(scr, 0, SCR_H, C_BG, LV_OPA_COVER);
	g_empty = fsapp_label(list_root, font_14, C_TEXT);
	lv_obj_set_width(g_empty, SCR_W - 20);
	lv_obj_set_style_text_align(g_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_label_set_long_mode(g_empty, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_align(g_empty, LV_ALIGN_CENTER, 0, 0);
	lv_label_set_text_fmt(g_empty, "%s\n\n%s   %s", _("No photos or videos yet"), fsapp_media_dir(false),
	                      fsapp_media_dir(true));
	lv_obj_t * top = bar(list_root, 0, TOP_H, C_BAR, LV_OPA_COVER);
	g_left = fsapp_label(top, font_12, C_TEXT);
	lv_obj_align(g_left, LV_ALIGN_LEFT_MID, 4, 0);
	g_right = fsapp_label(top, font_12, C_TEXT);
	lv_obj_align(g_right, LV_ALIGN_RIGHT_MID, -4, 0);
	lv_obj_t * bot = bar(list_root, SCR_H - BOT_H, BOT_H, C_BAR, LV_OPA_COVER);
	g_bot = fsapp_label(bot, font_12, C_DIM);
	lv_obj_align(g_bot, LV_ALIGN_LEFT_MID, 4, 0);
	/* a photo or video */
	view_root = bar(scr, 0, SCR_H, lv_color_hex(0x000000), LV_OPA_COVER);
	v_buf = calloc(SCR_W * SCR_H, 4);
	v_canvas = lv_canvas_create(view_root);
	lv_canvas_set_buffer(v_canvas, v_buf, SCR_W, SCR_H, LV_COLOR_FORMAT_XRGB8888);
	lv_obj_set_pos(v_canvas, 0, 0);
	v_msg = fsapp_label(view_root, font_14, C_TEXT);
	lv_obj_set_width(v_msg, SCR_W - 30);
	lv_obj_set_style_text_align(v_msg, LV_TEXT_ALIGN_CENTER, 0);
	lv_label_set_long_mode(v_msg, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_align(v_msg, LV_ALIGN_CENTER, 0, 0);
	v_play = fsapp_label(view_root, font_24, lv_color_hex(0xffffff));
	lv_label_set_text(v_play, LV_SYMBOL_PLAY);
	lv_obj_set_style_bg_color(v_play, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(v_play, LV_OPA_50, 0);
	lv_obj_set_style_pad_hor(v_play, 18, 0);
	lv_obj_set_style_pad_ver(v_play, 12, 0);
	lv_obj_set_style_radius(v_play, LV_RADIUS_CIRCLE, 0);
	lv_obj_align(v_play, LV_ALIGN_CENTER, 0, 0);
	v_zoom = fsapp_label(view_root, font_14, lv_color_hex(0xffffff));
	lv_obj_set_style_bg_color(v_zoom, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(v_zoom, LV_OPA_60, 0);
	lv_obj_set_style_pad_hor(v_zoom, 6, 0);
	lv_obj_set_style_pad_ver(v_zoom, 2, 0);
	lv_obj_set_style_radius(v_zoom, 4, 0);
	lv_obj_align(v_zoom, LV_ALIGN_TOP_MID, 0, TOP_H + 6);
	v_top = bar(view_root, 0, TOP_H, lv_color_hex(0x000000), LV_OPA_60);
	v_name = fsapp_label(v_top, font_12, C_TEXT);
	lv_obj_align(v_name, LV_ALIGN_LEFT_MID, 4, 0);
	v_pos = fsapp_label(v_top, font_12, C_TEXT);
	lv_obj_align(v_pos, LV_ALIGN_RIGHT_MID, -4, 0);
	v_prog = fsapp_box(view_root, 0, SCR_H - BOT_H - 22, SCR_W, 22, LV_OPA_50);
	lv_obj_t * track = fsapp_box(v_prog, 8, 5, SCR_W - 16, 3, LV_OPA_COVER);
	lv_obj_set_style_bg_color(track, lv_color_hex(0x505860), 0);
	v_fill = fsapp_box(track, 0, 0, 0, 3, LV_OPA_COVER);
	lv_obj_set_style_bg_color(v_fill, C_ACCENT, 0);
	v_time = fsapp_label(v_prog, font_12, C_TEXT);
	lv_obj_align(v_time, LV_ALIGN_BOTTOM_RIGHT, -8, -1);
	v_bot = bar(view_root, SCR_H - BOT_H, BOT_H, lv_color_hex(0x000000), LV_OPA_60);
	v_hint = fsapp_label(v_bot, font_12, C_TEXT);
	lv_obj_align(v_hint, LV_ALIGN_LEFT_MID, 4, 0);
	lv_obj_set_hidden(view_root, true);
	/* over both */
	info_box = fsapp_box(scr, 0, 0, SCR_W, 10, LV_OPA_80);	/* over the bottom, as high as its lines */
	lv_obj_set_height(info_box, LV_SIZE_CONTENT);
	lv_obj_set_style_pad_all(info_box, 8, 0);
	lv_obj_align(info_box, LV_ALIGN_BOTTOM_MID, 0, -BOT_H);
	info_l = fsapp_label(info_box, font_14, C_TEXT);
	lv_obj_set_width(info_l, SCR_W - 16);
	lv_label_set_long_mode(info_l, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_set_style_text_line_space(info_l, 3, 0);
	lv_obj_set_hidden(info_box, true);
	dlg = fsapp_box(scr, 20, 70, SCR_W - 40, 100, LV_OPA_COVER);
	lv_obj_set_style_bg_color(dlg, C_BAR, 0);
	lv_obj_set_style_border_width(dlg, 1, 0);
	lv_obj_set_style_border_color(dlg, C_ACCENT, 0);
	lv_obj_set_style_radius(dlg, 6, 0);
	dlg_q = fsapp_label(dlg, font_14, C_TEXT);
	lv_obj_align(dlg_q, LV_ALIGN_TOP_MID, 0, 12);
	dlg_name = fsapp_label(dlg, font_12, C_DIM);
	lv_obj_align(dlg_name, LV_ALIGN_TOP_MID, 0, 38);
	lv_obj_t * keys = fsapp_label(dlg, font_12, C_TEXT);
	lv_label_set_text(keys, _("Y: delete      other keys: keep"));
	lv_obj_align(keys, LV_ALIGN_BOTTOM_MID, 0, -12);
	lv_obj_set_hidden(dlg, true);
	toast = fsapp_label(scr, font_14, lv_color_hex(0xffffff));
	lv_obj_set_style_bg_color(toast, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(toast, LV_OPA_70, 0);
	lv_obj_set_style_pad_hor(toast, 8, 0);
	lv_obj_set_style_pad_ver(toast, 3, 0);
	lv_obj_set_style_radius(toast, 4, 0);
	lv_obj_align(toast, LV_ALIGN_BOTTOM_MID, 0, -BOT_H - 28);
	lv_obj_set_hidden(toast, true);
}

/* ---------- the list's views ---------- */

static void cell_build(struct cell * c, const struct view * v, bool text) {
	c->box = fsapp_box(v->root, 0, 0, v->tw, v->th, LV_OPA_COVER);
	lv_obj_set_style_bg_color(c->box, C_BAR, 0);	/* the placeholder */
	c->cv = lv_canvas_create(c->box);
	lv_obj_set_pos(c->cv, 0, 0);
	lv_obj_set_hidden(c->cv, true);
	c->icon = fsapp_label(c->box, v->tw >= TW ? font_20 : font_14, C_DIM);
	lv_obj_center(c->icon);
	c->badge = fsapp_label(c->box, font_12, lv_color_hex(0xffffff));
	lv_obj_set_style_bg_color(c->badge, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(c->badge, LV_OPA_60, 0);
	lv_obj_set_style_pad_hor(c->badge, v->tw >= TW ? 4 : 3, 0);
	lv_obj_set_style_pad_ver(c->badge, 1, 0);
	lv_obj_set_style_radius(c->badge, 3, 0);
	lv_obj_align(c->badge, LV_ALIGN_BOTTOM_LEFT, v->tw >= TW ? 3 : 2, v->tw >= TW ? -3 : -2);
	lv_obj_set_hidden(c->badge, true);
	if(text) {	/* beside the thumbnail: the name, then the time, size ... */
		int x = v->x0 + v->tw + 8;
		c->name = fsapp_label(v->root, font_14, C_TEXT);
		c->line = fsapp_label(v->root, font_12, C_DIM);
		for(int k = 0; k < 2; k++) {
			lv_obj_t * l = k ? c->line : c->name;
			lv_obj_set_width(l, SCR_W - x - 4);
			lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
			lv_obj_set_x(l, x);
			lv_obj_set_hidden(l, true);
		}
	}
	lv_obj_set_hidden(c->box, true);
}

static void head_build(struct head * h, lv_obj_t * parent) {
	h->box = fsapp_box(parent, 0, 0, SCR_W, HEAD_H, LV_OPA_TRANSP);
	h->line = fsapp_box(h->box, 0, HEAD_H / 2, 0, 1, LV_OPA_COVER);
	lv_obj_set_style_bg_color(h->line, C_LINE, 0);
	h->text = fsapp_label(h->box, font_12, C_TEXT);
	lv_obj_set_pos(h->text, 4, 1);
	h->count = fsapp_label(h->box, font_12, C_DIM);
	lv_obj_align(h->count, LV_ALIGN_TOP_RIGHT, -4, 1);
	h->day = INT_MIN;
	h->n = -1;
	lv_obj_set_hidden(h->box, true);
}

/* the details view's picture and column (the strip's cells are made by view_build) */
static void details_build(struct view * v) {
	d_buf = malloc(PW * PH * 4);
	d_cv = lv_canvas_create(v->root);
	lv_obj_set_pos(d_cv, 4, 4);
	lv_obj_set_hidden(d_cv, !d_buf);
	d_icon = fsapp_label(v->root, font_24, C_DIM);
	lv_obj_set_width(d_icon, PW);
	lv_obj_set_style_text_align(d_icon, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_pos(d_icon, 4, 4 + PH / 2 - 14);
	d_play = fsapp_box(v->root, 4 + PW / 2 - 22, 4 + PH / 2 - 22, 44, 44, LV_OPA_50);	/* a video: open plays it */
	lv_obj_set_style_radius(d_play, LV_RADIUS_CIRCLE, 0);
	lv_obj_t * p = fsapp_label(d_play, font_20, lv_color_hex(0xffffff));
	lv_label_set_text(p, LV_SYMBOL_PLAY);
	lv_obj_align(p, LV_ALIGN_CENTER, 2, 0);
	lv_obj_set_hidden(d_play, true);
	d_time = fsapp_label(v->root, font_20, C_TEXT);
	lv_obj_set_pos(d_time, INFO_X, 2);
	d_info = fsapp_label(v->root, font_14, C_TEXT);
	lv_obj_set_pos(d_info, INFO_X, 32);
	lv_obj_set_width(d_info, SCR_W - INFO_X - 4);
	lv_label_set_long_mode(d_info, LV_LABEL_LONG_MODE_WRAP);
	lv_obj_set_style_text_line_space(d_info, 3, 0);
	for(int k = 1; k < STRIP; k++) {	/* between two days in the strip: in the middle of the gap the frame leaves */
		int a = v->x0 + (k - 1) * v->pitch + v->tw + (k - 1 == STRIP / 2 ? v->pad : 0);
		int b = v->x0 + k * v->pitch - (k == STRIP / 2 ? v->pad : 0);
		d_div[k - 1] = fsapp_box(v->root, (a + b - 1) / 2, ST_Y - 5, 1, v->th + 10, LV_OPA_COVER);
		lv_obj_set_style_bg_color(d_div[k - 1], C_LINE, 0);
		lv_obj_set_hidden(d_div[k - 1], true);
	}
}

/* a view's objects, once: its root in the area between the bars, the cells and headers a screen can show */
static void view_build(int k) {
	struct view * v = &views[k];
	v->root = fsapp_box(list_root, 0, TOP_H, SCR_W, AREA_H, LV_OPA_TRANSP);
	v->ncell = k == V_DETAILS ? STRIP : (AREA_H / v->row_h + 2) * v->cols;
	v->nhead = k == V_DETAILS ? 0 : AREA_H / (v->row_h + HEAD_H) + 2;
	v->cells = calloc((size_t)v->ncell, sizeof(*v->cells));
	v->heads = v->nhead ? calloc((size_t)v->nhead, sizeof(*v->heads)) : NULL;
	if(!v->cells) v->ncell = 0;
	if(!v->heads) v->nhead = 0;
	if(k == V_LIST) {	/* the chosen row's bar, under its text */
		v->sel = fsapp_box(v->root, 0, 0, SCR_W, v->row_h, LV_OPA_30);
		lv_obj_set_style_bg_color(v->sel, C_ACCENT, 0);
	}
	if(k == V_DETAILS) details_build(v);
	for(int h = 0; h < v->nhead; h++) head_build(&v->heads[h], v->root);
	for(int c = 0; c < v->ncell; c++) cell_build(&v->cells[c], v, k == V_LIST);
	if(k != V_LIST) {	/* the frame of the chosen one, over the cells */
		v->sel = fsapp_box(v->root, 0, 0, v->tw + 2 * v->pad, v->th + 2 * v->pad, LV_OPA_TRANSP);
		lv_obj_set_style_border_width(v->sel, 2, 0);
		lv_obj_set_style_border_color(v->sel, C_ACCENT, 0);
		lv_obj_set_style_radius(v->sel, 3, 0);
		if(k == V_DETAILS) lv_obj_set_pos(v->sel, v->x0 + STRIP / 2 * v->pitch - v->pad, ST_Y - v->pad);
	}
	lv_obj_set_hidden(v->sel, true);
	lv_obj_set_hidden(v->root, true);
}

/* an item's thumbnail at the view's size: the thumbnail itself, or a smaller one made from it once */
static const uint32_t * cell_px(item_t * it, const struct view * v) {
	if(!it->thumb) return NULL;
	if(v->tw == TW && v->th == TH) return it->thumb;
	if(!it->small && (it->small = malloc((size_t)v->tw * v->th * 4)))
		jdec_resize(it->thumb, TW, TH, TW, 0, 0, TW, TH, it->small, v->tw, v->th, v->tw);
	return it->small;
}

/* item it in cell c: the thumbnail's place at (x, y) of the view; rowy: its row's top (the list's text) */
static void cell_draw(struct cell * c, item_t * it, const struct view * v, int x, int y, int rowy) {
	char b[96];
	const uint32_t * px = cell_px(it, v);
	int look = px ? 0 : it->state + 1;
	c->used = true;
	if(c->id != it->id || c->drawn != px || c->look != look) {
		if(px) lv_canvas_set_buffer(c->cv, (void *)px, v->tw, v->th, LV_COLOR_FORMAT_XRGB8888);
		lv_obj_set_hidden(c->cv, !px);
		if(!px) {	/* waiting for its thumbnail, or a file that cannot be shown */
			label_text(c->icon, it->state == TS_BAD ? LV_SYMBOL_WARNING : it->video ? LV_SYMBOL_VIDEO : LV_SYMBOL_IMAGE);
			label_color(c->icon, it->state == TS_BAD ? C_WARN : C_DIM);
		}
		lv_obj_set_hidden(c->icon, px != NULL);
		c->id = it->id;
		c->drawn = px;
		c->look = look;
	}
	lv_obj_set_pos(c->box, x, y);
	lv_obj_set_hidden(c->box, false);
	if(it->video) {	/* the length where there is room */
		snprintf(b, sizeof(b), LV_SYMBOL_PLAY " %d:%02d", it->f.vlen / 60, it->f.vlen % 60);
		label_text(c->badge, v->tw >= TW && it->f.vlen >= 0 ? b : LV_SYMBOL_PLAY);
	}
	lv_obj_set_hidden(c->badge, !it->video);
	if(c->name) {
		label_text(c->name, name(it));
		info_line(it, b, sizeof(b), INFO_ERR);
		label_text(c->line, b);
		lv_obj_set_y(c->name, rowy + 3);
		lv_obj_set_y(c->line, rowy + 21);
		lv_obj_set_hidden(c->name, false);
		lv_obj_set_hidden(c->line, false);
	}
}

static void cells_hide_unused(struct view * v) {
	for(int k = 0; k < v->ncell; k++) {
		struct cell * c = &v->cells[k];
		if(c->used) continue;
		lv_obj_set_hidden(c->box, true);
		if(c->name) {
			lv_obj_set_hidden(c->name, true);
			lv_obj_set_hidden(c->line, true);
		}
		c->id = 0;
	}
}

/* a day's header at y: "Today, 10 December" ---- 12 */
static void head_draw(struct head * h, const glay_row_t * w, int y) {
	char b[64];
	int day = items[w->first].day;
	h->used = true;
	if(h->day != day || h->today != g_today) {
		day_text(day, b, sizeof(b));
		label_text(h->text, b);
		h->day = day;
		h->today = g_today;
		h->n = -1;
	}
	if(h->n != w->n) {	/* the line from after the text to before the count */
		lv_point_t t, c;
		snprintf(b, sizeof(b), "%d", w->n);
		label_text(h->count, b);
		h->n = w->n;
		lv_text_get_size(&t, lv_label_get_text(h->text), font_12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
		lv_text_get_size(&c, b, font_12, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
		int x = 4 + t.x + 6, len = SCR_W - 4 - c.x - 6 - x;
		lv_obj_set_x(h->line, x);
		lv_obj_set_width(h->line, len > 0 ? len : 0);
		lv_obj_set_hidden(h->line, len <= 0);
	}
	lv_obj_set_y(h->box, y);
	lv_obj_set_hidden(h->box, false);
}

/* grid, small, list: the rows in the area (the pools: an item in cell item % ncell, a day in head day % nhead; what is
 * on the screen at once is consecutive and no more than the pools, so each keeps its objects while it scrolls) */
static void rows_draw(struct view * v) {
	int r0, r1;
	for(int k = 0; k < v->ncell; k++) v->cells[k].used = false;
	for(int k = 0; k < v->nhead; k++) v->heads[k].used = false;
	glay_rows_in(&lay, g_scroll, AREA_H, &r0, &r1);
	for(int r = r0; r < r1; r++) {
		const glay_row_t * w = &lay.rows[r];
		int y = w->y - g_scroll;
		if(w->head) {
			if(v->nhead) head_draw(&v->heads[w->day % v->nhead], w, y);
			continue;
		}
		for(int k = 0; k < w->n && v->ncell; k++) {
			int i = w->first + k;
			cell_draw(&v->cells[i % v->ncell], &items[i], v, v->x0 + k * v->pitch, y + v->ty, y);
		}
	}
	cells_hide_unused(v);
	for(int k = 0; k < v->nhead; k++)
		if(!v->heads[k].used) lv_obj_set_hidden(v->heads[k].box, true);
	int r = lay.row_of ? lay.row_of[sel] : -1;
	if(r >= 0) {	/* the chosen one's frame, the list's bar */
		const glay_row_t * w = &lay.rows[r];
		int y = w->y - g_scroll;
		if(v == &views[V_LIST]) lv_obj_set_pos(v->sel, 0, y);
		else lv_obj_set_pos(v->sel, v->x0 + (sel - w->first) * v->pitch - v->pad, y + v->ty - v->pad);
	}
	lv_obj_set_hidden(v->sel, r < 0);
}

/* ---------- the details view's picture ---------- */

static struct prev {	/* the details view's pictures from the worker */
	uint32_t id;
	uint32_t * px;		/* PW x PH; NULL: none could be made (err) */
	int err;
	uint32_t used;
} prevs[NPREV];
static uint32_t prev_clock;

static struct prev * prev_find(uint32_t id) {
	for(int k = 0; k < NPREV; k++)
		if(prevs[k].id == id) {
			prevs[k].used = ++prev_clock;
			return &prevs[k];
		}
	return NULL;
}

static void prev_drop(uint32_t id) {
	for(int k = 0; k < NPREV; k++)
		if(prevs[k].id && prevs[k].id == id) {
			if(prevs[k].px && d_src == prevs[k].px) d_ok = false;	/* on the screen: drawn again at once */
			free(prevs[k].px);
			memset(&prevs[k], 0, sizeof(prevs[k]));
		}
}

/* a picture from the worker (taken over); the oldest goes, never the chosen file's (it may be on the screen) */
static void prev_put(uint32_t id, uint32_t * px, int err) {
	struct prev * p = NULL;
	prev_drop(id);
	for(int k = 0; k < NPREV; k++)
		if(!(prevs[k].id && prevs[k].id == d_id) && (!p || prevs[k].used < p->used)) p = &prevs[k];
	if(!p) {
		free(px);
		return;
	}
	prev_drop(p->id);
	*p = (struct prev){id, px, px ? 0 : err, ++prev_clock};
}

/* the thumbnail scaled up into d_buf: where its middle 4:3 part is in the picture fitted into PW x PH (a picture of
 * another shape: the rest stays black until the worker's picture comes) */
static void details_from_thumb(const item_t * it) {
	int iw = it->f.iw > 0 ? it->f.iw : 4, ih = it->f.ih > 0 ? it->f.ih : 3, fw, fh;
	int64_t cw = iw, ch = ih;
	fit_into(iw, ih, PW, PH, &fw, &fh);
	if((int64_t)iw * 3 > (int64_t)ih * 4) cw = (int64_t)ih * 4 / 3;
	else ch = (int64_t)iw * 3 / 4;
	int tw = (int)(cw * fw / iw), th = (int)(ch * fh / ih);
	for(int p = 0; p < PW * PH; p++) d_buf[p] = 0xff000000u;
	if(tw > 0 && th > 0) jdec_resize(it->thumb, TW, TH, TW, 0, 0, TW, TH, d_buf + (PH - th) / 2 * PW + (PW - tw) / 2,
	                                 tw, th, PW);
}

/* the chosen file: the worker's picture when it is there, else its thumbnail scaled up at once, else a placeholder;
 * its time and facts; the strip around it */
static void details_draw(void) {
	struct view * v = &views[V_DETAILS];
	item_t * it = &items[sel];
	char b[160];
	const struct prev * p = prev_find(it->id);
	const uint32_t * src = p && p->px ? p->px : it->thumb;
	if(d_buf && (!d_ok || d_id != it->id || d_src != src)) {
		if(!src)
			for(int k = 0; k < PW * PH; k++) d_buf[k] = 0xff1c232bu;	/* C_BAR, the placeholder */
		else if(src == it->thumb) details_from_thumb(it);
		lv_canvas_set_buffer(d_cv, (void *)(src && src != it->thumb ? src : d_buf), PW, PH, LV_COLOR_FORMAT_XRGB8888);
		lv_obj_invalidate(d_cv);
		d_id = it->id;
		d_src = src;
		d_ok = true;
	}
	if(!src) {	/* waiting for its thumbnail, or a file that cannot be shown */
		label_text(d_icon, it->state == TS_BAD ? LV_SYMBOL_WARNING : it->video ? LV_SYMBOL_VIDEO : LV_SYMBOL_IMAGE);
		label_color(d_icon, it->state == TS_BAD ? C_WARN : C_DIM);
	}
	lv_obj_set_hidden(d_icon, src != NULL);
	lv_obj_set_hidden(d_play, !it->video || !src);
	snprintf(b, sizeof(b), "%.2s:%.2s:%.2s", it->key + 8, it->key + 10, it->key + 12);
	label_text(d_time, b);
	details_facts(it, b, sizeof(b));
	label_text(d_info, b);
	for(int k = 0; k < v->ncell; k++) v->cells[k].used = false;
	for(int k = 0; k < STRIP; k++) {
		int i = sel - STRIP / 2 + k;
		if(i >= 0 && i < nitems && v->ncell) cell_draw(&v->cells[i % v->ncell], &items[i], v, v->x0 + k * v->pitch, ST_Y, ST_Y);
		if(k) {	/* a new day from this one on */
			bool on = i - 1 >= 0 && i < nitems && items[i - 1].day != items[i].day;
			lv_obj_set_hidden(d_div[k - 1], !on);
		}
	}
	cells_hide_unused(v);
	lv_obj_set_hidden(v->sel, false);
}

/* the details view's picture of the chosen file, asked of the worker once the thumbnail is there (when the
 * thumbnail job has to decode the file, it makes the picture too: one decoding) */
static void details_want(void) {
	const item_t * it = nitems ? &items[sel] : NULL;
	bool need = it && mode == M_LIST && view == V_DETAILS && it->thumb && !prev_find(it->id);
	if(need && !(want_view.kind == J_PREV && want_view.id == it->id)) want(&want_view, J_PREV, it, 0);
	else if(!need && want_view.kind == J_PREV) want(&want_view, J_NONE, NULL, 0);
}

/* the list on the screen: the bars, the view */
static void list_draw(void) {
	char b[128];
	const item_t * it = nitems ? &items[sel] : NULL;
	snprintf(b, sizeof(b), LV_SYMBOL_IMAGE " %d    " LV_SYMBOL_VIDEO " %d", nphotos, nvideos);
	label_text(g_left, b);
	b[0] = 0;
	if(it && view == V_SMALL) info_line(it, b, sizeof(b), 0);
	else if(it) day_text(it->day, b, sizeof(b));
	label_text(g_right, b);
	if(!it) {
		label_text(g_bot, _("Esc: exit"));
	} else if(view == V_GRID) {	/* the chosen one's facts in place of the keys */
		info_line(it, b, sizeof(b), INFO_ISO | INFO_ERR);
		label_text(g_bot, b);
	} else {
		label_text(g_bot, view == V_DETAILS ? _("Left/Right: choose   Centre: open   V: view")
		                                    : _("Arrows: choose   Centre: open   V: view"));
	}
	lv_obj_set_hidden(g_empty, it != NULL);
	for(int k = 0; k < V_N; k++)
		if(views[k].root) lv_obj_set_hidden(views[k].root, k != view || !it);
	if(it && view == V_DETAILS) details_draw();
	else if(it) rows_draw(&views[view]);
	details_want();
}

/* the chosen one on the screen (the details view: in the middle of its strip; the rows: scrolled as little as
 * possible, with its day's header when there is room) */
static void list_select(int i, bool draw) {
	int first = 0, last = -1;
	sel = !nitems || i < 0 ? 0 : i >= nitems ? nitems - 1 : i;
	if(nitems && view == V_DETAILS) {
		first = sel - STRIP / 2 > 0 ? sel - STRIP / 2 : 0;
		last = sel + STRIP / 2 < nitems ? sel + STRIP / 2 : nitems - 1;
	} else if(nitems) {
		int r0, r1;
		g_scroll = glay_scroll(&lay, sel, g_scroll, AREA_H);
		glay_rows_in(&lay, g_scroll, AREA_H, &r0, &r1);
		for(int r = r0; r < r1; r++)
			if(!lay.rows[r].head) {
				if(last < 0) first = lay.rows[r].first;
				last = lay.rows[r].first + lay.rows[r].n - 1;
			}
	}
	set_window(first, last);
	if(draw) list_draw();
}

/* the rows of the current view for the list as it is (after a delete, a new scan: the same view) */
static void layout_build(void) {
	const struct view * v = &views[view];
	glay_build(&lay, nitems ? &items[0].day : NULL, sizeof(item_t), nitems, v->cols, v->row_h, HEAD_H);
}

/* view k on the screen: made the first time; the smaller thumbnails made again at its size */
static void view_show(int k) {
	view = k;
	if(!views[k].root) view_build(k);
	if(views[k].tw != sm_w || views[k].th != sm_h) {
		for(int i = 0; i < nitems; i++) {
			free(items[i].small);
			items[i].small = NULL;
		}
		sm_w = views[k].tw;
		sm_h = views[k].th;
	}
	layout_build();
	if(nitems && lay.row_of) g_scroll = lay.rows[lay.row_of[sel]].y - AREA_H / 3;	/* the chosen one high up */
	list_select(sel, true);
}

static void view_next(void) {
	view_show((view + 1) % V_N);
	conf_save();
	show_toast("%s   %s", view_name(view), _("V: next view"));
}

/* ---------- a photo ---------- */

static struct fit {	/* photos fitted to the screen */
	uint32_t id;
	uint32_t * px;	/* NULL: it cannot be shown (err) */
	int w, h, err;
	jdec_info_t info;
	uint32_t used;
} fits[NFIT];
static uint32_t fit_clock;

static struct {
	int i;
	uint32_t id;
	int level;		/* zoom: x1 (0), x2, x4 */
	double cx, cy;		/* the point of the picture in the middle of the screen, 0..1 */
	uint32_t * zpx;		/* the picture decoded for a zoom */
	int zw, zh, zlevel;
	int dir;		/* the way through the list: the neighbour made ahead */
	bool warned;		/* a damaged photo: said once */
} pv;

static struct fit * fit_find(uint32_t id) {
	for(int k = 0; k < NFIT; k++)
		if(fits[k].id == id) {
			fits[k].used = ++fit_clock;
			return &fits[k];
		}
	return NULL;
}

static void fit_drop(uint32_t id) {
	for(int k = 0; k < NFIT; k++)
		if(fits[k].id == id) {
			free(fits[k].px);
			memset(&fits[k], 0, sizeof(fits[k]));
		}
}

/* a fitted photo from the worker (it takes px); the oldest goes, never the one on the screen */
static void fit_put(result_t * r) {
	struct fit * f = NULL;
	fit_drop(r->id);
	for(int k = 0; k < NFIT; k++)
		if(fits[k].id != pv.id && (!f || fits[k].used < f->used)) f = &fits[k];
	if(!f) {
		free(r->px);
		return;
	}
	free(f->px);
	*f = (struct fit){r->id, r->px, r->w, r->h, r->err, r->info, ++fit_clock};
	r->px = NULL;
}

static void zoom_free(void) {
	free(pv.zpx);
	pv.zpx = NULL;
	pv.zlevel = 0;
}

static bool zoomed(void) { return mode == M_PHOTO && pv.level > 0; }

/* the bars over the picture for a while (with the info shown: for as long) */
static void osd(void) {
	osd_until = fsapp_tick() + OSD_MS;
	lv_obj_set_hidden(v_top, false);
	lv_obj_set_hidden(v_bot, false);
}

static void view_bars(void) {
	char b[32];
	snprintf(b, sizeof(b), "%d / %d", sel + 1, nitems);
	lv_label_set_text(v_pos, b);
	lv_label_set_text(v_name, nitems ? name(&items[sel]) : "");
}

/* the picture src (bw x bh, the whole photo) at the zoom and position of the view */
static void draw_scaled(const uint32_t * src, int bw, int bh, int fw, int fh) {
	int dw = fw << pv.level, dh = fh << pv.level;	/* the photo on the screen at this zoom */
	double k = (double)dw / bw, px0 = floor(SCR_W / 2.0 - pv.cx * dw + 0.5), py0 = floor(SCR_H / 2.0 - pv.cy * dh + 0.5);
	int x0 = px0 > 0 ? (int)ceil(px0) : 0, y0 = py0 > 0 ? (int)ceil(py0) : 0;
	int x1 = px0 + dw < SCR_W ? (int)floor(px0 + dw) : SCR_W, y1 = py0 + dh < SCR_H ? (int)floor(py0 + dh) : SCR_H;
	if(x1 <= x0 || y1 <= y0) return;
	/* pixel for pixel; a small photo decoded whole can be rows short of dh (fit_size rounds down): the clamping way */
	if(k == 1 && bh >= dh) {
		for(int y = y0; y < y1; y++)
			memcpy(v_buf + (size_t)y * SCR_W + x0, src + (size_t)(y - (int)py0) * bw + (x0 - (int)px0),
			       (size_t)(x1 - x0) * 4);
		return;
	}
	int32_t step = (int32_t)(65536 / k);
	jdec_bilinear(src, bw, bh, bw, (int32_t)((x0 + 0.5 - px0) / k * 65536), (int32_t)((y0 + 0.5 - py0) / k * 65536),
	              step, step, v_buf + (size_t)y0 * SCR_W + x0, x1 - x0, y1 - y0, SCR_W);
}

/* the view's middle stays over the picture */
static void clamp_view(const struct fit * f) {
	double dw = f->w << pv.level, dh = f->h << pv.level, mx = SCR_W / 2.0 / dw, my = SCR_H / 2.0 / dh;
	pv.cx = dw <= SCR_W ? 0.5 : pv.cx < mx ? mx : pv.cx > 1 - mx ? 1 - mx : pv.cx;
	pv.cy = dh <= SCR_H ? 0.5 : pv.cy < my ? my : pv.cy > 1 - my ? 1 - my : pv.cy;
}

static void info_show(bool on);

static void photo_render(void) {
	const item_t * it = &items[pv.i];
	struct fit * f = fit_find(pv.id);
	for(int p = 0; p < SCR_W * SCR_H; p++) v_buf[p] = 0xff000000u;
	lv_obj_set_hidden(v_msg, true);
	if(f && f->px) {
		clamp_view(f);
		if(pv.level && pv.zpx && pv.zlevel >= pv.level) draw_scaled(pv.zpx, pv.zw, pv.zh, f->w, f->h);
		else draw_scaled(f->px, f->w, f->h, f->w, f->h);	/* x1, or a zoom on its way */
		if(f->err && !pv.warned) show_toast("%s", err_text(f->err));	/* damaged: the part there is */
		pv.warned = true;
	} else if(f) {
		lv_label_set_text_fmt(v_msg, LV_SYMBOL_WARNING "\n%s\n%s", _("This photo cannot be shown:"), err_text(f->err));
		lv_obj_set_hidden(v_msg, false);
	} else if(it->thumb && it->f.iw && (int64_t)it->f.iw * 3 == (int64_t)it->f.ih * 4) {	/* on its way: the thumbnail */
		jdec_bilinear(it->thumb, TW, TH, TW, 65536 * TW / SCR_W / 2, 65536 * TH / SCR_H / 2, 65536 * TW / SCR_W,
		              65536 * TH / SCR_H, v_buf, SCR_W, SCR_H, SCR_W);
	} else {
		lv_label_set_text(v_msg, LV_SYMBOL_IMAGE);
		lv_obj_set_hidden(v_msg, false);
	}
	lv_obj_invalidate(v_canvas);
}

/* the photo needs: its fitted picture, the picture for the zoom, the next one in the way through the list */
static void photo_want(void) {
	struct fit * f = fit_find(pv.id);
	const item_t * it = &items[pv.i];
	if(!f) want(&want_view, J_FIT, it, 0);
	else if(f->px && pv.level && (!pv.zpx || pv.zlevel < pv.level)) want(&want_view, J_ZOOM, it, pv.level);
	else want(&want_view, J_NONE, NULL, 0);
	int n = pv.i + pv.dir;
	if(n >= 0 && n < nitems && !items[n].video && !fit_find(items[n].id)) want(&want_near, J_FIT, &items[n], 0);
	else want(&want_near, J_NONE, NULL, 0);
}

static void photo_hint(void) {
	lv_label_set_text(v_hint, pv.level ? _("Arrows: move   Z / X: zoom   Esc: x1")
	                                   : _("Left/Right: next   Up: zoom   Centre: info   Esc: back"));
}

static void zoom_to(int level) {
	if(level < 0 || level > 2 || level == pv.level) return;
	struct fit * f = fit_find(pv.id);
	if(!f || !f->px) return;
	pv.level = level;
	photo_hint();
	lv_label_set_text_fmt(v_zoom, "x%d", 1 << level);
	lv_obj_set_hidden(v_zoom, false);
	zoom_until = fsapp_tick() + 1500;
	photo_want();
	photo_render();
}

/* the arrows over a zoomed photo: a quarter of the screen */
static void pan(int dx, int dy) {
	struct fit * f = fit_find(pv.id);
	if(!f || !f->px) return;
	pv.cx += dx * (SCR_W / 4.0) / (f->w << pv.level);
	pv.cy += dy * (SCR_H / 4.0) / (f->h << pv.level);
	photo_render();
}

/* ---------- a video ---------- */

static struct {
	avir_t a;
	bool open, playing, shown;
	uint32_t id, cur;	/* the frame on the screen */
	uint32_t t0, f0;	/* playing: frame f0 was due at t0 */
	int err, fw, fh;
} vp;

static void video_close(void) {
	if(vp.open) avir_close(&vp.a);
	vp.open = vp.playing = false;
	worker_pause(false);
}

static void video_frame(uint32_t f) {
	const uint8_t * d;
	size_t n;
	jdec_info_t in;
	if(f >= vp.a.n) return;
	vp.cur = f;
	if(avir_read(&vp.a, f, &d, &n)) {
		if(!vp.shown) vp.err = JDEC_EDAMAGED;
		return;
	}
	if(!n) return;	/* a dropped frame: the last one stays */
	jdec_src_t src = {.data = d, .len = n};
	int e = jdec_info(&src, &in);
	if(!e) {	/* the frame fitted into the screen (no larger than it is), in the middle */
		int s = 0;
		while(s < 3 && (jdec_scaled(in.w, s) > SCR_W || jdec_scaled(in.h, s) > SCR_H)) s++;
		int w = jdec_scaled(in.w, s), h = jdec_scaled(in.h, s);
		if(w != vp.fw || h != vp.fh) {
			for(int p = 0; p < SCR_W * SCR_H; p++) v_buf[p] = 0xff000000u;
			vp.fw = w;
			vp.fh = h;
		}
		jdec_out_t o = {v_buf, SCR_W, SCR_H, SCR_W, (SCR_W - w) / 2, (SCR_H - h) / 2};
		e = jdec_decode(&src, s, &o, NULL);
	}
	if(!e || e == JDEC_EDAMAGED) vp.shown = true;
	else if(!vp.shown) vp.err = e;
	lv_obj_invalidate(v_canvas);
}

static void video_osd(void) {
	char b[48];
	double fps = vp.open ? vp.a.fps : 10;
	int len = vp.open ? (int)(vp.a.n / fps + 0.5) : 0, t = vp.open && vp.cur + 1 >= vp.a.n ? len : (int)(vp.cur / fps);
	snprintf(b, sizeof(b), "%d:%02d / %d:%02d", t / 60, t % 60, len / 60, len % 60);
	lv_label_set_text(v_time, b);
	int32_t w = vp.open && vp.a.n > 1 ? (int32_t)((SCR_W - 16) * (int64_t)vp.cur / (vp.a.n - 1)) : 0;
	lv_obj_set_width(v_fill, w);
	bool bars = !vp.playing || (int32_t)(fsapp_tick() - osd_until) < 0;
	lv_obj_set_hidden(v_prog, !bars || !vp.open || vp.err);
	lv_obj_set_hidden(v_play, vp.playing || !vp.open || vp.err);
	if(vp.err) {
		lv_label_set_text_fmt(v_msg, LV_SYMBOL_WARNING "\n%s\n%s", _("This video cannot be played:"), err_text(vp.err));
		lv_obj_set_hidden(v_msg, false);
	}
}

static void video_play(bool on) {
	if(!vp.open || vp.err || on == vp.playing) return;
	if(on && vp.cur + 1 >= vp.a.n) video_frame(0);	/* at the end: from the start */
	vp.playing = on;
	vp.f0 = vp.cur;
	vp.t0 = fsapp_tick();
	worker_pause(on);
	osd();
	video_osd();
}

static void video_seek(int secs) {
	if(!vp.open || vp.err) return;
	int64_t f = (int64_t)vp.cur + (int64_t)lround(secs * vp.a.fps);
	video_frame((uint32_t)(f < 0 ? 0 : f >= vp.a.n ? vp.a.n - 1 : f));
	vp.f0 = vp.cur;
	vp.t0 = fsapp_tick();
	osd();
	video_osd();
}

/* playing: the frame due now (the ones between are skipped); returns ms until the next one, -1 when not playing */
static int video_step(void) {
	if(!vp.playing) return -1;
	uint32_t now = fsapp_tick();
	uint32_t due = vp.f0 + (uint32_t)((now - vp.t0) * vp.a.fps / 1000);
	if(due >= vp.a.n) {	/* the end */
		if(vp.cur != vp.a.n - 1) video_frame(vp.a.n - 1);
		vp.playing = false;
		worker_pause(false);
		osd();
		video_osd();
		return -1;
	}
	if(due != vp.cur) {
		video_frame(due);
		video_osd();
		lv_refr_now(NULL);	/* on the screen now, not at the next refresh period */
	}
	int ms = (int)(vp.t0 + (uint32_t)((due + 1 - vp.f0) * 1000 / vp.a.fps) - fsapp_tick());
	return ms < 0 ? 0 : ms;
}

/* ---------- opening, info, deleting ---------- */

static void open_item(int i) {
	if(i < 0 || i >= nitems) return;
	lv_obj_set_hidden(toast, true);
	bool info = info_on && mode == M_PHOTO && !items[i].video;	/* flipping photos: it stays */
	video_close();
	info_show(false);
	if(pv.i != i || pv.id != items[i].id) zoom_free();
	mode = items[i].video ? M_VIDEO : M_PHOTO;
	list_select(i, false);	/* the thumbnails around it stay ready */
	const item_t * it = &items[sel];
	lv_obj_set_hidden(list_root, true);
	lv_obj_set_hidden(view_root, false);
	lv_obj_set_hidden(v_play, true);
	lv_obj_set_hidden(v_prog, true);
	lv_obj_set_hidden(v_zoom, true);
	lv_obj_set_hidden(v_msg, true);
	view_bars();
	osd();
	if(!it->video) {
		pv.dir = sel < pv.i ? -1 : 1;
		pv.i = sel;
		pv.id = it->id;
		pv.level = 0;
		pv.cx = pv.cy = 0.5;
		pv.warned = false;
		photo_hint();
		photo_want();
		photo_render();
		if(info) info_show(true);
		return;
	}
	want(&want_view, J_NONE, NULL, 0);
	memset(&vp, 0, sizeof(vp));
	vp.id = it->id;
	vp.fw = vp.fh = -1;
	int e = avir_open(&vp.a, it->path);
	vp.open = !e;
	vp.err = e == -2 ? E_CODEC : e ? JDEC_EDAMAGED : 0;
	lv_label_set_text(v_hint, _("Centre: play   Left/Right: -5 s / +5 s   Esc: back"));
	for(int p = 0; p < SCR_W * SCR_H; p++) v_buf[p] = 0xff000000u;
	if(vp.open) video_frame(0);
	lv_obj_invalidate(v_canvas);
	video_osd();
}

/* back to the list: the same view, the same file chosen */
static void back_to_list(void) {
	video_close();
	zoom_free();
	info_show(false);
	want(&want_view, J_NONE, NULL, 0);
	want(&want_near, J_NONE, NULL, 0);
	mode = M_LIST;
	lv_obj_set_hidden(view_root, true);
	lv_obj_set_hidden(list_root, false);
	list_select(sel, true);
}

/* the chosen photo or video: its file, the picture, how it was taken */
static void info_text(char * b, size_t n) {
	const item_t * it = &items[sel];
	char t[24], sz[24], l3[96] = "", l4[96] = "";
	when(it, t, sizeof(t));
	file_size(it->size, sz, sizeof(sz));
	if(it->video) {
		avir_t a;
		int e = avir_open(&a, it->path);
		if(!e) {
			int len = (int)(a.n / a.fps + 0.5);
			snprintf(l3, sizeof(l3), "%d x %d    %d:%02d    ", a.w, a.h, len / 60, len % 60);
			snprintf(l3 + strlen(l3), sizeof(l3) - strlen(l3), _("%.1f fps"), a.fps);
			avir_close(&a);
		} else {
			snprintf(l3, sizeof(l3), "%s", err_text(e == -2 ? E_CODEC : JDEC_EDAMAGED));
		}
	} else {
		jdec_info_t in;
		const struct fit * f = mode == M_PHOTO ? fit_find(it->id) : NULL;
		jdec_src_t src = {.path = it->path};
		int e = f ? f->err : jdec_info(&src, &in);
		if(f) in = f->info;
		if(in.w) snprintf(l3, sizeof(l3), "%d x %d", in.w, in.h);
		if(e) snprintf(l3 + strlen(l3), sizeof(l3) - strlen(l3), "%s%s", in.w ? "    " : "", err_text(e));
		exposure_text(in.exposure_s, l4, sizeof(l4));
		if(in.iso) snprintf(l4 + strlen(l4), sizeof(l4) - strlen(l4), "%sISO %d", l4[0] ? "    " : "", in.iso);
		if(in.flash && (in.flash - 1) & 1) snprintf(l4 + strlen(l4), sizeof(l4) - strlen(l4), "    " LV_SYMBOL_CHARGE);
		if(in.model[0]) snprintf(l4 + strlen(l4), sizeof(l4) - strlen(l4), "%s%s", l4[0] ? "\n" : "", in.model);
	}
	snprintf(b, n, "%s\n%s\n%s    %s%s%s", name(it), t, sz, l3, l4[0] ? "\n" : "", l4);
}

static void info_show(bool on) {
	char b[400];
	info_on = on && nitems;
	if(info_on) {
		lv_obj_set_hidden(toast, true);	/* in the same place */
		info_text(b, sizeof(b));
		lv_label_set_text(info_l, b);
	}
	lv_obj_set_hidden(info_box, !info_on);
}

static void ask_delete(void) {
	if(!nitems) return;
	if(vp.playing) video_play(false);
	info_show(false);
	lv_label_set_text(dlg_q, items[sel].video ? _("Delete this video?") : _("Delete this photo?"));
	lv_label_set_text(dlg_name, name(&items[sel]));
	lv_obj_set_hidden(dlg, false);
	asking = true;
}

/* the chosen file goes: the list closes up, its day's header goes with its last file, the next one is chosen */
static void do_delete(void) {
	item_t * it = &items[sel];
	char cp[600];
	if(unlink(it->path) && errno != ENOENT) {
		show_toast(_("cannot delete: %s"), strerror(errno));
		return;
	}
	if(cache_path(it->path, cp, sizeof(cp))) unlink(cp);
	if(mode == M_VIDEO) video_close();
	fit_drop(it->id);
	prev_drop(it->id);
	zoom_free();
	pthread_mutex_lock(&mx);
	pixels_free(it);
	memmove(it, it + 1, sizeof(*it) * (size_t)(nitems - sel - 1));
	nitems--;
	count();
	pthread_mutex_unlock(&mx);
	layout_build();
	if(!nitems || mode == M_LIST) back_to_list();
	else open_item(sel < nitems ? sel : nitems - 1);
	show_toast("%s", _("deleted"));	/* after open_item: it hides the toast of the photo before */
}

/* the menu (menu.c, the desktop's): its keys as the desktop's keyboard gives them */
static void menu_pick(int k) {
	if(k == 0) ask_delete();
	else if(k == 1) info_show(true);
	else if(k == 2) view_next();
}

static void menu_feed(int code) {
	kev_t k = {0};
	switch(code) {
	case KEY_UP: k.code = LV_KEY_UP; break;
	case KEY_DOWN: k.code = LV_KEY_DOWN; break;
	case KEY_ENTER: k.code = LV_KEY_ENTER; break;
	case KEY_ESC: case KEY_END: k.code = LV_KEY_ESC; break;
	case KEY_LEFTALT: k.code = K_MENU; break;
	case KEY_BACKSPACE: k.code = LV_KEY_BACKSPACE; break;
	default:
		k.code = (uint32_t)(unsigned char)kbd_letter(code);
		if(!k.code) return;
	}
	k.raw = (uint16_t)code;
	menu_key(&k);
}

/* ---------- keys ---------- */

static bool arrow(int code) { return code == KEY_UP || code == KEY_DOWN || code == KEY_LEFT || code == KEY_RIGHT; }

static void list_key(int code) {
	switch(code) {
	case KEY_LEFT: list_select(sel - 1, true); return;
	case KEY_RIGHT: list_select(sel + 1, true); return;
	case KEY_UP: list_select(view == V_DETAILS ? glay_day_jump(&lay, sel, -1) : glay_up(&lay, sel), true); return;
	case KEY_DOWN: list_select(view == V_DETAILS ? glay_day_jump(&lay, sel, 1) : glay_down(&lay, sel), true); return;
	case KEY_ENTER: case KEY_SPACE: open_item(sel); return;
	case KEY_V: view_next(); return;
	case KEY_ESC: case KEY_END: fsapp_quit = 1; return;
	}
}

static void photo_key(int code) {
	switch(code) {
	case KEY_LEFT: if(zoomed()) pan(-1, 0); else if(pv.i > 0) open_item(pv.i - 1); return;
	case KEY_RIGHT: if(zoomed()) pan(1, 0); else if(pv.i + 1 < nitems) open_item(pv.i + 1); return;
	case KEY_UP: if(zoomed()) pan(0, -1); else zoom_to(1); return;
	case KEY_DOWN: if(zoomed()) pan(0, 1); return;
	case KEY_Z: zoom_to(pv.level + 1); return;
	case KEY_X: zoom_to(pv.level - 1); return;
	case KEY_ENTER: case KEY_SPACE: info_show(!info_on); osd(); return;
	case KEY_ESC: case KEY_END: if(pv.level) zoom_to(0); else back_to_list(); return;
	}
}

static void video_key(int code) {
	switch(code) {
	case KEY_ENTER: case KEY_SPACE: video_play(!vp.playing); return;
	case KEY_LEFT: video_seek(-5); return;
	case KEY_RIGHT: video_seek(5); return;
	case KEY_ESC: case KEY_END: back_to_list(); return;
	}
}

static void key(int code) {
	if(menu_active()) {
		menu_feed(code);
		return;
	}
	if(asking) {	/* only Y deletes */
		asking = false;
		lv_obj_set_hidden(dlg, true);
		if(code == KEY_Y) do_delete();
		return;
	}
	if(info_on && mode != M_PHOTO) {	/* any key closes the list's info */
		info_show(false);
		return;
	}
	switch(code) {
	case KEY_LEFTALT:
		if(nitems) {
			char v[64];	/* the view's row: "View: Details" (menu_open translates "View" and copies the rows) */
			snprintf(v, sizeof(v), LV_SYMBOL_EYE_OPEN "  &View: %s", view_name(view));
			const char * m[] = {LV_SYMBOL_TRASH "  &Delete", LV_SYMBOL_LIST "  &Info", v};
			if(vp.playing) video_play(false);
			menu_open(m, mode == M_LIST ? 3 : 2, menu_pick);
		}
		return;
	case KEY_D: case KEY_C: case KEY_BACKSPACE: ask_delete(); return;	/* D: the menu's "&Delete" letter */
	}
	if(mode == M_LIST) list_key(code);
	else if(mode == M_PHOTO) photo_key(code);
	else video_key(code);
	if(mode != M_LIST) osd();
}

/* ---------- the worker's results ---------- */

static void results_apply(void) {
	char b[64];
	result_t r[sizeof(res) / sizeof(res[0])];
	bool list = false;	/* something on the list's screen changed */
	while(read(wake[0], b, sizeof(b)) > 0) {}
	pthread_mutex_lock(&mx);
	int n = nres;
	memcpy(r, res, sizeof(r[0]) * (size_t)n);
	nres = 0;
	for(int k = 0; k < n; k++) {	/* thumbnails: the items' fields the worker reads */
		int i = r[k].kind == J_THUMB ? find_id(r[k].id) : -1;
		if(i < 0) continue;
		item_t * it = &items[i];
		it->pend = false;
		it->state = r[k].px || !r[k].err ? TS_OK : TS_BAD;
		it->err = r[k].err;
		it->f = r[k].f;
		if(r[k].px && !it->thumb) {
			it->thumb = r[k].px;
			r[k].px = NULL;
		}
		list |= (i >= g_first && i <= g_last) || i == sel;
	}
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mx);
	for(int k = 0; k < n; k++) {
		if(r[k].ppx || r[k].kind == J_PREV) {	/* the details view's picture, or why there is none */
			if(find_id(r[k].id) >= 0) prev_put(r[k].id, r[k].ppx, r[k].err);
			else free(r[k].ppx);
			r[k].ppx = NULL;
			list |= nitems && r[k].id == items[sel].id;
		} else if(r[k].kind == J_FIT) {
			fit_put(&r[k]);
			if(mode == M_PHOTO && r[k].id == pv.id) {
				photo_want();	/* a zoom asked for meanwhile, the neighbour */
				photo_render();
				if(info_on) info_show(true);
			}
		} else if(r[k].kind == J_ZOOM && mode == M_PHOTO && r[k].id == pv.id && r[k].px && r[k].level >= pv.level) {
			zoom_free();
			pv.zpx = r[k].px;
			pv.zw = r[k].w;
			pv.zh = r[k].h;
			pv.zlevel = r[k].level;
			r[k].px = NULL;
			photo_render();
		}
		free(r[k].px);
	}
	if(list && mode == M_LIST) list_draw();
}

/* back from the background (the camera may have added some): the list again, the thumbnails kept */
static void rescan(void) {
	bool ok[2];
	int n;
	item_t * v = scan(&n, ok);
	uint32_t cur = nitems ? items[sel].id : 0;
	pthread_mutex_lock(&mx);
	for(int i = 0; i < n; i++)
		for(int k = 0; k < nitems; k++) {
			item_t * o = &items[k];
			if(!o->id || strcmp(o->path, v[i].path) || o->size != v[i].size || o->mtime != v[i].mtime) continue;
			v[i] = *o;	/* its id, thumbnails, state and facts */
			o->id = 0;
			o->thumb = o->small = NULL;
			break;
		}
	for(int k = 0; k < nitems; k++) pixels_free(&items[k]);
	free(items);
	items = v;
	nitems = n;
	count();
	pthread_mutex_unlock(&mx);
	for(int k = 0; k < NPREV; k++)	/* the pictures of files that are gone */
		if(prevs[k].id && find_id(prevs[k].id) < 0) prev_drop(prevs[k].id);
	layout_build();
	int i = find_id(cur);
	sel = i >= 0 ? i : 0;
	if(mode != M_LIST && i < 0) back_to_list();	/* the one shown is gone */
	if(mode == M_PHOTO) pv.i = sel;
	if(mode == M_LIST) list_select(sel, true);
	else view_bars();
}

/* ---------- main ---------- */

int gallery_main(void) {
	bool ok[2];
	conf_load();
	fsapp_init();
	ui_build();
	cache_init();
	items = scan(&nitems, ok);
	count();
	cache_prune(ok);
	view_show(view);
	if(pipe(wake) == 0)
		for(int k = 0; k < 2; k++) {
			fcntl(wake[k], F_SETFL, O_NONBLOCK);
			fcntl(wake[k], F_SETFD, FD_CLOEXEC);
		}
	sigset_t all, old;	/* the signals go to the main thread: they end its poll at once */
	sigfillset(&all);
	pthread_sigmask(SIG_BLOCK, &all, &old);
	worker_on = pthread_create(&worker_th, NULL, worker, NULL) == 0;
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	int navi = -1;
	uint32_t start = fsapp_tick(), navi_try = 0, woke = 0, day_try = start;
	while(!fsapp_quit) {
		struct input_event ev;
		uint32_t now = fsapp_tick();
		results_apply();
		if(now - day_try > 60000) {	/* open past midnight: "Today" moves on (the list: named again now) */
			day_try = now;
			int t = today();
			if(t != g_today) {
				g_today = t;
				if(mode == M_LIST) list_draw();
			}
		}
		while(fsapp_read(&ev))
			if(ev.type == EV_KEY && (ev.value == 1 || (ev.value == 2 && arrow(ev.code)))) key(ev.code);
		/* the trackpad's arrows (X-E72-Trackpad=arrows): the shell makes the device as the program starts */
		if(navi < 0 && now - start < 5000 && now - navi_try > 500) {
			navi = fsapp_navi_open();
			navi_try = now;
		}
		ssize_t got = 0;
		while(navi >= 0 && (got = read(navi, &ev, sizeof(ev))) == sizeof(ev))
			if(ev.type == EV_KEY && ev.value == 1) key(ev.code);
		if(navi >= 0 && got < 0 && errno == ENODEV) {
			close(navi);
			navi = -1;
		}
		if(fsapp_resumed) {	/* the shell stopped us (a call, the background) */
			fsapp_resumed = 0;
			if(vp.playing) video_play(false);
			if(asking) {	/* the list may change under the question: Y must not hit another file */
				asking = false;
				lv_obj_set_hidden(dlg, true);
			}
			if(menu_active()) menu_close();
			rescan();
		}
		int next = video_step();
		if(vp.playing && now - woke > 10000) {	/* the screen light dims after 15 s without a key */
			fsapp_wake_lights();
			woke = now;
		}
		if(!vp.playing) woke = 0;
		now = fsapp_tick();
		if(!lv_obj_is_hidden(toast) && (int32_t)(now - toast_until) > 0) lv_obj_set_hidden(toast, true);
		if(!lv_obj_is_hidden(v_zoom) && (int32_t)(now - zoom_until) > 0) lv_obj_set_hidden(v_zoom, true);
		if(mode != M_LIST && !lv_obj_is_hidden(v_top) && (int32_t)(now - osd_until) > 0 && !info_on &&
		   !(mode == M_VIDEO && !vp.playing)) {
			lv_obj_set_hidden(v_top, true);
			lv_obj_set_hidden(v_bot, true);
			if(mode == M_VIDEO) video_osd();
		}
		uint32_t idle = lv_timer_handler();
		if(idle > 100) idle = 100;
		if(next >= 0 && (uint32_t)next < idle) idle = (uint32_t)next;
		struct pollfd p[3] = {{.fd = fsapp_keypad(), .events = POLLIN}, {.fd = navi, .events = POLLIN},
		                      {.fd = wake[0], .events = POLLIN}};
		poll(p, 3, (int)idle);
	}
	video_close();
	if(worker_on) {
		pthread_mutex_lock(&mx);
		w_quit = true;
		w_abort = 1;
		pthread_cond_signal(&cv);
		pthread_mutex_unlock(&mx);
		pthread_join(worker_th, NULL);
	}
	return 0;
}
