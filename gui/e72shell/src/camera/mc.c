/* SPDX-License-Identifier: MIT */
/* mc.c: the camera media pipeline, see mc.h. Pad by pad from the sensor on
 * (media-ctl does not propagate formats over the sensor's immutable links). */
#include "mc.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do r = ioctl(fd, req, arg); while(r < 0 && errno == EINTR);
	return r;
}

/* /dev node of a char device major:minor, through /sys/dev/char */
static void node_of(uint32_t major, uint32_t minor, char *out, size_t len)
{
	char p[64], link[128];
	out[0] = 0;
	if(!major && !minor)
		return;
	snprintf(p, sizeof(p), "/sys/dev/char/%u:%u", major, minor);
	ssize_t n = readlink(p, link, sizeof(link) - 1);
	if(n <= 0)
		return;
	link[n] = 0;
	const char *base = strrchr(link, '/');
	if(snprintf(out, len, "/dev/%s", base ? base + 1 : link) >= (int)len)
		out[0] = 0;	/* a name too long for the table: no node rather than a wrong one */
}

int mc_open(struct mc *m, const char *dev)
{
	memset(m, 0, sizeof(*m));
	m->fd = open(dev, O_RDWR);
	if(m->fd < 0)
		return -1;
	struct media_entity_desc e = {0};
	for(e.id = MEDIA_ENT_ID_FLAG_NEXT; m->n < MC_MAX_ENT && xioctl(m->fd, MEDIA_IOC_ENUM_ENTITIES, &e) == 0;
	     e.id |= MEDIA_ENT_ID_FLAG_NEXT) {
		struct mc_ent *t = &m->ent[m->n++];
		t->id = e.id;
		snprintf(t->name, sizeof(t->name), "%s", e.name);
		node_of(e.dev.major, e.dev.minor, t->node, sizeof(t->node));
		const char *s = strstr(e.name, " scaler 0-0010");
		if(s && !m->sensor[0])
			snprintf(m->sensor, sizeof(m->sensor), "%.*s", (int)(s - e.name), e.name);
	}
	return m->n ? 0 : -1;
}

void mc_close(struct mc *m)
{
	if(m->fd >= 0)
		close(m->fd);
	m->fd = -1;
}

const struct mc_ent *mc_find(const struct mc *m, const char *name)
{
	for(int i = 0; i < m->n; i++)
		if(!strcmp(m->ent[i].name, name))
			return &m->ent[i];
	return NULL;
}

/* every link that can be switched off goes off (media-ctl -r) */
int mc_reset(struct mc *m)
{
	for(int i = 0; i < m->n; i++) {
		struct media_pad_desc pads[16];
		struct media_link_desc links[32];
		struct media_links_enum le = {.entity = m->ent[i].id, .pads = pads, .links = links};
		struct media_entity_desc e = {.id = m->ent[i].id};
		if(xioctl(m->fd, MEDIA_IOC_ENUM_ENTITIES, &e) < 0 || e.pads > 16 || e.links > 32)
			continue;
		if(xioctl(m->fd, MEDIA_IOC_ENUM_LINKS, &le) < 0)
			continue;
		for(int k = 0; k < e.links; k++) {
			struct media_link_desc *l = &links[k];
			if(l->source.entity != m->ent[i].id || (l->flags & MEDIA_LNK_FL_IMMUTABLE) ||
			    !(l->flags & MEDIA_LNK_FL_ENABLED))
				continue;
			l->flags &= ~MEDIA_LNK_FL_ENABLED;
			if(xioctl(m->fd, MEDIA_IOC_SETUP_LINK, l) < 0)
				return -1;
		}
	}
	return 0;
}

int mc_link(struct mc *m, const char *src, int src_pad, const char *sink, int sink_pad, int on)
{
	const struct mc_ent *a = mc_find(m, src), *b = mc_find(m, sink);
	if(!a || !b)
		return -1;
	struct media_link_desc l = {0};
	l.source.entity = a->id;
	l.source.index = (uint16_t)src_pad;
	l.sink.entity = b->id;
	l.sink.index = (uint16_t)sink_pad;
	l.flags = on ? MEDIA_LNK_FL_ENABLED : 0;
	return xioctl(m->fd, MEDIA_IOC_SETUP_LINK, &l);
}

static int subdev_fd(struct mc *m, const char *ent)
{
	const struct mc_ent *e = mc_find(m, ent);
	return e && e->node[0] ? open(e->node, O_RDWR) : -1;
}

/* the sensor's own pads report its internal 12-bit format whatever is asked: check the code only on the
 * ISP pads */
static int want_code_checked;

int mc_fmt(struct mc *m, const char *ent, int pad, uint32_t code, int *w, int *h)
{
	want_code_checked = strncmp(ent, "OMAP3 ISP", 9) == 0;
	int fd = subdev_fd(m, ent);
	if(fd < 0)
		return -1;
	struct v4l2_subdev_format f = {.which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = (uint32_t)pad};
	f.format.code = code;
	f.format.width = (uint32_t)*w;
	f.format.height = (uint32_t)*h;
	f.format.field = V4L2_FIELD_NONE;
	int r = xioctl(fd, VIDIOC_SUBDEV_S_FMT, &f);
	if(r == 0) {
		*w = (int)f.format.width;
		*h = (int)f.format.height;
		if(want_code_checked && f.format.code != code) {	/* e.g. the CCDC refused 8 bits */
			errno = EPROTO;
			r = -1;
		}
	}
	close(fd);
	return r;
}

int mc_sel(struct mc *m, const char *ent, int pad, uint32_t target, int *x, int *y, int *w, int *h)
{
	int fd = subdev_fd(m, ent);
	if(fd < 0)
		return -1;
	struct v4l2_subdev_selection s = {.which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = (uint32_t)pad,
					  .target = target};
	s.r.left = *x;
	s.r.top = *y;
	s.r.width = (uint32_t)*w;
	s.r.height = (uint32_t)*h;
	int r = xioctl(fd, VIDIOC_SUBDEV_S_SELECTION, &s);
	if(r == 0) {
		*x = s.r.left;
		*y = s.r.top;
		*w = (int)s.r.width;
		*h = (int)s.r.height;
	}
	close(fd);
	return r;
}

#define SW 2608
#define SH 1960
#define RAW10 MEDIA_BUS_FMT_SGRBG10_1X10
#define FAIL(what) do { fprintf(stderr, "camera pipeline: %s failed: %s\n", what, strerror(errno)); return -1; } while(0)


int cam_setup(struct mc *m, enum cam_mode mode, struct cam_geom *g, int verbose)
{
	char pa[64], bn[64], sc[64];
	snprintf(pa, sizeof(pa), "%s pixel_array 0-0010", m->sensor);
	snprintf(bn, sizeof(bn), "%s binner 0-0010", m->sensor);
	snprintf(sc, sizeof(sc), "%s scaler 0-0010", m->sensor);
	const char *ccp2 = "OMAP3 ISP CCP2", *ccdc = "OMAP3 ISP CCDC", *prv = "OMAP3 ISP preview",
		   *rsz = "OMAP3 ISP resizer";
	if(mc_reset(m))
		FAIL("link reset");
	if(mc_link(m, sc, 1, ccp2, 0, 1) || mc_link(m, ccp2, 1, ccdc, 0, 1))
		FAIL("sensor/CCP2/CCDC links");
	if(mode == CAM_PHOTO_RAW) {
		if(mc_link(m, ccdc, 1, "OMAP3 ISP CCDC output", 0, 1))
			FAIL("CCDC output link");
	} else if(mc_link(m, ccdc, 2, prv, 0, 1) || mc_link(m, prv, 1, rsz, 0, 1) ||
		   mc_link(m, rsz, 1, "OMAP3 ISP resizer output", 0, 1)) {
		FAIL("preview/resizer links");
	}
	/* sensor: the whole pixel array; the scaler halves it for the viewfinder. The ccs quirk recognises exactly
	 * this (the whole array, the scaler at 1/2 both ways) and, while its e72_binning is on, has the sensor bin
	 * 2x2 instead: the same frame, half the rows read (cam.c) */
	int w = SW, h = SH, x = 0, y = 0;
	if(mc_fmt(m, pa, 0, RAW10, &w, &h))
		FAIL("pixel array format");
	w = SW, h = SH;
	if(mc_sel(m, pa, 0, V4L2_SEL_TGT_CROP, &x, &y, &w, &h))
		FAIL("pixel array crop");
	w = SW, h = SH;
	if(mc_fmt(m, bn, 0, RAW10, &w, &h))
		FAIL("binner format");
	w = SW, h = SH;
	if(mc_fmt(m, sc, 0, RAW10, &w, &h))
		FAIL("scaler sink format");
	int tw = mode == CAM_VIEW ? SW / 2 : SW, th = mode == CAM_VIEW ? SH / 2 : SH;
	x = y = 0;
	w = tw, h = th;
	if(mc_sel(m, sc, 0, V4L2_SEL_TGT_COMPOSE, &x, &y, &w, &h))
		FAIL("scaler compose");
	w = tw, h = th;
	if(mc_fmt(m, sc, 1, RAW10, &w, &h))
		FAIL("scaler source format");
	int sw = w, sh = h;	/* what the sensor sends: 1296x976 or 2608x1960 */
	if(mc_fmt(m, ccp2, 0, RAW10, &w, &h) || mc_fmt(m, ccp2, 1, RAW10, &w, &h))
		FAIL("CCP2 formats");
	if(mode == CAM_PHOTO_RAW) {
		/* the lane shifter drops the 2 low bits: 8-bit raw fits the ISP pool */
		w = sw, h = sh;
		if(mc_fmt(m, ccdc, 0, MEDIA_BUS_FMT_SGRBG8_1X8, &w, &h))
			FAIL("CCDC 8-bit sink");
		if(mc_fmt(m, ccdc, 1, MEDIA_BUS_FMT_SGRBG8_1X8, &w, &h))
			FAIL("CCDC output format");
		x = y = 0;
		if(mc_sel(m, ccdc, 1, V4L2_SEL_TGT_CROP, &x, &y, &w, &h))
			FAIL("CCDC crop");
		g->out_w = w, g->out_h = h;
		snprintf(g->video, sizeof(g->video), "%s", mc_find(m, "OMAP3 ISP CCDC output")->node);
		if(verbose)
			printf("raw photo: sensor %dx%d -> CCDC 8-bit %dx%d, %s\n", sw, sh, w, h, g->video);
		return 0;
	}
	w = sw, h = sh;
	if(mc_fmt(m, ccdc, 0, RAW10, &w, &h) || mc_fmt(m, ccdc, 2, RAW10, &w, &h))
		FAIL("CCDC formats");
	int vw = w, vh = h;	/* the video port: one line less */
	if(mc_fmt(m, prv, 0, RAW10, &w, &h))
		FAIL("preview sink format");
	if(mc_fmt(m, prv, 1, MEDIA_BUS_FMT_UYVY8_1X16, &w, &h))
		FAIL("preview source format");
	int pw = w, ph = h;	/* the preview trims its margins */
	g->prv_w = pw, g->prv_h = ph;
	if(mc_fmt(m, rsz, 0, MEDIA_BUS_FMT_UYVY8_1X16, &w, &h))
		FAIL("resizer sink format");
	int cw = g->crop_w ? g->crop_w : mode == CAM_VIEW ? 1280 : pw;
	int ch = g->crop_h ? g->crop_h : mode == CAM_VIEW ? 960 : ph;
	cw = cw > pw ? pw : cw;
	ch = ch > ph ? ph : ch;
	x = (pw - cw) / 2 & ~1, y = (ph - ch) / 2 & ~1;
	if(mc_sel(m, rsz, 0, V4L2_SEL_TGT_CROP, &x, &y, &cw, &ch))
		FAIL("resizer crop");
	w = g->w, h = g->h;
	if(mc_fmt(m, rsz, 1, MEDIA_BUS_FMT_UYVY8_1X16, &w, &h))
		FAIL("resizer output format");
	g->out_w = w, g->out_h = h;
	snprintf(g->video, sizeof(g->video), "%s", mc_find(m, "OMAP3 ISP resizer output")->node);
	if(verbose)
		printf("%s: sensor %dx%d -> VP %dx%d -> preview %dx%d -> resizer crop (%d,%d)/%dx%d -> %dx%d, %s\n",
		       mode == CAM_VIEW ? "viewfinder" : "ISP photo", sw, sh, vw, vh, pw, ph, x, y, cw, ch, w, h,
		       g->video);
	return 0;
}
