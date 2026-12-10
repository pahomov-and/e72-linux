/* SPDX-License-Identifier: MIT */
/* The camera core, see cam.h. */
#include "cam.h"
#include "avi.h"
#include "exif.h"
#include "jpeg.h"
#include "mc.h"
#include "still.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/omap3isp.h>
#include <linux/v4l2-controls.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#define BLACK 64		/* sensor black level, 10-bit (CCDC DCSUB) */
#define SENSOR_ROWS 1960	/* the rows of a full frame; frame length = rows read + vertical blanking */
#define VIEW_ROWS 980		/* the viewfinder mode's frame: 1960 rows scaled 1/2, or binned only these are read */
#define SENSOR_COLS 2608	/* line length = columns + horizontal blanking, pixel clocks */
#define PIXEL_RATE 57.6e6	/* the sensor's pixel clock (ccs pixel_rate) */
/* the viewfinder mode read with the sensor's analogue 2x2 binning (Symbian's viewfinder and video mode) instead of
 * the whole array scaled 1/2: the ccs quirk does that at each stream start while this parameter is on. The same
 * 1296x976 frame, but 980 rows read at the same line time: frames twice as fast, exposure within them. */
#define BIN_PARAM "/sys/module/ccs/parameters/e72_binning"
#define BIN_SENS 1.0		/* binned / full brightness at the same exposure and gain; to be measured */
#define VB_MIN 14
#define FRAME_MAX_S 0.4		/* the longest viewfinder frame in the dark (2.5 fps) */
#define VIDEO_FRAME_MAX_S 0.1	/* the same for smooth video (cam_video_smooth): at least 10 fps */
#define DG_MAX (1023 / 256.0)	/* the preview's digital gain (U10Q8): what smooth video adds in the dark */
#define GAIN_MIN 32		/* analogue gain x1 */
#define GAIN_MAX 512		/* x16 */
#define AE_TARGET 110		/* mean Y (full range) at 0 EV */
#define AE_EVERY 3		/* frames between exposure changes (the sensor applies them 1-2 frames late) */
#define NBUF 3
#define VIEW_CROP_W 1280	/* the resizer window at zoom 1 (4:1 to 320x240, as Symbian's viewfinder) */
#define VIEW_CROP_H 960
/* the lens drive's speed: a move of n steps (as ordered: double steps count once) ends about 0.19 ms per step
 * after the order (cam_lens_timing: 128 steps 26 ms, 511 99 ms, the same for 1022 as double steps); it tells
 * which frames show the lens at rest */
#define LENS_US0 1000
#define LENS_US_STEP 192
#define AF_MAXPOS 72		/* positions in one sweep (a calibration scan: 33 up, 32 down) */
#define AF_WAIT_MAX 20		/* frames autofocus waits at most for the exposure to settle */
#define AF_TIMEOUT_S 8.0
/* the lens when there was nothing to focus on: far. Not the far stop: the drive's range starts beyond
 * infinity. From the sweeps (2026-12-10) infinity is near 300 and a diopter about 68 steps (a room at 3 m
 * peaks near 330, text at 20 cm near 640, 1023 is about 9 cm); 330 holds about 1 m to infinity sharp. */
#define AF_FAIL_POS 330
#define AF_SIG_W 16		/* the coarse picture autofocus compares to see the camera move: blocks across */
#define AF_SIG_H 12
#define AF_MOVED 0.15f		/* more change than this between two measurements: the camera moved (still: 0-1%) */
#define AF_DETAIL 1.0f		/* the least sharpness that is a picture (text, a room: 10-400; a blank ceiling 0.1) */

struct stream {
	int fd, nbuf, w, h, bpl;
	uint8_t * mem[4];
	size_t len[4];
};

struct cam {
	struct mc mc;
	int ccdc, prev, sens;		/* subdev descriptors */
	struct stream vs;
	uint8_t * frame;		/* cached copy of the last viewfinder frame */
	float zoom;
	int prv_w, prv_h;		/* the viewfinder's preview output (the zoom window fits in it) */
	bool applied;			/* image settings sent to the ISP once */
	/* sensor timing and exposure */
	int rows;			/* rows the sensor reads a frame in this stream: 1960, binned 980 */
	int hb, vb, vb_max, exp, gain;
	double line_s;
	double dg;			/* the ISP's digital gain, 1 .. DG_MAX (only smooth video uses it) */
	bool smooth;			/* smooth video: short frames, then digital gain */
	/* white balance, settings, statistics */
	double wb_r, wb_b;
	cam_image_t img;
	float luma;
	double ae_target;		/* the mean Y auto exposure aims at */
	int ae_still;			/* frames since the exposure last changed */
	unsigned n;
	uint64_t last_us;		/* the last frame's time (CLOCK_MONOTONIC, when the ISP finished it) */
	float fps;
	unsigned fps_frames;		/* frames since fps_t0 */
	struct timespec fps_t0;
	/* focus: the sensor's I2C bus (the lens registers), the lens position, the autofocus state */
	int i2c, i2c_addr;
	int lens;
	uint64_t lens_done_us;		/* when the last move will have ended (the frame times' clock) */
	/* the ISP's AF statistics (H3A) */
	int afd;			/* the "OMAP3 ISP AF" subdevice, -1: none */
	bool afd_on;			/* its engine is on (the driver turns it off with the stream) */
	bool afd_bad;			/* it failed: the viewfinder is measured instead */
	enum cam_af_src af_src;		/* the source asked for */
	uint32_t * h3a_buf;
	size_t h3a_bs;
	uint16_t h3a_cc;		/* the configuration's number, which its buffers carry */
	uint32_t last_seq;		/* the last frame's number (its AF statistics carry the same) */
	/* the flash (AS3645A) */
	bool fl_ok;			/* it answered (while the sensor is on) */
	bool fl_bad;			/* it reported a fault: no more flashes */
	bool fl_torch_on;
	enum cam_flash flash;		/* the setting */
	uint64_t fl_on_us, fl_out_us;	/* the last flash: lit, out at the latest */
	uint64_t fl_rest_us;		/* no flash before this */
	pid_t fl_guard;			/* the process that turns the light off if this one dies */
	bool fl_seen;			/* the chip's old faults (Symbian's) cleared once */
	struct {			/* the pre-flash and the photo exposure it gives */
		int state;
		uint64_t t0;
		double la;		/* the centre's linear brightness without it */
		int exp_v, gain_v, vb_v;	/* the viewfinder's exposure, put back after */
		uint64_t settled_us;	/* frames that began after this have the darker exposure for the pre-flash */
		bool again;		/* the second, darker pre-flash (the first one saturated) */
		float share;		/* the flash's share of the photo's light (for its white balance) */
		uint64_t plan_us;	/* when the plan was made: it goes stale */
		unsigned hold_n;	/* exposure and colour held until this frame: the viewfinder's exposure put
					 * back reaches the sensor 1-2 frames late */
		double need;		/* the photo's exposure x gain (s) with the flash in a full frame, whatever
					 * mode measured it (pf_photo makes it lines and gain for the photo's mode) */
		bool closeup;		/* a subject so close that the least exposure is still enough */
		bool use;		/* the next photo with the flash */
		float lin[256];		/* viewfinder Y -> linear */
	} pf;
	struct {
		enum cam_af state;
		int phase;		/* AFP_* */
		bool scan;		/* a calibration sweep (cam_af_scan) */
		int n, i;		/* positions in this phase, the current one */
		int pos[AF_MAXPOS];
		float val[AF_MAXPOS];
		int best_pos;
		float best, worst;
		int wait, frames;	/* frames waited for the exposure; frames seen in all */
		bool hw;		/* measured by the ISP's AF statistics (else on the viewfinder picture) */
		bool want_set;		/* the first frame with the lens at rest is known: want */
		uint32_t want;
		int miss;		/* frames the statistics did not come for */
		double lat_us;		/* the moves' delay after the frame that ordered them, summed */
		int lat_n;
		struct timespec t0;
		uint8_t sig[AF_SIG_W * AF_SIG_H];	/* the coarse picture at the last measurement */
		bool have_sig;
		float moved;		/* the most the picture changed between two measurements */
		char curve[1000];	/* " position:sharpness/change%" of each measurement, for the log */
	} af;
	/* video */
	struct avi avi;
	FILE * vid;
	uint8_t * ry, * rcb, * rcr;
	int rec_quality;
	uint64_t rec_t0, rec_t;
};

static void lens_init(cam_t * c);
static void lens_home(cam_t * c);
static void h3a_off(cam_t * c);
static bool h3a_on(cam_t * c);
static void fl_off(cam_t * c);
static int fl_reg(cam_t * c, uint8_t reg, int val);
static void fl_faults(cam_t * c, int f);
static void fl_check(cam_t * c);
static void fl_init(cam_t * c);
static void fl_guard(cam_t * c);
static void pf_step(cam_t * c, const uint8_t * f);
static void pf_end(cam_t * c, const char * why);
static bool exposure_set(cam_t * c, int exp, int gain, int vb);
static void frame_limits(cam_t * c);
static void ae_apply(cam_t * c, double total);
/* the pre-flash: off, measuring without it, waiting for its darker exposure, measuring with it */
enum { PF_IDLE, PF_AMBIENT, PF_SETTLE, PF_LIT };

static char err[160];
const char * cam_error(void) { return err; }

static int xioctl(int fd, unsigned long req, void * arg) {
	int r;
	do r = ioctl(fd, req, arg); while(r < 0 && errno == EINTR);
	return r;
}

/* /dev/v4l-subdevN of the media entity called name */
static int subdev_open(cam_t * c, const char * name) {
	const struct mc_ent * e = mc_find(&c->mc, name);
	return e && e->node[0] ? open(e->node, O_RDWR | O_CLOEXEC) : -1;
}

static int get_ctrl(int fd, unsigned id, int * min, int * max) {
	struct v4l2_queryctrl q = {.id = id};
	struct v4l2_control v = {.id = id};
	if(xioctl(fd, VIDIOC_QUERYCTRL, &q) < 0 || xioctl(fd, VIDIOC_G_CTRL, &v) < 0) return -1;
	if(min) *min = q.minimum;
	if(max) *max = q.maximum;
	return v.value;
}

static int set_ctrl(int fd, unsigned id, int v) {
	struct v4l2_control c = {.id = id, .value = v};
	return xioctl(fd, VIDIOC_S_CTRL, &c);
}

/* ---------- ISP settings ---------- */

static void ccdc_black(cam_t * c, int level) {
	struct omap3isp_ccdc_bclamp bc = {.dcsubval = (uint16_t)level};
	struct omap3isp_ccdc_update_config u = {.update = OMAP3ISP_CCDC_BLCLAMP, .flag = 0, .bclamp = &bc};
	xioctl(c->ccdc, VIDIOC_OMAP3ISP_CCDC_CFG, &u);
}

static uint16_t q8(double v, unsigned bits) { return (uint16_t)((int)lround(v * 256) & ((1u << bits) - 1)); }

/* RGB->RGB: saturation s around the BT.601 luma (rows sum to 1: greys stay grey). RGB->YCbCr: full-range
 * BT.601 (JFIF, what the JPEG files need); for mono and sepia the chroma rows are zero and the chroma
 * offsets tint the picture. */
static void preview_colour(cam_t * c, enum cam_effect fx) {
	static const double l[3] = {0.299, 0.587, 0.114};
	static const double y[3][3] = {{0.299, 0.587, 0.114}, {-0.168736, -0.331264, 0.5},
	                               {0.5, -0.418688, -0.081312}};
	double s = fx == FX_VIVID ? 1.8 : fx == FX_NORMAL || fx == FX_NEGATIVE ? 1.4 : 1.0;
	struct omap3isp_prev_rgbtorgb m = {{{0}}, {0, 0, 0}};
	for(int i = 0; i < 3; i++)
		for(int j = 0; j < 3; j++) m.matrix[i][j] = q8((i == j ? s : 0) - (s - 1) * l[j], 12);
	struct omap3isp_prev_csc csc = {{{0}}, {0, 0, 0}};
	for(int i = 0; i < 3; i++)
		for(int j = 0; j < 3; j++)
			csc.matrix[i][j] = q8(i && (fx == FX_MONO || fx == FX_SEPIA) ? 0 : y[i][j], 10);
	if(fx == FX_SEPIA) {	/* a warm brown: Cb below, Cr above the grey centre (S8Q0, around 128) */
		csc.offset[1] = -20;
		csc.offset[2] = 20;
	}
	struct omap3isp_prev_update_config u = {
		.update = OMAP3ISP_PREV_RGB2RGB | OMAP3ISP_PREV_COLOR_CONV,
		.flag = OMAP3ISP_PREV_RGB2RGB | OMAP3ISP_PREV_COLOR_CONV,
		.rgb2rgb = &m, .csc = &csc};
	xioctl(c->prev, VIDIOC_OMAP3ISP_PRV_CFG, &u);
}

/* white balance gains (U8Q5) per Bayer position of GRBG: coef0 Gr, coef1 R, coef2 B, coef3 Gb */
/* the white balance gains, and the digital gain on all four colours (black is already taken off by the CCDC, so it
 * acts like a longer exposure) */
static void preview_wb(cam_t * c, double r, double b) {
	int ir = (int)lround(r * 32), ib = (int)lround(b * 32), dg = (int)lround(c->dg * 256);
	struct omap3isp_prev_wbal wb = {.dgain = (uint16_t)(dg < 256 ? 256 : dg > 1023 ? 1023 : dg), .coef0 = 0x20, .coef3 = 0x20,
	                                .coef1 = (uint8_t)(ir < 8 ? 8 : ir > 255 ? 255 : ir),
	                                .coef2 = (uint8_t)(ib < 8 ? 8 : ib > 255 ? 255 : ib)};
	struct omap3isp_prev_update_config u = {.update = OMAP3ISP_PREV_WB, .flag = OMAP3ISP_PREV_WB, .wbal = &wb};
	xioctl(c->prev, VIDIOC_OMAP3ISP_PRV_CFG, &u);
}

/* The tone curve. Its shape follows the ISP's own default (bright mid tones, a soft shoulder), from a few
 * points of that curve joined smoothly: 10-bit linear index -> 8-bit. Contrast tilts it around mid grey,
 * brightness bends it (a power on the result: black and white stay put), the negative effect turns it over. */
void cam_tone_curve(const cam_image_t * s, uint8_t out[1024]) {
	static const int px[] = {0, 32, 64, 128, 256, 511, 767, 1023}, py[] = {0, 44, 71, 117, 174, 225, 246, 255};
	const int n = sizeof(px) / sizeof(px[0]);
	double k = 1 + 0.15 * s->contrast, g = 1 - 0.15 * s->brightness;
	for(int i = 0, seg = 0; i < 1024; i++) {
		while(seg < n - 2 && i > px[seg + 1]) seg++;
		/* monotone cubic (Hermite with averaged secant slopes) between the points */
		double x0 = px[seg], x1 = px[seg + 1], y0 = py[seg], y1 = py[seg + 1], h = x1 - x0, t = (i - x0) / h;
		double d = (y1 - y0) / h;
		double m0 = seg ? ((y0 - py[seg - 1]) / (x0 - px[seg - 1]) + d) / 2 : d;
		double m1 = seg < n - 2 ? (d + (py[seg + 2] - y1) / (px[seg + 2] - x1)) / 2 : d;
		if(m0 > 3 * d) m0 = 3 * d;
		if(m1 > 3 * d) m1 = 3 * d;
		double t2 = t * t, t3 = t2 * t;
		double v = (2 * t3 - 3 * t2 + 1) * y0 + (t3 - 2 * t2 + t) * h * m0 + (-2 * t3 + 3 * t2) * y1 + (t3 - t2) * h * m1;
		v = (v - 128) * k + 128;
		v = v < 0 ? 0 : v > 255 ? 255 : v;
		v = 255 * pow(v / 255, g);
		if(s->effect == FX_NEGATIVE) v = 255 - v;
		out[i] = (uint8_t)lround(v);
	}
}

static void preview_tone(cam_t * c, const cam_image_t * s) {
	static struct omap3isp_prev_gtables g;
	uint8_t t[1024];
	cam_tone_curve(s, t);
	for(int i = 0; i < OMAP3ISP_PREV_GAMMA_TBL_SIZE; i++) g.red[i] = g.green[i] = g.blue[i] = t[i];
	struct omap3isp_prev_update_config u = {.update = OMAP3ISP_PREV_GAMMA, .flag = OMAP3ISP_PREV_GAMMA, .gamma = &g};
	xioctl(c->prev, VIDIOC_OMAP3ISP_PRV_CFG, &u);
}

/* Sharpness: the preview engine's luma enhancement (off by default in the driver). 128 entries of offset
 * (bits 19:10) and slope (bits 9:0, the step to the next offset), both signed 10-bit: a curve over the
 * horizontal high-pass value that raises edges up to +30 and lowers them down to -20 at gain 16, with
 * coring around zero and a taper for strong edges. gain16: 8 soft, 16 normal, 32 strong. */
static void preview_sharpness(cam_t * c, enum cam_level lv) {
	static const short knots[][2] = {{0, -1}, {28, -1}, {47, -20}, {57, -20}, {62, 0}, {65, 0}, {71, 30},
	                                  {82, 30}, {111, 1}, {127, 1}};
	static struct omap3isp_prev_luma luma;
	struct omap3isp_prev_update_config u = {.update = OMAP3ISP_PREV_LUMAENH};
	if(lv != LV_OFF) {
		int gain16 = lv == LV_LOW ? 8 : lv == LV_HIGH ? 32 : 16, off[OMAP3ISP_PREV_YENH_TBL_SIZE];
		for(unsigned k = 0; k + 1 < sizeof(knots) / sizeof(knots[0]); k++)
			for(int i = knots[k][0]; i <= knots[k + 1][0]; i++) {
				int v = (knots[k][1] + (knots[k + 1][1] - knots[k][1]) * (i - knots[k][0]) /
				         (knots[k + 1][0] - knots[k][0])) * gain16;
				off[i] = (v >= 0 ? v + 8 : v - 8) / 16;
			}
		for(int i = 0; i < OMAP3ISP_PREV_YENH_TBL_SIZE; i++) {
			int sl = i + 1 < OMAP3ISP_PREV_YENH_TBL_SIZE ? off[i + 1] - off[i] : 0;
			luma.table[i] = (uint32_t)(off[i] & 0x3ff) << 10 | (uint32_t)(sl & 0x3ff);
		}
		u.flag = OMAP3ISP_PREV_LUMAENH;
		u.luma = &luma;
	}
	xioctl(c->prev, VIDIOC_OMAP3ISP_PRV_CFG, &u);
}

/* Noise filter on the raw data (on by default: spread 3, thresholds 16 and 31): stronger = more smoothing */
static void preview_noise(cam_t * c, enum cam_level lv) {
	static const uint8_t lo[LVL_N] = {0, 8, 16, 32}, hi[LVL_N] = {0, 15, 31, 31};
	static struct omap3isp_prev_nf nf;
	struct omap3isp_prev_update_config u = {.update = OMAP3ISP_PREV_NF};
	if(lv != LV_OFF) {
		nf.spread = 3;
		for(int i = 0; i < OMAP3ISP_PREV_NF_TBL_SIZE; i++) nf.table[i] = i < 32 ? lo[lv] : hi[lv];
		u.flag = OMAP3ISP_PREV_NF;
		u.nf = &nf;
	}
	xioctl(c->prev, VIDIOC_OMAP3ISP_PRV_CFG, &u);
}

/* white balance presets: gains for R and B (G = 1), measured on this sensor only roughly */
static const float wb_preset[WB_N][2] = {
	[WB_DAYLIGHT] = {1.60f, 1.15f}, [WB_CLOUDY] = {1.80f, 1.05f},
	[WB_TUNGSTEN] = {0.85f, 2.90f}, [WB_FLUORESCENT] = {1.25f, 1.90f},
};

void cam_set_image(cam_t * c, const cam_image_t * s) {
	cam_image_t old = c->img;
	bool first = !c->applied;
	c->applied = true;
	c->img = *s;
	if(first || old.effect != s->effect) preview_colour(c, s->effect);
	if(s->wb != WB_AUTO) {
		c->wb_r = wb_preset[s->wb][0];
		c->wb_b = wb_preset[s->wb][1];
		preview_wb(c, c->wb_r, c->wb_b);
	}
	if(first || old.contrast != s->contrast || old.brightness != s->brightness ||
	   (old.effect == FX_NEGATIVE) != (s->effect == FX_NEGATIVE))
		preview_tone(c, s);
	if(first || old.sharpness != s->sharpness) preview_sharpness(c, s->sharpness);
	if(first || old.denoise != s->denoise) preview_noise(c, s->denoise);
	if(s->iso != ISO_AUTO) {	/* a fixed gain: the exposure follows on the next frames */
		static const int iso_gain[ISO_N] = {0, 32, 64, 128, 256, 512};
		c->gain = iso_gain[s->iso];
		set_ctrl(c->sens, V4L2_CID_ANALOGUE_GAIN, c->gain);
	}
}

/* ---------- streams ---------- */

static void stream_stop(struct stream * s) {
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if(s->fd < 0) return;
	xioctl(s->fd, VIDIOC_STREAMOFF, &type);
	for(int i = 0; i < s->nbuf; i++) munmap(s->mem[i], s->len[i]);
	struct v4l2_requestbuffers rb = {.count = 0, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
	xioctl(s->fd, VIDIOC_REQBUFS, &rb);	/* the buffers go back to the ISP's area */
	close(s->fd);
	s->fd = -1;
	s->nbuf = 0;
}

static int stream_start(struct stream * s, const char * dev, int w, int h, uint32_t fourcc, int nbuf) {
	memset(s, 0, sizeof(*s));
	s->fd = open(dev, O_RDWR | O_CLOEXEC);
	if(s->fd < 0) { snprintf(err, sizeof(err), "%s: %s", dev, strerror(errno)); return -1; }
	struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
	f.fmt.pix.width = (unsigned)w;
	f.fmt.pix.height = (unsigned)h;
	f.fmt.pix.pixelformat = fourcc;
	f.fmt.pix.field = V4L2_FIELD_NONE;
	if(xioctl(s->fd, VIDIOC_S_FMT, &f) < 0) { snprintf(err, sizeof(err), "S_FMT: %s", strerror(errno)); goto fail; }
	s->w = (int)f.fmt.pix.width, s->h = (int)f.fmt.pix.height, s->bpl = (int)f.fmt.pix.bytesperline;
	struct v4l2_requestbuffers rb = {.count = (unsigned)nbuf, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
	                                 .memory = V4L2_MEMORY_MMAP};
	if(xioctl(s->fd, VIDIOC_REQBUFS, &rb) < 0 || rb.count < 1) {
		snprintf(err, sizeof(err), "no buffer for %dx%d: %s", w, h, strerror(errno));
		goto fail;
	}
	for(unsigned i = 0; i < rb.count && i < 4; i++) {
		struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i};
		if(xioctl(s->fd, VIDIOC_QUERYBUF, &b) < 0) goto fail;
		s->len[i] = b.length;
		s->mem[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, b.m.offset);
		if(s->mem[i] == MAP_FAILED) goto fail;
		s->nbuf = (int)i + 1;
		if(xioctl(s->fd, VIDIOC_QBUF, &b) < 0) goto fail;
	}
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if(xioctl(s->fd, VIDIOC_STREAMON, &type) < 0) { snprintf(err, sizeof(err), "STREAMON: %s", strerror(errno)); goto fail; }
	return 0;
fail:
	stream_stop(s);
	return -1;
}

/* the next good frame, copied out of the uncached buffer; skip: frames to drop first */
static int stream_grab(struct stream * s, uint8_t * to, int skip, int timeout_ms) {
	for(;;) {
		struct pollfd p = {.fd = s->fd, .events = POLLIN};
		if(poll(&p, 1, timeout_ms) <= 0) { snprintf(err, sizeof(err), "no frame"); return -1; }
		struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
		if(xioctl(s->fd, VIDIOC_DQBUF, &b) < 0) return -1;
		bool ok = !(b.flags & V4L2_BUF_FLAG_ERROR) && skip-- <= 0;
		if(ok) memcpy(to, s->mem[b.index], (size_t)s->bpl * s->h);
		if(xioctl(s->fd, VIDIOC_QBUF, &b) < 0) return -1;
		if(ok) return 0;
	}
}

/* ---------- open / close ---------- */

cam_t * cam_open(void) {
	cam_t * c = calloc(1, sizeof(*c));
	if(!c) return NULL;
	c->vs.fd = -1;
	c->ccdc = c->prev = c->sens = c->afd = -1;
	c->zoom = 1;
	c->wb_r = 1.6, c->wb_b = 1.2;
	c->dg = 1;
	if(mc_open(&c->mc, "/dev/media0")) {
		snprintf(err, sizeof(err), "no camera: /dev/media0 (camera driver not loaded)");
		free(c);
		return NULL;
	}
	char pa[64];
	snprintf(pa, sizeof(pa), "%s pixel_array 0-0010", c->mc.sensor);
	/* the sensor's bus and address from its entity name ("... 0-0010"): the lens registers */
	c->i2c = -1;
	{
		int bus, addr;
		const char * s = strrchr(pa, ' ');
		if(s && sscanf(s + 1, "%d-%x", &bus, &addr) == 2) {
			char p[32];
			snprintf(p, sizeof(p), "/dev/i2c-%d", bus);
			c->i2c = open(p, O_RDWR | O_CLOEXEC);
			c->i2c_addr = addr;
		}
	}
	c->ccdc = subdev_open(c, "OMAP3 ISP CCDC");
	c->prev = subdev_open(c, "OMAP3 ISP preview");
	c->sens = subdev_open(c, pa);
	c->afd = subdev_open(c, "OMAP3 ISP AF");
	fl_guard(c);
	if(c->ccdc < 0 || c->prev < 0 || c->sens < 0 || !c->mc.sensor[0]) {
		snprintf(err, sizeof(err), "no camera sensor (%s)", c->mc.sensor[0] ? c->mc.sensor : "not found");
		cam_close(c);
		return NULL;
	}
	ccdc_black(c, BLACK);
	/* the shortest line the sensor allows (ccs leaves 5338 clocks; 2730 doubles the frame rate and the
	 * scaled 1296-pixel lines, and even full 2608-pixel ones, fit the CCP2 link) and the shortest frame */
	int hb_min;
	c->hb = get_ctrl(c->sens, V4L2_CID_HBLANK, &hb_min, NULL);
	if(c->hb >= 0 && set_ctrl(c->sens, V4L2_CID_HBLANK, hb_min) == 0) c->hb = hb_min;
	if(c->hb < 0) c->hb = 2730;
	c->line_s = (SENSOR_COLS + c->hb) / PIXEL_RATE;
	c->rows = SENSOR_ROWS;	/* until the viewfinder starts */
	frame_limits(c);
	c->vb = VB_MIN;
	set_ctrl(c->sens, V4L2_CID_VBLANK, c->vb);
	c->exp = get_ctrl(c->sens, V4L2_CID_EXPOSURE, NULL, NULL);
	c->gain = get_ctrl(c->sens, V4L2_CID_ANALOGUE_GAIN, NULL, NULL);
	if(c->exp <= 0) c->exp = 1000;
	if(c->gain < GAIN_MIN) c->gain = GAIN_MIN;
	preview_wb(c, c->wb_r, c->wb_b);
	return c;
}

void cam_close(cam_t * c) {
	if(!c) return;
	fl_off(c);	/* before the slow end of a video file */
	if(c->vid) cam_rec_stop(c);
	cam_view_stop(c);
	h3a_off(c);
	if(c->ccdc >= 0) close(c->ccdc);
	if(c->afd >= 0) close(c->afd);
	free(c->h3a_buf);
	if(c->i2c >= 0) close(c->i2c);
	if(c->prev >= 0) close(c->prev);
	if(c->sens >= 0) close(c->sens);
	mc_close(&c->mc);
	free(c->frame);
	free(c);
}

/* ---------- viewfinder ---------- */

static void view_window(cam_t * c, struct cam_geom * g) {
	g->crop_w = (int)(VIEW_CROP_W / c->zoom) & ~1;
	g->crop_h = (int)(VIEW_CROP_H / c->zoom) & ~1;
}

/* the ccs quirk's switch: written when on >= 0, then read back */
int cam_binning(int on) {
	if(on >= 0) {
		int fd = open(BIN_PARAM, O_WRONLY | O_CLOEXEC);
		if(fd >= 0) {
			if(write(fd, on ? "1" : "0", 1) != 1)
				fprintf(stderr, "camera: %s: %s\n", BIN_PARAM, strerror(errno));
			close(fd);
		} else if(errno != ENOENT) {	/* there but not writable (absent: the read below says so) */
			fprintf(stderr, "camera: %s: %s\n", BIN_PARAM, strerror(errno));
		}
	}
	char b[4] = "";
	int fd = open(BIN_PARAM, O_RDONLY | O_CLOEXEC);
	if(fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 && b[0] == 'Y';
}

/* the light a frame of rows readout rows gives per exposure x gain, a full frame's 1 */
static double sens(int rows) { return rows < SENSOR_ROWS ? BIN_SENS : 1.0; }

/* the viewfinder stream about to start reads rows rows (binned 980, else 1960): its frame limits, and after a
 * stream that read another number the light it had, split anew as auto exposure splits it for this frame
 * (carried as it was, an exposure of up to 1970 lines would keep the binned frame as long as a full one: auto
 * exposure leaves a right brightness alone). Sent before the stream starts: the sensor must not get an
 * exposure longer than its frame. */
static void view_rows(cam_t * c, int rows) {
	int from = c->rows;
	c->rows = rows;
	frame_limits(c);
	if(rows != from) ae_apply(c, (double)c->exp * c->gain / GAIN_MIN * c->dg * sens(from) / sens(rows));
}

int cam_view_start(cam_t * c, int w, int h) {
	struct cam_geom g = {.w = w, .h = h};
	view_window(c, &g);
	if(cam_setup(&c->mc, CAM_VIEW, &g, 0)) { snprintf(err, sizeof(err), "camera pipeline: %s", strerror(errno)); return -1; }
	c->prv_w = g.prv_w, c->prv_h = g.prv_h;
	/* binned or scaled: the quirk reads the parameter as the stream starts */
	view_rows(c, cam_binning(-1) > 0 ? VIEW_ROWS : SENSOR_ROWS);
	c->last_seq = (uint32_t)-1;	/* the ISP numbers a new stream's frames from 0: none of them yet */
	if(stream_start(&c->vs, g.video, w, h, V4L2_PIX_FMT_UYVY, NBUF)) return -1;
	if(c->vs.bpl != w * 2 || c->vs.w != w || c->vs.h != h) {
		snprintf(err, sizeof(err), "viewfinder %dx%d (%d bytes per line), not %dx%d", c->vs.w, c->vs.h, c->vs.bpl, w, h);
		stream_stop(&c->vs);
		return -1;
	}
	free(c->frame);
	c->frame = malloc((size_t)w * h * 2);
	/* the first stream: the drive setup and the lens to its far stop; on later restarts (photos, another
	 * video size) the step drive has held the lens where it was: the setup again, no move */
	static bool homed;
	if(!homed) {
		lens_home(c);
		homed = true;
	} else {
		lens_init(c);
	}
	/* an autofocus run on the ISP's statistics goes on: the driver turned them off with the stream */
	if(c->af.state == AF_RUNNING && c->af.hw) h3a_on(c);
	fl_init(c);	/* the flash chip is reachable now, and off */
	return c->frame ? 0 : -1;
}

void cam_view_stop(cam_t * c) {
	fl_check(c);	/* while the bus still has power */
	if(c->pf.state) pf_end(c, "the viewfinder stopped");
	stream_stop(&c->vs);
	c->afd_on = false;	/* the driver turns the AF statistics off with the stream */
}
int cam_view_fd(cam_t * c) { return c->vs.fd; }
int cam_view_w(cam_t * c) { return c->vs.w; }
int cam_view_h(cam_t * c) { return c->vs.h; }

const uint8_t * cam_view_frame(cam_t * c, uint64_t * t_us) {
	if(c->vs.fd < 0) return NULL;
	struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
	struct pollfd p = {.fd = c->vs.fd, .events = POLLIN};
	if(poll(&p, 1, 0) <= 0 || xioctl(c->vs.fd, VIDIOC_DQBUF, &b) < 0) return NULL;
	bool ok = !(b.flags & V4L2_BUF_FLAG_ERROR);
	/* the time the ISP finished the frame: read before the buffer goes back (QBUF clears it) */
	uint64_t t = (uint64_t)b.timestamp.tv_sec * 1000000 + (uint64_t)b.timestamp.tv_usec;
	uint32_t seq = b.sequence;
	/* the dma-contig buffer is mapped uncached: one burst copy, then work on cached memory */
	if(ok) memcpy(c->frame, c->vs.mem[b.index], (size_t)c->vs.w * c->vs.h * 2);
	xioctl(c->vs.fd, VIDIOC_QBUF, &b);
	if(!ok) return NULL;
	c->last_us = t;
	c->last_seq = seq;
	/* the frame rate: frames counted over at least 2 s of wall time */
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if(!c->fps_frames++) c->fps_t0 = now;
	double el = (double)(now.tv_sec - c->fps_t0.tv_sec) + (now.tv_nsec - c->fps_t0.tv_nsec) / 1e9;
	if(el >= 2) {
		c->fps = (float)((c->fps_frames - 1) / el);
		c->fps_frames = 1;
		c->fps_t0 = now;
	}
	if(t_us) *t_us = t;
	return c->frame;
}

void cam_zoom(cam_t * c, float z) {
	z = z < 1 ? 1 : z > 4 ? 4 : z;
	if(fabsf(z - c->zoom) < 0.01f) return;
	c->zoom = z;
	if(c->vs.fd < 0) return;
	/* the resizer takes a new input window while streaming (same output size) */
	int w = (int)(VIEW_CROP_W / z) & ~1, h = (int)(VIEW_CROP_H / z) & ~1;
	w = w > c->prv_w ? c->prv_w : w;
	h = h > c->prv_h ? c->prv_h : h;
	int x = (c->prv_w - w) / 2 & ~1, y = (c->prv_h - h) / 2 & ~1;
	mc_sel(&c->mc, "OMAP3 ISP resizer", 0, V4L2_SEL_TGT_CROP, &x, &y, &w, &h);
}

float cam_zoom_get(cam_t * c) { return c->zoom; }

/* ---------- focus ---------- */

static uint64_t now_us(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);	/* the clock of the frame times too */
	return (uint64_t)t.tv_sec * 1000000 + (uint64_t)(t.tv_nsec / 1000);
}

/* one sensor register over I2C (16-bit address), next to the ccs driver: each access is a single transfer,
 * which the adapter serialises with the driver's own */
static int sreg_write(cam_t * c, uint16_t reg, uint8_t v) {
	uint8_t b[3] = {(uint8_t)(reg >> 8), (uint8_t)reg, v};
	struct i2c_msg m = {.addr = (uint16_t)c->i2c_addr, .flags = 0, .len = 3, .buf = b};
	struct i2c_rdwr_ioctl_data d = {.msgs = &m, .nmsgs = 1};
	return c->i2c >= 0 && ioctl(c->i2c, I2C_RDWR, &d) == 1 ? 0 : -1;
}

static int sreg_read(cam_t * c, uint16_t reg) {
	uint8_t a[2] = {(uint8_t)(reg >> 8), (uint8_t)reg}, v = 0;
	struct i2c_msg m[2] = {{.addr = (uint16_t)c->i2c_addr, .flags = 0, .len = 2, .buf = a},
	                       {.addr = (uint16_t)c->i2c_addr, .flags = I2C_M_RD, .len = 1, .buf = &v}};
	struct i2c_rdwr_ioctl_data d = {.msgs = m, .nmsgs = 2};
	return c->i2c >= 0 && ioctl(c->i2c, I2C_RDWR, &d) == 2 ? v : -1;
}

/* until the drive has finished its move (0x3130 bit 6, set by the order, clears when done), at most 0.2 s */
static void lens_wait(cam_t * c) {
	uint64_t t0 = now_us();
	for(;;) {
		int v = sreg_read(c, 0x3130);
		if(v < 0 || !(v & 0x40) || now_us() - t0 > 200000) return;
	}
}

/* moves of this many steps or more go as double steps: the drive makes them at the same rate, so twice as
 * fast (Symbian uses them only beyond the 511 a single order can count) */
static int lens_double = 128;
void cam_lens_double(int from) { lens_double = from < 2 ? 2 : from; }

/* a move of the lens drive: direction, a step count (9 bits), single or double steps, go. A move ordered
 * while the drive still runs would be lost: the last one is waited for first (it has long ended, except
 * for moves ordered by hand in quick succession). Returns the distance it moves (an odd one in double
 * steps comes out a step short), -1 on an I2C error. */
static int lens_move(cam_t * c, bool up, int steps) {
	int step = steps >= lens_double || steps > 511 ? 2 : 1, n = steps / step;
	if(n > 511) n = 511;
	if(n <= 0) return 0;
	int dir = up ? 0x01 : 0x21;
	lens_wait(c);
	if(sreg_write(c, 0x3130, 1) || sreg_write(c, 0x3135, 0) || sreg_write(c, 0x3136, 3) ||
	   sreg_write(c, 0x3137, (uint8_t)(n >> 8 & 1)) || sreg_write(c, 0x3138, (uint8_t)n) ||
	   sreg_write(c, 0x3141, 0) || sreg_write(c, 0x3142, (uint8_t)step) || sreg_write(c, 0x3130, (uint8_t)dir) ||
	   sreg_write(c, 0x3130, (uint8_t)(dir | 0x41)))
		return -1;
	c->lens_done_us = now_us() + LENS_US0 + (uint64_t)n * LENS_US_STEP;
	return n * step;
}

/* the drive's setup, as Symbian does it before the first move after the sensor powered up */
static void lens_init(cam_t * c) {
	sreg_write(c, 0x3146, 0);
	sreg_write(c, 0x3130, 3);
	sreg_write(c, 0x3131, 0);
	sreg_write(c, 0x3132, 0);
	sreg_write(c, 0x3130, 0);
	sreg_write(c, 0x3146, 0x40);	/* Symbian: the module's own byte when its data says so, else 0x40 */
}

/* the lens against its far stop, ordered a little further than the way there: the drive counts steps and
 * its position cannot be read back, at the stop it is exact again */
static void lens_park(cam_t * c) {
	int steps = c->lens + 64;
	lens_move(c, false, steps > 1022 ? 1022 : steps);
	c->lens = 0;
}

/* the setup and the lens to its far stop from wherever it is (the whole range) */
static void lens_home(cam_t * c) {
	lens_init(c);
	c->lens = CAM_FOCUS_MAX;
	lens_park(c);
	lens_wait(c);
}

static int lens_goto(cam_t * c, int pos) {
	pos = pos < 0 ? 0 : pos > CAM_FOCUS_MAX ? CAM_FOCUS_MAX : pos;
	if(pos == c->lens) return 0;
	bool up = pos > c->lens;
	int d = lens_move(c, up, up ? pos - c->lens : c->lens - pos);
	if(d < 0) return -1;
	c->lens += up ? d : -d;
	return 0;
}

static void af_log(cam_t * c, const char * what);

/* the lens moved by hand (or the drive timed) ends autofocus */
static void af_stop(cam_t * c) {
	if(c->af.state != AF_RUNNING) return;
	c->af.state = AF_IDLE;
	h3a_off(c);
	af_log(c, "stopped");
}

int cam_focus_set(cam_t * c, int pos) {
	af_stop(c);
	return lens_goto(c, pos);
}

int cam_focus_get(cam_t * c) { return c->lens; }

void cam_af_window(int w, int h, int * x, int * y, int * ww, int * wh) {
	*ww = w / 3, *wh = h / 3, *x = (w - *ww) / 2, *y = (h - *wh) / 2;
}

/* sharpness of the centre: gradient energy of Y, divided by the mean brightness squared so that the
 * exposure moving at the same time does not count */
static float focus_measure(const uint8_t * f, int w, int h) {
	int x0, y0, ww, wh;
	cam_af_window(w, h, &x0, &y0, &ww, &wh);
	double e = 0, s = 0;
	int n = 0;
	for(int y = y0; y < y0 + wh - 1; y++) {
		const uint8_t * r = f + (size_t)(y * w + x0) * 2 + 1, * d = r + (size_t)w * 2;	/* Y bytes */
		for(int x = 0; x < ww - 1; x++, r += 2, d += 2) {
			int gx = r[2] - r[0], gy = d[0] - r[0];
			e += gx * gx + gy * gy;
			s += r[0];
			n++;
		}
	}
	double m = n ? s / n : 0;
	return n ? (float)(1000 * e / n / (m * m + 64)) : 0;
}

/* ---------- the ISP's AF statistics (H3A) ---------- */

/* The AF engine of the ISP's H3A block takes the sensor's data as it enters the CCDC (raw Bayer, 1296 x 976 in
 * the viewfinder mode: four times the viewfinder's resolution each way) and, for each paxel of a grid, sums the
 * absolute output of two horizontal IIR filters. The grid here covers the AF window (the centre third of the
 * field). The driver hands out a buffer per frame through STAT_REQ (the oldest it has first), marked with the
 * frame's number, which the viewfinder's buffer of that frame carries too. The coefficient format and the
 * layout of the 12 words per paxel are set from tests on the phone (cam_h3a_debug changes them). */
#define H3A_WORDS 12

static struct {
	uint16_t c0[11], c1[11];	/* the two IIR filters' coefficients, 12 bits each */
	int rgb_pos;			/* enum omap3isp_h3a_af_rgbpos */
	unsigned fv_mask, sum_mask;	/* the words of a paxel summed for the sharpness and the brightness */
	float detail;			/* the least sharpness that is a picture */
	bool dump;			/* log the 12 words (summed over the paxels) of each measurement */
} h3a_par = {
	/* a guess until tested: [0] gain, [1] [2] feedback and [3] [4] [5] feed-forward of the first biquad,
	 * [6]..[10] the second; signed, 6 fraction bits. Filter 0: a first difference, filter 1: a second one */
	.c0 = {64, 0, 0, 64, 0xfc0, 0, 0, 0, 64, 0, 0},
	.c1 = {64, 0, 0, 64, 0xf80, 64, 0, 0, 64, 0, 0},
	.rgb_pos = OMAP3ISP_AF_GR_BG_BAYER,
	/* filter 0 of green and red (blue is weak under warm light and only adds noise) over their sums */
	.fv_mask = 1 << 1 | 1 << 5, .sum_mask = 1 << 0 | 1 << 4,
	.detail = 0,
};

/* the frame size the CCDC takes in */
static int ccdc_size(cam_t * c, int * w, int * h) {
	struct v4l2_subdev_format f = {.which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = 0};
	if(xioctl(c->ccdc, VIDIOC_SUBDEV_G_FMT, &f) < 0) return -1;
	*w = (int)f.format.width, *h = (int)f.format.height;
	return 0;
}

/* the engine set on the AF window and turned on; false when it cannot be */
static bool h3a_on(cam_t * c) {
	int fw, fh;
	if(c->afd < 0 || c->afd_bad || ccdc_size(c, &fw, &fh)) return false;
	/* the centre third of the field the viewfinder shows (with the zoom), on the CCDC's frame */
	int ww = (int)(VIEW_CROP_W / c->zoom / 3), wh = (int)(VIEW_CROP_H / c->zoom / 3), hc = 8, vc = 6;
	int pw = ww / hc & ~1, ph = wh / vc & ~1;
	while(pw < 16 && hc > 1) pw = ww / --hc & ~1;
	pw = pw < 16 ? 16 : pw > 254 ? 254 : pw;
	ph = ph < 2 ? 2 : ph > 254 ? 254 : ph;
	struct omap3isp_h3a_af_config cf;
	memset(&cf, 0, sizeof(cf));
	cf.paxel.width = (uint8_t)pw, cf.paxel.height = (uint8_t)ph;
	cf.paxel.h_cnt = (uint8_t)hc, cf.paxel.v_cnt = (uint8_t)vc;
	cf.paxel.line_inc = 2;
	cf.paxel.h_start = (uint16_t)((fw - hc * pw) / 2 & ~1);
	cf.paxel.v_start = (uint16_t)((fh - vc * ph) / 2 & ~1);
	/* the filters start a little before the first paxel, so they have settled there (PAXSH >= IIRSH + 2) */
	cf.iir.h_start = (uint16_t)(cf.paxel.h_start > 34 ? cf.paxel.h_start - 32 : 0);
	memcpy(cf.iir.coeff_set0, h3a_par.c0, sizeof(cf.iir.coeff_set0));
	memcpy(cf.iir.coeff_set1, h3a_par.c1, sizeof(cf.iir.coeff_set1));
	cf.rgb_pos = (enum omap3isp_h3a_af_rgbpos)h3a_par.rgb_pos;
	cf.fvmode = OMAP3ISP_AF_MODE_SUMMED;
	/* buffers for the largest grid from the start: the driver cannot make them bigger while the engine is
	 * still turning off after the last run (EBUSY) */
	cf.buf_size = 8 * 6 * OMAP3ISP_AF_PAXEL_SIZE;
	if(xioctl(c->afd, VIDIOC_OMAP3ISP_AF_CFG, &cf) < 0) {
		fprintf(stderr, "camera: AF statistics: configuration %dx%d paxels of %dx%d at %d,%d: %s\n", hc, vc, pw, ph,
		        cf.paxel.h_start, cf.paxel.v_start, strerror(errno));
		if(errno != EBUSY) c->afd_bad = true;	/* busy: this run on the viewfinder, the next one tries again */
		return false;
	}
	c->h3a_cc = cf.config_counter;
	if(cf.buf_size > c->h3a_bs) {
		free(c->h3a_buf);
		c->h3a_buf = malloc(cf.buf_size);
		c->h3a_bs = c->h3a_buf ? cf.buf_size : 0;
		if(!c->h3a_buf) return false;
	}
	unsigned long en = 1;
	if(xioctl(c->afd, VIDIOC_OMAP3ISP_STAT_EN, &en) < 0) {
		fprintf(stderr, "camera: AF statistics: enable: %s\n", strerror(errno));
		c->afd_bad = true;
		return false;
	}
	c->afd_on = true;
	return true;
}

static void h3a_off(cam_t * c) {
	if(!c->afd_on) return;
	unsigned long en = 0;
	xioctl(c->afd, VIDIOC_OMAP3ISP_STAT_EN, &en);
	c->afd_on = false;
}

/* the AF statistics of frame fn or a later one: the sharpness, and the 12 words summed over the paxels; false
 * when they have not come yet. Buffers of older frames are passed over on the way. */
static bool h3a_get(cam_t * c, uint32_t fn, float * fv, double w[H3A_WORDS]) {
	bool got = false;
	for(int k = 0; k < 8; k++) {
		struct omap3isp_stat_data d;
		memset(&d, 0, sizeof(d));
		d.buf = c->h3a_buf;
		d.buf_size = (uint32_t)c->h3a_bs;
		if(xioctl(c->afd, VIDIOC_OMAP3ISP_STAT_REQ, &d) < 0) break;	/* EBUSY: no more */
		/* a buffer of the previous configuration still comes after a new one; then older frames */
		if(got || d.config_counter != c->h3a_cc || (int16_t)(uint16_t)(d.frame_number - (uint16_t)fn) < 0) continue;
		double t[H3A_WORDS] = {0};
		for(uint32_t i = 0; i + H3A_WORDS <= d.buf_size / 4; i += H3A_WORDS)
			for(int j = 0; j < H3A_WORDS; j++) t[j] += c->h3a_buf[i + j];
		memcpy(w, t, sizeof(t));
		double s = 0, v = 0;
		for(int j = 0; j < H3A_WORDS; j++) {
			if(h3a_par.fv_mask >> j & 1) v += t[j];
			if(h3a_par.sum_mask >> j & 1) s += t[j];
		}
		*fv = s > 0 ? (float)(1000 * v / s) : 0;
		got = true;
	}
	return got;
}

void cam_af_source(cam_t * c, enum cam_af_src s) { c->af_src = s; }

enum cam_af_src cam_af_source_get(cam_t * c) {
	return c->af_src == AFS_ISP && c->afd >= 0 && !c->afd_bad ? AFS_ISP : AFS_VIEW;
}

/* development: "c0 <11 numbers>", "c1 <11>" (the filters, as the registers take them), "rgb N", "words FV SUM"
 * (bit masks of the 12 words: 0-3 green sum, filter 0, filter 1, 0; 4-7 red; 8-11 blue),
 * "detail X", "dump 0|1", "retry" (use the ISP again after a failure) */
int cam_h3a_debug(cam_t * c, const char * s) {
	int v[11], n = 0, a, b;
	float f;
	if((s[0] == 'c' && (s[1] == '0' || s[1] == '1')) && s[2] == ' ') {
		const char * p = s + 3;
		char * e;
		for(n = 0; n < 11; n++, p = e) {
			long x = strtol(p, &e, 0);
			if(e == p) break;
			v[n] = (int)x;
		}
		if(n != 11) return -1;
		uint16_t * d = s[1] == '0' ? h3a_par.c0 : h3a_par.c1;
		for(int i = 0; i < 11; i++) d[i] = (uint16_t)(v[i] & 0xfff);
	} else if(sscanf(s, "rgb %d", &a) == 1) h3a_par.rgb_pos = a;
	else if(sscanf(s, "words %i %i", &a, &b) == 2 && a > 0 && a < 1 << H3A_WORDS && b > 0 && b < 1 << H3A_WORDS)
		h3a_par.fv_mask = (unsigned)a, h3a_par.sum_mask = (unsigned)b;
	else if(sscanf(s, "detail %f", &f) == 1) h3a_par.detail = f;
	else if(sscanf(s, "dump %d", &a) == 1) h3a_par.dump = a;
	else if(!strcmp(s, "retry")) c->afd_bad = false;
	else return -1;
	fprintf(stderr, "camera: h3a: c0 %d %d %d %d %d %d %d %d %d %d %d, c1 %d %d %d %d %d %d %d %d %d %d %d, rgb %d, words %#x %#x, "
	        "detail %.1f, dump %d\n", h3a_par.c0[0], h3a_par.c0[1], h3a_par.c0[2], h3a_par.c0[3], h3a_par.c0[4],
	        h3a_par.c0[5], h3a_par.c0[6], h3a_par.c0[7], h3a_par.c0[8], h3a_par.c0[9], h3a_par.c0[10], h3a_par.c1[0],
	        h3a_par.c1[1], h3a_par.c1[2], h3a_par.c1[3], h3a_par.c1[4], h3a_par.c1[5], h3a_par.c1[6], h3a_par.c1[7],
	        h3a_par.c1[8], h3a_par.c1[9], h3a_par.c1[10], h3a_par.rgb_pos, h3a_par.fv_mask, h3a_par.sum_mask,
	        (double)h3a_par.detail, h3a_par.dump);
	return 0;
}

/* autofocus: waits for the exposure to settle, then sweeps the range */
enum { AFP_WAIT, AFP_SWEEP };

static double af_seconds(cam_t * c) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)(t.tv_sec - c->af.t0.tv_sec) + (double)(t.tv_nsec - c->af.t0.tv_nsec) / 1e9;
}

static void af_begin(cam_t * c, const int * pos, int n, bool scan) {
	for(int i = 0; i < n; i++) c->af.pos[i] = pos[i];
	c->af.n = n;
	c->af.i = 0;
	c->af.phase = AFP_WAIT;
	c->af.scan = scan;
	c->af.best = -1;
	c->af.worst = 1e30f;
	c->af.wait = c->af.frames = c->af.lat_n = 0;
	c->af.lat_us = 0;
	c->af.curve[0] = 0;
	c->af.have_sig = false;
	c->af.moved = 0;
	c->af.state = AF_RUNNING;
	clock_gettime(CLOCK_MONOTONIC, &c->af.t0);
	c->af.hw = cam_af_source_get(c) == AFS_ISP && h3a_on(c);
	c->af.want_set = false;
	c->af.miss = 0;
}

void cam_af_start(cam_t * c) {
	static const int coarse[] = {0, 128, 256, 384, 512, 640, 768, 896, 1023};
	af_begin(c, coarse, (int)(sizeof(coarse) / sizeof(coarse[0])), false);
}

void cam_af_scan(cam_t * c, int step) {
	int p[AF_MAXPOS], n = 0;
	step = step < 32 ? 32 : step;
	for(int q = 0; q < CAM_FOCUS_MAX; q += step) p[n++] = q;
	p[n++] = CAM_FOCUS_MAX;
	for(int k = n - 2; k >= 0; k--) p[n++] = p[k];	/* and back down */
	af_begin(c, p, n, true);
}

enum cam_af cam_af_state(cam_t * c) { return c->af.state; }

/* one run into the program's log (camera.sh: /tmp/camera.log): the result; the sharpness at each position in
 * the order measured; the time, the frames it took, the exposure it held, how long after a frame's end the
 * lens was told to move */
static void af_log(cam_t * c, const char * what) {
	fprintf(stderr, "camera: %s (%s) %s: lens %d, sharpness %.1f (worst %.1f), %.1f s, %d frames, exposure %.1f ms, "
	        "moves %.0f ms after the frame, picture change up to %.0f%%\ncamera: af curve:%s\n",
	        c->af.scan ? "focus scan" : "autofocus", c->af.hw ? "H3A" : "viewfinder", what, c->lens, (double)c->af.best, (double)c->af.worst,
	        af_seconds(c), c->af.frames, c->exp * c->line_s * 1e3, c->af.lat_n ? c->af.lat_us / 1e3 / c->af.lat_n : 0.0,
	        (double)c->af.moved * 100, c->af.curve);
}

/* the end of a run: its result, the ISP's statistics off, the log */
static void af_done(cam_t * c, enum cam_af st, const char * what) {
	c->af.state = st;
	h3a_off(c);
	af_log(c, what);
}

static void af_move(cam_t * c, int pos) {
	lens_goto(c, pos);
	c->af.lat_us += (double)(now_us() - c->last_us);
	c->af.lat_n++;
}

/* whether the last frame shows the lens at rest: the AF window's top row must have begun its exposure after
 * the move ended. A frame's time is taken when the ISP has finished it (its last row); the sensor reads its
 * rows a line time apart, a viewfinder row (of 980) from two of them (the scaler) or, binned, from one. A
 * quarter of the exposure may overlap the move: that hardly changes the measure and in dim light (exposure
 * about a frame long) it saves a frame per position. */
static bool af_frame_still(cam_t * c) {
	/* the window's first row among the rows the sensor reads */
	int top = c->rows / 2 - (int)(VIEW_CROP_H / 6 * (c->rows / VIEW_ROWS) / c->zoom);
	double read_us = (double)c->last_us - (c->rows - top) * c->line_s * 1e6;
	double exp_us = c->exp * c->line_s * 1e6;
	return read_us - 0.75 * exp_us >= (double)c->lens_done_us + 2000;
}

/* how much the picture changed since the last measurement: the mean Y of 16 x 12 blocks (about 20 pixels
 * each) compared, the mean difference over the mean brightness. Focus hardly changes it (a blur moves
 * little light across such blocks), a moving camera does; the exposure is held during the sweep. */
static float af_change(cam_t * c, const uint8_t * f) {
	int w = c->vs.w, bw = w / AF_SIG_W & ~1, bh = c->vs.h / AF_SIG_H & ~1, n = bw / 2 * (bh / 2);
	uint8_t s[AF_SIG_W * AF_SIG_H];
	double d = 0, m = 0;
	for(int by = 0; by < AF_SIG_H; by++)
		for(int bx = 0; bx < AF_SIG_W; bx++) {
			unsigned sum = 0;
			for(int y = by * bh; y < (by + 1) * bh; y += 2)
				for(int x = bx * bw; x < (bx + 1) * bw; x += 2) sum += f[(size_t)(y * w + x) * 2 + 1];
			int k = by * AF_SIG_W + bx;
			s[k] = (uint8_t)(sum / (unsigned)n);
			d += abs((int)s[k] - (int)c->af.sig[k]);
			m += c->af.sig[k];
		}
	float r = c->af.have_sig && m > 0 ? (float)(d / m) : 0;
	memcpy(c->af.sig, s, sizeof(s));
	c->af.have_sig = true;
	return r;
}

/* the sharpest position: the best of the sweep moved to the top of a parabola through it and its two
 * neighbours, at most half-way to them (at the ends of the range: inwards only). The sharpness changes
 * slowly near its peak (the viewfinder is 1/8 of the sensor's resolution), so measuring more positions
 * there tells less than the noise; the parabola through three is steadier. */
static int af_peak(cam_t * c) {
	const int * x = c->af.pos;
	const float * y = c->af.val;
	int n = c->af.n, b = 0;
	for(int i = 1; i < n; i++)
		if(y[i] > y[b]) b = i;
	if(n < 3) return x[b];
	int i = b == 0 ? 0 : b == n - 1 ? n - 3 : b - 1;
	double d1 = (y[i + 1] - y[i]) / (double)(x[i + 1] - x[i]), d2 = (y[i + 2] - y[i + 1]) / (double)(x[i + 2] - x[i + 1]);
	double a = (d2 - d1) / (x[i + 2] - x[i]);
	if(a >= 0) return x[b];
	double top = -(d1 - a * (x[i] + x[i + 1])) / (2 * a);
	double lo = b > 0 ? (x[b - 1] + x[b]) / 2.0 : x[b], hi = b < n - 1 ? (x[b] + x[b + 1]) / 2.0 : x[b];
	return (int)lround(top < lo ? lo : top > hi ? hi : top);
}

static void af_step(cam_t * c, const uint8_t * f) {
	if(c->af.state != AF_RUNNING) return;
	c->af.frames++;
	if(!c->af.scan && af_seconds(c) > AF_TIMEOUT_S) {
		lens_goto(c, AF_FAIL_POS);
		af_done(c, AF_FAIL, "timed out");
		return;
	}
	if(c->af.phase == AFP_WAIT) {
		/* the exposure settles first (when the camera starts it is still finding its level), then cam_auto
		 * holds it until the sweep ends: every position is measured in the same light */
		bool settled = c->ae_still >= AE_EVERY && fabs(c->luma - c->ae_target) < 16;
		if(!settled && c->ae_still < 2 * AE_EVERY && ++c->af.wait < AF_WAIT_MAX) return;
		c->af.phase = AFP_SWEEP;
		lens_park(c);	/* each sweep starts from the far stop, where the position is exact */
		af_move(c, c->af.pos[0]);
		return;
	}
	float v;
	double w[H3A_WORDS] = {0};
	if(c->af.hw) {
		/* the ISP's statistics of the first frame with the lens at rest (or of a later one: also at rest) */
		if(!c->af.want_set) {
			if(!af_frame_still(c)) return;
			c->af.want = c->last_seq;
			c->af.want_set = true;
		}
		if(!h3a_get(c, c->af.want, &v, w)) {
			if(++c->af.miss < 6) return;
			/* they do not come: the sweep again, on the viewfinder */
			fprintf(stderr, "camera: AF statistics for frame %u do not come: autofocus measures the viewfinder\n",
			        (unsigned)c->af.want);
			c->afd_bad = true;
			h3a_off(c);
			c->af.hw = false;
			c->af.i = 0;
			c->af.best = -1;
			c->af.worst = 1e30f;
			c->af.curve[0] = 0;
			c->af.have_sig = false;
			lens_park(c);
			af_move(c, c->af.pos[0]);
			return;
		}
		c->af.miss = 0;
	} else {
		if(!af_frame_still(c)) return;
		v = focus_measure(f, c->vs.w, c->vs.h);
	}
	c->af.want_set = false;
	float ch = af_change(c, f);
	if(ch > c->af.moved) c->af.moved = ch;
	size_t l = strlen(c->af.curve);
	snprintf(c->af.curve + l, sizeof(c->af.curve) - l, " %d:%.1f/%.0f", c->af.pos[c->af.i], (double)v, (double)ch * 100);
	if(c->af.hw && h3a_par.dump)
		fprintf(stderr, "camera: h3a %4d: %.0f %.0f %.0f %.0f  %.0f %.0f %.0f %.0f  %.0f %.0f %.0f %.0f\n", c->af.pos[c->af.i],
		        w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
	c->af.val[c->af.i] = v;
	if(v > c->af.best) { c->af.best = v; c->af.best_pos = c->af.pos[c->af.i]; }
	if(v < c->af.worst) c->af.worst = v;
	if(++c->af.i < c->af.n) {
		af_move(c, c->af.pos[c->af.i]);
		return;
	}
	if(c->af.scan) {
		lens_goto(c, c->af.best_pos);
		af_done(c, AF_OK, "ok");
		return;
	}
	/* the camera moved during the sweep: the curve is the scene changing, not the focus */
	if(c->af.moved > AF_MOVED) {
		lens_goto(c, AF_FAIL_POS);
		af_done(c, AF_FAIL, "failed, the camera moved");
		return;
	}
	/* no peak: a flat scene (a wall, the dark) -> far, which suits most such shots */
	if(c->af.best < (c->af.hw ? h3a_par.detail : AF_DETAIL) || c->af.best < c->af.worst * 1.15f) {
		lens_goto(c, AF_FAIL_POS);
		af_done(c, AF_FAIL, "no detail");
		return;
	}
	lens_goto(c, af_peak(c));
	af_done(c, AF_OK, "ok");
}

/* development: the drive's speed. From the far stop, moves of several lengths up and back down, each timed
 * until the drive reports it done; logged as +steps:ms -steps:ms. Blocks for a second or so. */
void cam_lens_timing(cam_t * c) {
	static const int steps[] = {8, 16, 32, 64, 128, 256, 511, 512, 1022};
	char b[400];
	int n = 0;
	af_stop(c);
	lens_park(c);
	lens_wait(c);
	for(size_t k = 0; k < sizeof(steps) / sizeof(steps[0]); k++)
		for(int up = 1; up >= 0; up--) {
			uint64_t t0 = now_us();
			lens_move(c, up, steps[k]);
			lens_wait(c);
			n += snprintf(b + n, sizeof(b) - (size_t)n, " %c%d:%.1f", up ? '+' : '-', steps[k],
			              (double)(now_us() - t0) / 1e3);
		}
	c->lens = 0;
	fprintf(stderr, "camera: lens timing (steps:ms):%s\n", b);
}

/* ---------- auto exposure and white balance ---------- */

static bool exposure_set(cam_t * c, int exp, int gain, int vb) {
	bool changed = exp != c->exp || gain != c->gain || vb != c->vb;
	if(vb != c->vb) {
		if(vb > c->vb) set_ctrl(c->sens, V4L2_CID_VBLANK, vb);	/* the longer frame first */
		set_ctrl(c->sens, V4L2_CID_EXPOSURE, exp);
		if(vb < c->vb) set_ctrl(c->sens, V4L2_CID_VBLANK, vb);
		c->vb = vb;
	} else if(exp != c->exp) {
		set_ctrl(c->sens, V4L2_CID_EXPOSURE, exp);
	}
	if(gain != c->gain) set_ctrl(c->sens, V4L2_CID_ANALOGUE_GAIN, gain);
	c->exp = exp, c->gain = gain;
	return changed;
}

/* the longest frame auto exposure makes (FRAME_MAX_S, smooth video VIDEO_FRAME_MAX_S), as vertical blanking after
 * the stream's rows */
static void frame_limits(cam_t * c) {
	c->vb_max = (int)((c->smooth ? VIDEO_FRAME_MAX_S : FRAME_MAX_S) / c->line_s) - c->rows;
	if(c->vb_max < VB_MIN) c->vb_max = VB_MIN;
}

/* total = lines x gain x digital gain (in lines at x1), split for the stream's rows: exposure first (up to the
 * frame), then gain, then longer frames (up to vb_max), then, in smooth video, the ISP's digital gain (dg may be
 * NULL) */
static void ae_split(cam_t * c, double total, int * exp_, int * gain_, int * vb_, double * dg_) {
	int gmax = c->img.iso == ISO_AUTO ? GAIN_MAX : c->gain, gmin = c->img.iso == ISO_AUTO ? GAIN_MIN : c->gain;
	double dg = 1;
	int lim = c->rows + VB_MIN - 4, vb = VB_MIN, exp, gain = gmin;
	/* anti-banding: under 50 Hz lights the brightness pulses at 100 Hz; whole 10 ms periods do not band */
	int step = (int)(0.01 / c->line_s);
	/* binned, the longest exposure in the shortest frame (990 lines) floors to 840 below: the gain is worked
	 * out for the 840 sent. For 990 the floor lost 15% of the light, past the dead zone: auto exposure stayed
	 * dark, its gain often changing every time (autofocus waits for it to settle). A full frame keeps its
	 * 1970 (1890 sent, 4%) as before */
	if(c->img.antibanding && c->rows < SENSOR_ROWS && lim >= step) lim = lim / step * step;
	if(total * GAIN_MIN / gmin <= lim) {
		exp = (int)(total * GAIN_MIN / gmin);
	} else if(total <= (double)lim * gmax / GAIN_MIN) {
		exp = lim;
		gain = (int)(total / lim * GAIN_MIN);
	} else {
		gain = gmax;
		double e = total * GAIN_MIN / gmax;
		int emax = c->rows + c->vb_max - 4;
		if(e > emax) {
			if(c->smooth) dg = e / emax > DG_MAX ? DG_MAX : e / emax;
			e = emax;
		} else if(c->img.antibanding && c->img.iso == ISO_AUTO && e >= step && (int)(e / step) * step < (int)e) {
			/* the frame grows anyway: up to the next whole 10 ms if it fits, the gain down to match (rounded down
			 * below, the full gain could not give back what the rounding lost). Auto ISO only: a fixed ISO is
			 * c->gain itself, lowered here it would become the next step's fixed ISO and drift down */
			int up = ((int)(e / step) + 1) * step;
			if(up <= emax) {
				e = up;
				gain = (int)lround(total * GAIN_MIN / up);
			}
		}
		exp = (int)e;
		vb = exp + 4 - c->rows;
		if(vb < VB_MIN) vb = VB_MIN;
	}
	if(c->img.antibanding && exp >= step) exp = exp / step * step;
	if(exp < 4) exp = 4;
	/* the light the rounding left out (whole 10 ms periods, whole lines) given back as gain: the analogue gain in
	 * auto ISO, then smooth video's digital gain. Without it auto exposure stays up to a 10 ms step dark (at 20 ms
	 * a third): the same rounded exposure comes back every time */
	if(c->img.iso == ISO_AUTO) {
		double g = total * GAIN_MIN / exp / dg;
		if(g > gain) gain = g > gmax ? gmax : (int)lround(g);
	}
	if(c->smooth && dg > 1) {
		double d = total * GAIN_MIN / exp / gain;
		dg = d < 1 ? 1 : d > DG_MAX ? DG_MAX : d;
	}
	gain = gain < GAIN_MIN ? GAIN_MIN : gain > GAIN_MAX ? GAIN_MAX : gain;
	*exp_ = exp, *gain_ = gain, *vb_ = vb;
	if(dg_) *dg_ = dg;
}

/* total (as ae_split) split and sent */
static void ae_apply(cam_t * c, double total) {
	int exp, gain, vb;
	double dg;
	ae_split(c, total, &exp, &gain, &vb, &dg);
	if(exposure_set(c, exp, gain, vb)) c->ae_still = 0;
	if(fabs(dg - c->dg) > 1.0 / 256) {
		c->dg = dg;
		preview_wb(c, c->wb_r, c->wb_b);
		c->ae_still = 0;
	}
}

/* a photo's exposure (lines, gain code, blanking) for its frame of c->rows rows from the light of a viewfinder that
 * read rows_v rows (exp x gain; the ISP's digital gain stays): split as auto exposure splits it for that frame (a
 * full frame after the binned viewfinder: up to 1970 lines before gain, as the scaled viewfinder had it, not the
 * binned 840 with more gain), the light the whole 10 ms of anti-banding leave out given back as gain (else up to
 * 18% darker than the viewfinder showed) */
static void exposure_carry(cam_t * c, int exp, int gain, int rows_v, int * e, int * g, int * vb) {
	double total = (double)exp * gain / GAIN_MIN * sens(rows_v) / sens(c->rows);
	ae_split(c, total, e, g, vb, NULL);	/* it gives the 10 ms rounding's loss back as gain itself (auto ISO) */
}

void cam_auto(cam_t * c, const uint8_t * f) {
	int w = c->vs.w, h = c->vs.h;
	if(!f || w <= 0) return;
	c->n++;
	af_step(c, f);
	pf_step(c, f);
	if(c->fl_torch_on && c->n % 10 == 0) {	/* the video light has no timeout: its faults about once a second */
		fl_faults(c, fl_reg(c, 0x05, -1));
		if(c->fl_bad) fl_off(c);
	}
	/* statistics on a sparse grid: mean Y, clipped share, mean R G B of the mid tones */
	double sy = 0, sr = 0, sg = 0, sb = 0;
	unsigned n = 0, nc = 0, clipped = 0;
	for(int y = 2; y < h; y += h / 60)
		for(int x = 0; x < w; x += w / 40 & ~1) {
			const uint8_t * s = f + (y * w + x) * 2;
			int l = s[1], u = s[0] - 128, v = s[2] - 128;
			sy += l;
			n++;
			if(l > 245) { clipped++; continue; }
			if(l < 12) continue;
			int r = l + (91881 * v >> 16), g = l + ((-22554 * u - 46802 * v) >> 16), b = l + (116130 * u >> 16);
			if(r > 250 || g > 250 || b > 250 || r < 4 || g < 4 || b < 4) continue;
			sr += r, sg += g, sb += b, nc++;
		}
	if(!n) return;
	double my = sy / n, sat = (double)clipped / n;
	c->luma = (float)my;
	c->ae_still++;
	/* autofocus measures every lens position in the same light, the pre-flash compares two frames: exposure and
	 * colour held while they run */
	if((c->af.state == AF_RUNNING && c->af.phase != AFP_WAIT) || c->pf.state || c->n < c->pf.hold_n) return;
	/* grey world, damped: the gains act on linear data, the picture is gamma encoded (~2.2); the new
	 * gains show up a frame or two later */
	if(c->img.wb == WB_AUTO && c->n % AE_EVERY == 1 && my > 30 && nc > n / 8) {
		double kr = pow(sg / sr, 0.6), kb = pow(sg / sb, 0.6);
		kr = kr < 0.9 ? 0.9 : kr > 1.1 ? 1.1 : kr;
		kb = kb < 0.9 ? 0.9 : kb > 1.1 ? 1.1 : kb;
		double nr = c->wb_r * kr, nb = c->wb_b * kb;
		nr = nr < 0.5 ? 0.5 : nr > 7.9 ? 7.9 : nr;
		nb = nb < 0.5 ? 0.5 : nb > 7.9 ? 7.9 : nb;
		if(fabs(nr - c->wb_r) > 1.0 / 64 || fabs(nb - c->wb_b) > 1.0 / 64) {
			c->wb_r = nr, c->wb_b = nb;
			preview_wb(c, nr, nb);
		}
	}
	/* exposure: the target follows the compensation (1/3 EV steps, through the ~2.2 gamma) */
	double target = AE_TARGET * pow(2.0, c->img.ev / 3.0 / 2.2);
	target = target < 20 ? 20 : target > 220 ? 220 : target;
	c->ae_target = target;
	if(c->n % AE_EVERY || fabs(my - target) < 8) return;
	double k = pow(target / (my < 1 ? 1 : my), 1.6);
	if(sat > 0.05 && k > 0.7) k = 0.7;
	k = k < 0.25 ? 0.25 : k > 4 ? 4 : k;
	ae_apply(c, (double)c->exp * c->gain / GAIN_MIN * c->dg * k);
}

/* video in low light: smooth (frames up to VIDEO_FRAME_MAX_S, at least 10 fps, the rest from the ISP's digital gain:
 * darker and noisier) or bright (frames up to FRAME_MAX_S, down to 2.5 fps). The light stays the same at once: a frame
 * longer than the new limit becomes digital gain, digital gain becomes a longer frame. */
void cam_video_smooth(cam_t * c, bool on) {
	if(!c || c->smooth == on) return;
	c->smooth = on;
	frame_limits(c);
	/* the same light split anew for the new limits, as auto exposure splits it (whole 10 ms, the gain first) */
	ae_apply(c, (double)c->exp * c->gain / GAIN_MIN * c->dg);
	c->ae_still = 0;
}

void cam_state(cam_t * c, cam_state_t * st) {
	st->exposure_s = c->exp * c->line_s;
	st->iso = (int)lround(100.0 * c->gain / GAIN_MIN * c->dg);
	st->wb_r = (float)c->wb_r, st->wb_b = (float)c->wb_b;
	st->fps = c->fps;
	st->luma = c->luma;
	st->frame_s = (c->rows + c->vb) * c->line_s;
	st->rows = c->rows;
	st->seq = c->last_seq;
}

/* ---------- the flash: the AS3645A LED driver of the camera module ---------- */

/* AMS AS3645A at 0x30 on the sensor's I2C bus, which is powered with the sensor: the chip answers only while
 * a stream runs. Registers, as the Linux leds-as3645a driver uses them:
 *   0x00 design (model in bits 3..0: 1)      0x01 version
 *   0x02 timer: flash timeout 100 + 50 n ms in bits 3..0
 *   0x03 currents: flash 200 + 20 n mA in bits 7..4, assist light 20 + 20 n mA in bits 2..0, bit 3 LED check
 *   0x04 control: mode in bits 1..0 (1 indicator, 2 assist light, 3 flash), bit 3 output on, bit 2 the
 *        STROBE pin starts the flash, bit 5 the pin's level (not its edge)
 *   0x05 faults, cleared by the read; bit 3 only says one LED is fitted
 * Symbian leaves it at 320 mA, 40 mA, 500 ms and the external strobe. Here the flash starts over I2C (mode
 * flash with the output on) and the chip ends it at the timeout: the sensor reads a frame row by row in about
 * 94 ms (binned 47), so the flash lights whole frames, the frame taken is one exposed inside it from its first
 * row to its last. Before such a photo a weak pre-flash on the viewfinder measures how much the flash adds;
 * that sets the photo's exposure and gain. */
#define FL_ADDR 0x30
#define FL_MA 320		/* the photo's flash: Nokia's current (one LED could take 500) */
#define FL_PRE_MA 200		/* the pre-flash: the lowest flash current */
#define FL_PRE_MS 350		/* the pre-flash's timeout: about 3.5 viewfinder frames (7 binned) */
#define FL_SHOT_MS 350		/* the photo's flash: the frame after the next one, with room */
#define FL_TORCH_MA 40		/* the video light (assist mode: no timeout, turned off by the program); Symbian
				 * leaves 40, the N9's device tree allows 60 for this chip */
#define FL_REST_US 2000000	/* from one flash's end to the next one */
/* the white balance of the flash's own light (red, blue gains; green 1): measured on white paper at 0.5 m
 * (2026-12-10, the flash 95% of the light), the ISP's colour matrix and tone curve undone; the sensor sees the
 * LED as R 0.68, B 0.47 of G (the room's lamps: 0.83 / 2.86 by grey world, the daylight preset is a guess) */
#define FL_WB_R 1.48
#define FL_WB_B 2.12
#define FL_EXP_MAX_S 0.033	/* the longest exposure with the flash (shake), longer only past the gain */
#define FL_AUTO_EG 0.27		/* auto: flash when the scene needs more exposure x gain than this (s x analogue
				 * gain; 1/15 s at x4) in a full frame */

static int fl_reg(cam_t * c, uint8_t reg, int val) {	/* val < 0: a read; returns the byte or -1 */
	uint8_t b[2] = {reg, (uint8_t)val}, v = 0;
	struct i2c_msg m[2] = {{.addr = FL_ADDR, .flags = 0, .len = (uint16_t)(val < 0 ? 1 : 2), .buf = b},
	                       {.addr = FL_ADDR, .flags = I2C_M_RD, .len = 1, .buf = &v}};
	struct i2c_rdwr_ioctl_data d = {.msgs = m, .nmsgs = val < 0 ? 2 : 1};
	if(c->i2c < 0 || ioctl(c->i2c, I2C_RDWR, &d) != (int)d.nmsgs) return -1;
	return val < 0 ? v : 0;
}

/* A process that turns the light off when this program ends in any way, kill -9 included: the chip keeps the
 * video light (assist mode, no timeout) on by itself, and the bus keeps its power for seconds after the
 * stream stops (tried: the light stayed on after kill -9). The kernel tells it of the parent's death
 * (PR_SET_PDEATHSIG, a signal of its own); it ignores the signals meant for the camera program. Forked at
 * cam_open, before any thread; it keeps only the I2C bus open. It shares the camera's argv[0] and exe, so
 * `pidof e72shell-cam` lists it too: kill -9 only the camera's own PID. */
static void fl_guard(cam_t * c) {
	if(c->i2c < 0) return;
	pid_t parent = getpid(), p = fork();
	/* a process group of its own: the shell stops and kills the camera's group (calls, one-touch keys) */
	if(p > 0) setpgid(p, p);
	if(p != 0) {
		c->fl_guard = p;
		return;
	}
	setpgid(0, 0);
	for(int fd = 3; fd < 1024; fd++)
		if(fd != c->i2c) close(fd);
	int sig = SIGRTMIN + 1;
	signal(SIGTERM, SIG_IGN), signal(SIGINT, SIG_IGN), signal(SIGHUP, SIG_IGN);
	signal(SIGUSR1, SIG_IGN), signal(SIGUSR2, SIG_IGN);
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, sig);
	sigprocmask(SIG_BLOCK, &s, NULL);
	prctl(PR_SET_NAME, "camera-light");
	prctl(PR_SET_PDEATHSIG, sig);
	/* the parent stopped (SIGSTOP from the shell: a call, a one-touch key) is alive and keeps the light on:
	 * the light off then too; the camera lights it again when it goes on */
	char path[32], b[160];
	snprintf(path, sizeof(path), "/proc/%d/stat", (int)parent);
	struct timespec tick = {0, 250000000};
	bool stopped = false;
	while(getppid() == parent && sigtimedwait(&s, NULL, &tick) != sig) {
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, b, sizeof(b) - 1) : -1;
		if(fd >= 0) close(fd);
		b[n > 0 ? n : 0] = 0;
		const char * q = strrchr(b, ')');
		bool st = q && q[1] && (q[2] == 'T' || q[2] == 't');
		if(st && !stopped) fl_reg(c, 0x04, 0x01);
		stopped = st;
	}
	fl_reg(c, 0x04, 0x01);
	_exit(0);
}

/* the chip's output off: indicator mode with the output off, as the Linux driver leaves it */
static void fl_off(cam_t * c) {
	if(!c->fl_ok) return;
	fl_reg(c, 0x04, 0x01);
	c->fl_torch_on = false;
}

/* a read of the fault register (it clears it): the LED or the chip too hot, a short, the voltage, the coil's
 * current limit end the flash for this session; bit 4 (the timeout) and bit 3 (one LED) are not faults */
static void fl_faults(cam_t * c, int f) {
	if(f > 0 && (f & 0xe6) && !c->fl_bad) {
		fprintf(stderr, "camera: flash fault %#04x: the flash is off from now on\n", f);
		c->fl_bad = true;
	}
}

/* is it there (model 1) and in a safe state; while the sensor is on */
static void fl_init(cam_t * c) {
	int d = fl_reg(c, 0x00, -1), v = fl_reg(c, 0x01, -1);
	c->fl_ok = d >= 0 && v >= 0 && (d & 0x0f) == 1 && (v >> 4) == 0;
	if(!c->fl_ok) return;
	int f = fl_reg(c, 0x05, -1);
	if(c->fl_seen) fl_faults(c, f);		/* the first time: what Symbian left */
	c->fl_seen = true;
	fl_off(c);
}

/* the currents (flash, assist light) and the timeout set, then the output on in that mode */
static int fl_start(cam_t * c, int mode, int ma, int ms) {
	if(!c->fl_ok || c->fl_bad) return -1;
	int fc = mode == 3 ? (ma - 200) / 20 : 6, ac = mode == 2 ? (ma - 20) / 20 : 1, tc = (ms - 100) / 50;
	fc = fc < 0 ? 0 : fc > 15 ? 15 : fc;
	ac = ac < 0 ? 0 : ac > 7 ? 7 : ac;
	tc = tc < 0 ? 0 : tc > 15 ? 15 : tc;
	fl_faults(c, fl_reg(c, 0x05, -1));
	if(c->fl_bad) {
		fl_off(c);
		return -1;
	}
	if(fl_reg(c, 0x03, fc << 4 | 0x08 | ac) || fl_reg(c, 0x02, tc) || fl_reg(c, 0x04, 0x08 | mode)) {
		fl_off(c);
		return -1;
	}
	return 0;
}

/* the LED rests after a photo's flash (a pre-flash and its photo's flash go together) */
static bool fl_rested(cam_t * c) { return now_us() >= c->fl_rest_us; }

/* a flash (mode 3) of ma for at most ms: when it was lit and the latest it goes out; after a photo's flash
 * (shot) the LED rests */
static int fl_fire(cam_t * c, int ma, int ms, bool shot) {
	if(!fl_rested(c) || fl_start(c, 3, ma, ms)) return -1;
	int tc = (ms - 100) / 50;
	tc = tc < 0 ? 0 : tc > 15 ? 15 : tc;
	c->fl_on_us = now_us();
	c->fl_out_us = c->fl_on_us + (uint64_t)(tc * 50 + 100) * 1000;
	if(shot) c->fl_rest_us = c->fl_out_us + FL_REST_US;
	return 0;
}

/* after a flash: a fault (the LED or the chip too hot, a short, the voltage) ends the flash for this session */
static void fl_check(cam_t * c) {
	if(c->fl_ok) fl_faults(c, fl_reg(c, 0x05, -1));
	fl_off(c);
}

static void pf_end(cam_t * c, const char * why);

void cam_flash_mode(cam_t * c, enum cam_flash m) {
	c->flash = m;
	if(m != FLASH_OFF) return;
	c->pf.use = false;	/* no flash from a plan made before */
	if(c->pf.state) {
		fl_off(c);
		pf_end(c, "the flash was turned off");
	}
}
bool cam_flash_ready(cam_t * c) { return c->fl_ok && !c->fl_bad; }

bool cam_flash_wanted(cam_t * c) {
	if(!cam_flash_ready(c) || c->flash == FLASH_OFF) return false;
	return c->flash == FLASH_ON || c->exp * c->line_s * c->gain / GAIN_MIN * sens(c->rows) > FL_AUTO_EG;
}

void cam_torch(cam_t * c, bool on) {
	if(on && !c->fl_torch_on) c->fl_torch_on = fl_start(c, 2, FL_TORCH_MA, 100) == 0;
	else if(!on && c->fl_torch_on) fl_check(c);
}

/* development: "fire MA MS" one flash, "torch 0|1" the video light, "pre" the pre-flash alone (the plan logged) */
int cam_flash_debug(cam_t * c, const char * s) {
	int a, b;
	if(sscanf(s, "fire %d %d", &a, &b) == 2) {
		int r = fl_fire(c, a, b, true);
		fprintf(stderr, "camera: flash %d mA, %d ms: %s\n", a, b, r ? "not now (resting, a fault or no chip)" : "lit");
	} else if(sscanf(s, "torch %d", &a) == 1) cam_torch(c, a != 0);
	else if(!strcmp(s, "pre")) cam_preflash_start(c);
	else return -1;
	return 0;
}

/* the tone curve backwards: viewfinder Y (0..255) -> linear (0..1) */
static void fl_tone(cam_t * c, uint8_t t[1024]) {	/* the tone curve, as if the colour effect were normal */
	cam_image_t im = c->img;
	im.effect = FX_NORMAL;
	cam_tone_curve(&im, t);
}

static void fl_linear(cam_t * c, float lin[256]) {
	uint8_t t[1024];
	fl_tone(c, t);
	int x = 0;
	for(int y = 0; y < 256; y++) {
		while(x < 1023 && t[x] < y) x++;
		lin[y] = x / 1023.0f;
	}
}

/* the linear brightness of the centre (the middle half each way, where a subject is) */
static double fl_centre(cam_t * c, const uint8_t * f) {
	int w = c->vs.w, h = c->vs.h, inv = c->img.effect == FX_NEGATIVE ? 255 : 0;	/* negative: Y upside down */
	double s = 0;
	int n = 0;
	for(int y = h / 4; y < h * 3 / 4; y += 2)
		for(int x = w / 4; x < w * 3 / 4; x += 2, n++) s += c->pf.lin[abs(inv - f[(size_t)(y * w + x) * 2 + 1])];
	return n ? s / n : 0;
}

void cam_preflash_start(cam_t * c) {
	c->pf.use = false;
	if(!cam_flash_ready(c) || c->vs.fd < 0) return;	/* (no viewfinder: no frames would end it) */
	fl_linear(c, c->pf.lin);
	c->pf.state = PF_AMBIENT;
	c->pf.t0 = now_us();
}

bool cam_preflash_running(cam_t * c) {
	if(c->pf.state && now_us() - c->pf.t0 > 3500000) {	/* the frames stopped coming: end it here */
		fl_off(c);
		pf_end(c, "no frames");
	}
	return c->pf.state != PF_IDLE;
}

/* the photo's exposure with the flash (pf_plan) for a frame of rows readout rows */
static void pf_photo(cam_t * c, int rows, int * exp, int * gain) {
	double need = c->pf.closeup ? 4 * c->line_s : c->pf.need / sens(rows);	/* very close: the least there is */
	double e = FL_EXP_MAX_S, g = need / e, gmax = GAIN_MAX / (double)GAIN_MIN;
	if(c->img.iso != ISO_AUTO) {		/* a fixed ISO stays: only the exposure */
		g = (double)c->pf.gain_v / GAIN_MIN;
		e = need / g;
	} else if(g < 1) {			/* a close subject: a shorter exposure */
		g = 1, e = need;
	} else if(g > gmax) {			/* far, or a weak flash: the gain at the most, then longer */
		g = gmax;
		e = need / g;
	}
	/* the frame kept must begin after the flash goes on (grab_flash): the frame after the next one (frames of
	 * rows + VB_MIN lines) begins its exposure rows + 2 VB_MIN - lines after the first one ended, 108 lines
	 * (5 ms) are left for the flash to light. At most 1880 lines (89 ms) in a full frame, 900 binned. */
	int lim = rows + 2 * VB_MIN - 108, lines = (int)(e / c->line_s + 0.5), step = (int)(0.01 / c->line_s);
	lines = lines < 4 ? 4 : lines > lim ? lim : lines;
	if(c->img.antibanding && c->img.iso == ISO_AUTO && lines >= step && g < gmax) {
		/* whole 10 ms under 50 Hz lamps, as the viewfinder's (the lamps' part of the light would band) */
		int r = lines / step * step;
		g = g * lines / r > gmax ? gmax : g * lines / r;
		lines = r;
	}
	*exp = lines;
	*gain = (int)(g * GAIN_MIN + 0.5);
}

/* the photo's exposure with the flash: the centre without it (la, at the viewfinder's exposure x gain egv) and with
 * the pre-flash (lp, at the darker egp). The flash lights the whole exposure, so it adds like a steady light: per
 * unit of exposure x gain the scene gives la / egv, the pre-flash (lp - the scene's part) / egp, the photo's
 * flash that times its current over the pre-flash's (a little less: the LED's light per mA falls). The plan is
 * the exposure x gain the target needs in a full frame (measured in the viewfinder's mode, which may change
 * before the photo); the photo's mode is known only at cam_photo. */
static void pf_plan(cam_t * c, double la, double egv, double lp, double egp) {
	double a = la / egv, fp = lp - a * egp;
	fp = fp < 0 ? 0 : fp;
	double f = fp / egp * FL_MA / FL_PRE_MA * 0.9;
	bool close = lp > 0.7;	/* still saturated 32 times darker: very close, the flash is at least this */
	uint8_t t[1024];
	fl_tone(c, t);
	double target = AE_TARGET * pow(2.0, c->img.ev / 3.0 / 2.2);
	int x = 0;
	while(x < 1023 && t[x] < target) x++;
	/* exposure x gain for the target, in this mode, then in a full frame */
	c->pf.need = (x / 1023.0) / (a + f > 1e-9 ? a + f : 1e-9) * sens(c->rows);
	c->pf.closeup = close;
	c->pf.share = (float)(close ? 1 : a + f > 0 ? f / (a + f) : 0);
	c->pf.use = true;
	c->pf.plan_us = now_us();
	int e, g;
	pf_photo(c, SENSOR_ROWS, &e, &g);	/* logged for a full frame */
	fprintf(stderr, "camera: pre-flash: centre %.4f at %.1f ms x%.1f, lit %.4f at %.2f ms x%.1f: the flash gives %.1f "
	        "times the scene's light; full-frame photo %.2f ms x%.1f%s\n", la,
	        egv / ((double)c->pf.gain_v / GAIN_MIN) * 1e3, (double)c->pf.gain_v / GAIN_MIN, lp,
	        egp / ((double)c->gain / GAIN_MIN) * 1e3, (double)c->gain / GAIN_MIN, a > 0 ? f / a : 0.0,
	        e * c->line_s * 1e3, (double)g / GAIN_MIN,
	        close ? " (very close: the least exposure)" : fp < 0.002 ? " (the flash hardly reaches the subject)" : "");
}

/* the exposure for a pre-flash measurement: e lines x gain code g; frames begun a frame after now have it */
static void pf_expose(cam_t * c, int e, int g) {
	double lt = c->line_s * 1e6;
	int vb = c->vb, lim = c->rows + VB_MIN - 4;
	exposure_set(c, e < 4 ? 4 : e > lim ? lim : e, g, VB_MIN);
	c->pf.settled_us = now_us() + (uint64_t)((c->rows + vb) * lt) + 2000;
	c->pf.state = PF_SETTLE;
}

/* the end of a pre-flash: the light off, the viewfinder's exposure back */
static void pf_end(cam_t * c, const char * why) {
	if(c->pf.state >= PF_SETTLE) exposure_set(c, c->pf.exp_v, c->pf.gain_v, c->pf.vb_v);
	c->pf.state = PF_IDLE;
	c->pf.hold_n = c->n + 3;	/* this frame (darker) and the two before the sensor has the exposure back */
	if(why) fprintf(stderr, "camera: pre-flash: %s\n", why);
}

/* the pre-flash, one viewfinder frame at a time (cam_auto, with the exposure held). It is measured 32 times
 * darker than the viewfinder (the gain first, then the exposure): at the viewfinder's own exposure a close
 * subject saturates (a dark room: x16 and 150 ms), the flash's share comes out too small and the photo white. */
static void pf_step(cam_t * c, const uint8_t * f) {
	if(c->pf.state == PF_IDLE) return;
	if(now_us() - c->pf.t0 > 3000000) {	/* the LED kept resting, or the frames did not come */
		fl_off(c);
		pf_end(c, "no measurement");
		return;
	}
	double lt = c->line_s * 1e6;
	if(c->pf.state == PF_AMBIENT) {
		/* a frame at a steady exposure (the last change reaches the sensor 1-2 frames late), and the LED
		 * rested since the last photo (the viewfinder stays bright meanwhile) */
		if(!fl_rested(c)) {
			c->pf.t0 = now_us();	/* its 3 s start when the LED is ready */
			return;
		}
		if(c->ae_still < 2) return;
		c->pf.la = fl_centre(c, f);
		c->pf.exp_v = c->exp, c->pf.gain_v = c->gain, c->pf.vb_v = c->vb;
		c->pf.again = false;
		double eg = (double)c->exp * c->gain / 32;	/* lines x gain code, 32 times less */
		int lim = c->rows + VB_MIN - 4, e = (int)(eg / GAIN_MIN), g = GAIN_MIN;
		if(e > lim) e = lim, g = (int)(eg / lim + 0.5);
		pf_expose(c, e, g);
		return;
	}
	if(c->pf.state == PF_SETTLE) {
		/* a frame begun after the sensor took the darker exposure: it takes it at the next frame start */
		if((double)c->last_us - c->rows * lt - c->exp * lt < (double)c->pf.settled_us) return;
		if(fl_fire(c, FL_PRE_MA, FL_PRE_MS, false) == 0) c->pf.state = PF_LIT;	/* or still resting: next frame */
		return;
	}
	/* a frame whose measured rows (the middle half) were exposed inside the pre-flash: the same share of the rows
	 * the sensor reads in either mode */
	double last = c->rows / 2.0 * (1 + 0.5 / c->zoom), top = c->rows / 2.0 * (1 - 0.5 / c->zoom);
	double read_end = (double)c->last_us - (c->rows - last) * lt;
	double exp_start = (double)c->last_us - (c->rows - top) * lt - c->exp * lt;
	if(exp_start < (double)c->fl_on_us + 3000) return;	/* lit only in part: the next one */
	if(read_end > (double)c->fl_out_us - 3000) {		/* the pre-flash ended first */
		fl_check(c);
		pf_end(c, "missed the frame");
		return;
	}
	double lp = fl_centre(c, f), egp = c->exp * c->line_s * c->gain / GAIN_MIN;
	double egv = c->pf.exp_v * c->line_s * c->pf.gain_v / GAIN_MIN;
	fl_check(c);
	if(lp > 0.7 && !c->pf.again && c->exp > 4) {
		/* still saturated (a subject a few cm away): once more, 64 times darker; the light from the subject
		 * spans some 12 stops between 5 cm and 3 m, more than one measurement holds */
		fprintf(stderr, "camera: pre-flash: saturated at %.2f ms x%.1f, again darker\n", c->exp * c->line_s * 1e3,
		        (double)c->gain / GAIN_MIN);
		c->pf.again = true;
		pf_expose(c, c->exp * c->gain / GAIN_MIN / 64, GAIN_MIN);
		return;
	}
	pf_plan(c, c->pf.la, egv, lp, egp);
	pf_end(c, NULL);
}

/* the photo's frame with the flash: the flash goes on as the first frame arrives and lights the frames after
 * it; the frame kept is the first exposed inside the flash from its first row to its last. With the one buffer
 * of a photo that is the frame starting after the buffer is back, usually the third. 1: kept lit, 0: kept but
 * the flash did not cover it (or did not fire), -1: no frame. */
static int grab_flash(cam_t * c, struct stream * s, uint8_t * to) {
	bool fired = false, lit = false;
	int tries = 0;
	double row_us = c->line_s * 1e6, exp_us = c->exp * row_us;
	for(int n = 0; n < 8; n++) {
		struct pollfd p = {.fd = s->fd, .events = POLLIN};
		if(poll(&p, 1, 3000) <= 0) { snprintf(err, sizeof(err), "no frame"); return -1; }
		struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
		if(xioctl(s->fd, VIDIOC_DQBUF, &b) < 0) return -1;
		double t = (double)b.timestamp.tv_sec * 1e6 + (double)b.timestamp.tv_usec;
		bool ok = !(b.flags & V4L2_BUF_FLAG_ERROR), keep = false;
		if(ok && !fired) {
			fired = fl_fire(c, FL_MA, FL_SHOT_MS, true) == 0;
			if(!fired && ++tries < 2) {	/* an I2C hiccup: once more on the next frame */
				if(xioctl(s->fd, VIDIOC_QBUF, &b) < 0) return -1;
				continue;
			}
			if(!fired) {	/* the exposure and colour are set for the flash: such a frame is no photo */
				xioctl(s->fd, VIDIOC_QBUF, &b);
				snprintf(err, sizeof(err), "the flash did not fire");
				return -1;
			}
		} else if(ok && t - c->rows * row_us - exp_us >= (double)c->fl_on_us + 2000) {	/* the photo's rows */
			lit = t <= (double)c->fl_out_us - 2000;
			keep = true;
			if(!lit) fprintf(stderr, "camera: the flash ended before the frame did\n");
		}
		if(keep) memcpy(to, s->mem[b.index], (size_t)s->bpl * s->h);
		if(xioctl(s->fd, VIDIOC_QBUF, &b) < 0) return -1;
		if(keep) return lit ? 1 : 0;
	}
	snprintf(err, sizeof(err), "no frame inside the flash");
	return -1;
}

/* ---------- photos ---------- */

int cam_photo(cam_t * c, int w, int h, bool raw, cam_photo_t * job) {
	struct stream s;
	int vw = c->vs.w, vh = c->vs.h, rows_v = c->rows, rc = -1;
	bool restart = c->vs.fd >= 0;
	memset(job, 0, sizeof(*job));
	/* with the flash: the exposure the pre-flash planned, if the LED has rested since the last photo */
	bool flash = c->pf.use && c->flash != FLASH_OFF && now_us() - c->pf.plan_us < 1500000 && cam_flash_ready(c) &&
	             fl_rested(c);
	int exp0 = c->exp, gain0 = c->gain, vb0 = c->vb;
	double wbr0 = c->wb_r, wbb0 = c->wb_b;
	c->pf.use = false;
	stream_stop(&c->vs);
	/* auto white balance with the flash: the flash's own by its share of the photo's light */
	if(flash && c->img.wb == WB_AUTO) {
		double s = c->pf.share;
		c->wb_r = pow(wbr0, 1 - s) * pow(FL_WB_R, s);
		c->wb_b = pow(wbb0, 1 - s) * pow(FL_WB_B, s);
		preview_wb(c, c->wb_r, c->wb_b);
	}
	job->img = c->img;
	job->flash = c->flash == FLASH_OFF ? 0x10 : c->flash == FLASH_AUTO ? 0x18 : 0x08;	/* Exif: the mode */
	if(!c->fl_ok) job->flash = 0x20;	/* no flash */
	/* sizes the viewfinder's sensor mode covers come from it (faster, and the resizer can only shrink 4:1, so
	 * small sizes cannot come from the full frame); larger ones from the full sensor through the ISP, or
	 * as raw when the large buffer cannot be had */
	for(int attempt = raw ? 1 : 0; attempt < 2 && rc; attempt++) {
		bool r = attempt == 1;
		enum cam_mode mode = r ? CAM_PHOTO_RAW : w <= 1280 && h <= 960 ? CAM_VIEW : CAM_PHOTO_ISP;
		struct cam_geom g = {.w = w, .h = h};
		if(mode == CAM_VIEW) view_window(c, &g);
		else if(mode == CAM_PHOTO_ISP) {	/* the same field of view as the zoomed viewfinder */
			g.crop_w = (int)(2588 / c->zoom) & ~1;
			g.crop_h = (int)(1941 / c->zoom) & ~1;
		}
		/* the rows the photo's stream reads: a full frame 1960; the viewfinder's mode binned as the quirk reads
		 * the parameter at this stream's start (it may have changed since the viewfinder's). The exposure: the
		 * flash's plan, or the viewfinder's when the stream reads as many rows, else its light split anew */
		int rows = mode == CAM_VIEW && cam_binning(-1) > 0 ? VIEW_ROWS : SENSOR_ROWS, e = exp0, gn = gain0, vb = vb0;
		c->rows = rows;
		frame_limits(c);
		if(flash) {
			pf_photo(c, rows, &e, &gn);
			vb = VB_MIN;
		} else if(rows != rows_v) {
			exposure_carry(c, exp0, gain0, rows_v, &e, &gn, &vb);
		}
		exposure_set(c, e, gn, vb);
		cam_state(c, &job->st);
		if(r) ccdc_black(c, 0);	/* 8-bit data into the CCDC: the 10-bit black level would cut a quarter */
		if(cam_setup(&c->mc, mode, &g, 0) == 0 &&
		   stream_start(&s, g.video, g.out_w, g.out_h, r ? V4L2_PIX_FMT_SGRBG8 : V4L2_PIX_FMT_UYVY, 1) == 0) {
			job->w = s.w, job->h = s.h, job->bpl = s.bpl, job->raw = r;
			job->data = malloc((size_t)s.bpl * s.h);
			/* the first frame after the restart may be partial */
			if(job->data && flash) {
				int lit = grab_flash(c, &s, job->data);
				if(lit >= 0) rc = 0;
				if(lit > 0) job->flash |= 1;	/* fired */
				fprintf(stderr, "camera: photo with the flash: %.1f ms x%.1f, %s\n", c->exp * c->line_s * 1e3,
				        (double)c->gain / GAIN_MIN, lit > 0 ? "lit" : lit == 0 ? "NOT lit" : "no frame");
			} else if(job->data && stream_grab(&s, job->data, 1, 3000) == 0) rc = 0;
			stream_stop(&s);
			if(rc) { free(job->data); job->data = NULL; }
		}
		if(r) ccdc_black(c, BLACK);
	}
	if(flash) fl_check(c);
	/* the viewfinder's exposure and colour back (nothing to send when the photo kept them) */
	c->rows = rows_v;
	frame_limits(c);
	exposure_set(c, exp0, gain0, vb0);
	if(c->wb_r != wbr0 || c->wb_b != wbb0) {
		c->wb_r = wbr0, c->wb_b = wbb0;
		preview_wb(c, wbr0, wbb0);
	}
	if(restart && cam_view_start(c, vw, vh)) rc = -1;
	return rc;
}

int cam_photo_save(cam_photo_t * job) {
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	FILE * f = fopen(job->path, "wb");
	int rc = -1;
	uint8_t exif[512];
	int exif_len = exif_build(exif, sizeof(exif), job->w, job->h, &job->when, job->st.exposure_s, job->st.iso,
	                          job->flash);
	if(f && job->raw) {
		static const float sat[FX_N] = {1.4f, 1.8f, 1.0f, 0, 0, 1.4f};
		uint8_t tone[1024];
		cam_tone_curve(&job->img, tone);
		struct still s = {.raw = job->data, .w = job->w, .h = job->h, .stride = job->bpl, .bits = 8,
		                  .black = 16, .white = 255, .quality = job->quality, .wb_r = job->st.wb_r,
		                  .wb_b = job->st.wb_b, .sat = sat[job->img.effect], .app1 = exif, .app1_len = exif_len,
		                  .tone = tone};
		rc = still_encode(&s, f);
	} else if(f) {
		struct jpg j;
		uint8_t * y = malloc((size_t)job->w), * cb = malloc((size_t)job->w / 2 + 1), * cr = malloc((size_t)job->w / 2 + 1);
		if(y && cb && cr && jpg_begin(&j, f, job->w, job->h, job->quality, JPG_420, exif, exif_len) == 0) {
			for(int r = 0; r < job->h; r++) {
				const uint8_t * l = job->data + (size_t)r * job->bpl;
				for(int x = 0; x < job->w / 2; x++) {	/* U Y0 V Y1 */
					cb[x] = l[4 * x];
					y[2 * x] = l[4 * x + 1];
					cr[x] = l[4 * x + 2];
					y[2 * x + 1] = l[4 * x + 3];
				}
				jpg_row(&j, y, cb, cr);
			}
			rc = jpg_end(&j);
		}
		free(y);
		free(cb);
		free(cr);
	}
	if(f && fclose(f) != 0) rc = -1;
	if(rc == 0) {	/* the card is FAT: the file is there before anyone pulls the battery */
		int fd = open(job->path, O_RDONLY);
		if(fd >= 0) { fsync(fd); close(fd); }
	} else {
		unlink(job->path);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	free(job->data);
	job->data = NULL;
	job->result = rc;
	job->seconds = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	return rc;
}

/* ---------- video ---------- */

int cam_rec_start(cam_t * c, const char * path, int quality) {
	int w = c->vs.w, h = c->vs.h;
	if(c->vid || c->vs.fd < 0) return -1;
	c->vid = fopen(path, "wb");
	c->ry = malloc((size_t)w);
	c->rcb = malloc((size_t)w / 2);
	c->rcr = malloc((size_t)w / 2);
	if(!c->vid || !c->ry || !c->rcb || !c->rcr || avi_begin(&c->avi, c->vid, w, h)) {
		snprintf(err, sizeof(err), "%s: %s", path, strerror(errno));
		if(c->vid) fclose(c->vid);
		c->vid = NULL;
		return -1;
	}
	c->rec_quality = quality;
	c->rec_t0 = c->rec_t = 0;
	return 0;
}

int cam_rec_frame(cam_t * c, const uint8_t * f, uint64_t t_us) {
	int w = c->vs.w, h = c->vs.h;
	struct jpg j;
	if(!c->vid) return -1;
	if(!c->rec_t0) c->rec_t0 = t_us;
	c->rec_t = t_us;
	/* UYVY rows -> 4:2:2 JPEG -> AVI chunk */
	if(jpg_begin(&j, avi_frame_begin(&c->avi), w, h, c->rec_quality, JPG_422, NULL, 0) == 0) {
		for(int r = 0; r < h; r++) {
			const uint8_t * l = f + r * w * 2;
			for(int x = 0; x < w / 2; x++) {
				c->rcb[x] = l[4 * x];
				c->ry[2 * x] = l[4 * x + 1];
				c->rcr[x] = l[4 * x + 2];
				c->ry[2 * x + 1] = l[4 * x + 3];
			}
			jpg_row(&j, c->ry, c->rcb, c->rcr);
		}
		jpg_end(&j);
		avi_frame_end(&c->avi, t_us);
	}
	return c->avi.err || avi_full(&c->avi) ? -1 : 0;
}

int cam_rec_stop(cam_t * c) {
	if(!c->vid) return -1;
	int bad = avi_end(&c->avi);
	int fd = fileno(c->vid);
	fflush(c->vid);
	fsync(fd);
	bad |= fclose(c->vid) != 0;
	c->vid = NULL;
	free(c->ry);
	free(c->rcb);
	free(c->rcr);
	c->ry = c->rcb = c->rcr = NULL;
	return bad ? -1 : (int)c->avi.frames;
}

bool cam_recording(cam_t * c) { return c->vid != NULL; }
double cam_rec_seconds(cam_t * c) { return c->vid && c->rec_t > c->rec_t0 ? (c->rec_t - c->rec_t0) / 1e6 : 0; }
