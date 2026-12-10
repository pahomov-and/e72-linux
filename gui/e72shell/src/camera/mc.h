/* SPDX-License-Identifier: MIT */
/* mc.h: the E72 camera's media pipeline from C (what media-ctl would do), so the camera
 * app switches between the viewfinder, ISP photos and raw photos without shell scripts.
 * Entities by name ("OMAP3 ISP CCDC", "... scaler 0-0010"), links, pad formats, crop and compose through the
 * media and subdev ioctls; every pad format is read back (the drivers adjust sizes). */
#ifndef E72_CAM_MC_H
#define E72_CAM_MC_H
#include <stdint.h>

#define MC_MAX_ENT 48

struct mc_ent {
	uint32_t id;
	char name[32];
	char node[32];	/* /dev/v4l-subdevN or /dev/videoN, "" if none */
};

struct mc {
	int fd;
	int n;
	struct mc_ent ent[MC_MAX_ENT];
	char sensor[32];	/* the sensor's entity name prefix, e.g. "e72-carp" */
};

enum cam_mode {
	CAM_VIEW,	/* sensor scaler 1/2 (or its 2x2 binning) -> CCDC VP -> preview -> resizer, small UYVY
			 * (viewfinder, video) */
	CAM_PHOTO_ISP,	/* full sensor -> CCDC VP -> preview -> resizer, large UYVY (photo through the ISP) */
	CAM_PHOTO_RAW,	/* full sensor -> CCDC memory, 8-bit raw SGRBG8 2608x1960 (photo on the CPU) */
};

struct cam_geom {
	int w, h;		/* output size asked for(CAM_VIEW, CAM_PHOTO_ISP) */
	int crop_w, crop_h;	/* resizer input crop, 0 = all (or 1280x960 for CAM_VIEW) */
	/* results */
	int out_w, out_h;	/* what the video node will deliver */
	int prv_w, prv_h;	/* the preview engine's output: the resizer's input window must fit in it */
	char video[32];		/* /dev/videoN to capture from */
};

int mc_open(struct mc *m, const char *dev);
void mc_close(struct mc *m);
const struct mc_ent *mc_find(const struct mc *m, const char *name);
int mc_reset(struct mc *m);
int mc_link(struct mc *m, const char *src, int src_pad, const char *sink, int sink_pad, int on);
/* format on a subdev pad; *w, *h in: wanted, out: what the driver set. code: MEDIA_BUS_FMT_* */
int mc_fmt(struct mc *m, const char *ent, int pad, uint32_t code, int *w, int *h);
/* selection rectangle (V4L2_SEL_TGT_CROP / _COMPOSE) on a subdev pad, read back */
int mc_sel(struct mc *m, const char *ent, int pad, uint32_t target, int *x, int *y, int *w, int *h);
/* the whole pipeline for a mode; prints what it did when verbose */
int cam_setup(struct mc *m, enum cam_mode mode, struct cam_geom *g, int verbose);

#endif
