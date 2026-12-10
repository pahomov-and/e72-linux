/* SPDX-License-Identifier: MIT */
/* The camera core of `e72shell --camera`: the E72 main camera (SMIA sensor, ccs driver) through the OMAP3-type
 * ISP of the RapuYama SoC (omap3isp driver), without LVGL. The screen (camera.c) only calls these.
 *
 *   viewfinder   sensor scaler 1/2 (1296x976) -> CCP2 -> CCDC video port -> preview -> resizer -> UYVY; or the
 *                same frame from the sensor's own 2x2 binning (980 rows read, not 1960: about 21 fps, not 10.7)
 *   ISP photo    the full sensor (2608x1960) through the same chain, up to 2560x1920 (one buffer from the ISP's
 *                CMA area; 5 Mpixel UYVY is 10 MB)
 *   raw photo    the full sensor as 8-bit Bayer (ISP lane shifter), colour on the CPU (raw.c): the fallback
 *                when the large ISP buffer cannot be had
 *   video        viewfinder frames as Motion-JPEG in AVI (avi.c, jpeg.c)
 *
 * Image settings go to the ISP (preview engine: white balance, colour matrix, colour space conversion for
 * the effects, noise filter, luma enhancement; CCDC black level) and to the sensor (exposure, gain, frame
 * length). Auto exposure and grey-world white balance run on the viewfinder frames (cam_auto). */
#ifndef E72_CAM_H
#define E72_CAM_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* ---- settings (the camera screen's menu; values are indexes into the lists below) ---- */
enum cam_wb { WB_AUTO, WB_DAYLIGHT, WB_CLOUDY, WB_TUNGSTEN, WB_FLUORESCENT, WB_N };
enum cam_effect { FX_NORMAL, FX_VIVID, FX_MUTED, FX_MONO, FX_SEPIA, FX_NEGATIVE, FX_N };
enum cam_iso { ISO_AUTO, ISO_100, ISO_200, ISO_400, ISO_800, ISO_1600, ISO_N };
enum cam_level { LV_OFF, LV_LOW, LV_NORMAL, LV_HIGH, LVL_N };	/* noise filter, sharpness */

typedef struct {
	int ev;			/* exposure compensation in 1/3 EV, -6..+6 */
	enum cam_iso iso;
	enum cam_wb wb;
	enum cam_effect effect;
	int contrast;		/* -2..+2: the tone curve's slope around mid grey */
	int brightness;		/* -2..+2: the tone curve shifted */
	enum cam_level sharpness;
	enum cam_level denoise;
	bool antibanding;	/* 50 Hz mains: exposure in whole 10 ms steps under artificial light */
} cam_image_t;

/* ---- the device ---- */
typedef struct cam cam_t;

cam_t * cam_open(void);		/* NULL: no camera (modules not loaded?), cam_error() says why */
void cam_close(cam_t * c);
const char * cam_error(void);

/* the viewfinder (and video) stream: w x h UYVY, 320x240 or 640x480 */
int cam_view_start(cam_t * c, int w, int h);
void cam_view_stop(cam_t * c);
int cam_view_fd(cam_t * c);		/* poll() it; -1 when stopped */
/* the next frame if one is waiting: a cached copy (w * h * 2 bytes, UYVY), its capture time in us;
 * NULL when none (or an error frame) */
const uint8_t * cam_view_frame(cam_t * c, uint64_t * t_us);
int cam_view_w(cam_t * c);
int cam_view_h(cam_t * c);
/* the viewfinder mode read with the sensor's 2x2 binning (Symbian's viewfinder and video mode) instead of the
 * whole array scaled 1/2: the ccs module's e72_binning, read as each stream in that mode starts (cam_view_start,
 * photos up to 1280x960 in cam_photo). on: 1 or 0 sets it (the
 * sensor takes it when the viewfinder starts again), -1 only asks. Whether it is on; -1: no such parameter
 * (a ccs without it: never binned). */
int cam_binning(int on);

/* focus: the lens step drive of the camera module (Sharp variant: sensor registers 0x3130..0x3146, the way
 * Symbian's DCamLensCtrlCarpShp drives it). Position 0 = the far end stop (beyond infinity; infinity is near
 * 300, a diopter about 68 steps) .. 1023 = near (about 9 cm); the position is kept in software, so the lens is
 * sent to its far stop when the stream starts. */
#define CAM_FOCUS_MAX 1023
int cam_focus_set(cam_t * c, int pos);	/* starts a move, returns at once */
int cam_focus_get(cam_t * c);
/* contrast autofocus over the next viewfinder frames (cam_auto feeds it): once the exposure has settled (it is
 * then held), a sweep from the far stop over 9 positions, the peak between the best and its neighbours;
 * 1-2 s. AF_FAIL: no detail to focus on (the lens goes to a far position). Moving the lens with
 * cam_focus_set ends it (AF_IDLE). */
enum cam_af { AF_IDLE, AF_RUNNING, AF_OK, AF_FAIL };
void cam_af_start(cam_t * c);
/* development (commands over ssh, camera.c): a sweep of the whole range in steps of step (32 or more), up
 * and back down, every sharpness logged; the drive's speed for moves of several lengths, logged */
void cam_af_scan(cam_t * c, int step);
void cam_lens_timing(cam_t * c);
void cam_lens_double(int from);		/* moves of this many steps or more as double steps (128) */
/* the ISP's AF statistics: "c0 <11 numbers>", "c1 <11>" (the two IIR filters' coefficients as the registers take
 * them), "rgb N" (Bayer order), "words FV SUM" (bit masks of a paxel's 12 words), "detail X", "dump 0|1" (log
 * the 12 words of each measurement), "retry"; -1: not understood */
int cam_h3a_debug(cam_t * c, const char * s);
enum cam_af cam_af_state(cam_t * c);
void cam_af_window(int w, int h, int * x, int * y, int * ww, int * wh);	/* the area it judges */
/* where autofocus takes the sharpness from: the ISP's AF statistics (H3A: the sensor's own pixels, 1304
 * across, filtered in hardware) or the viewfinder picture (320 across, on the processor). AFS_ISP falls back
 * to the viewfinder when the ISP's AF block cannot be used. */
enum cam_af_src { AFS_ISP, AFS_VIEW, AFS_N };
void cam_af_source(cam_t * c, enum cam_af_src s);
enum cam_af_src cam_af_source_get(cam_t * c);	/* the one in use */

/* the flash: the AS3645A LED driver of the camera module (reachable while the sensor is on). A photo with it:
 * cam_preflash_start first (a weak flash measured on the viewfinder, cam_auto feeds it, about half a second),
 * then cam_photo fires the flash itself and keeps a frame lit from its first row to its last. */
enum cam_flash { FLASH_OFF, FLASH_AUTO, FLASH_ON, FLASH_N };
void cam_flash_mode(cam_t * c, enum cam_flash m);
bool cam_flash_ready(cam_t * c);	/* the chip answered and has not reported a fault */
bool cam_flash_wanted(cam_t * c);	/* the next photo with it: on, or auto and the scene is dark */
void cam_preflash_start(cam_t * c);
bool cam_preflash_running(cam_t * c);
void cam_torch(cam_t * c, bool on);	/* the video light (80 mA), off again with the stream */
int cam_flash_debug(cam_t * c, const char * s);	/* development: "fire MA MS", "torch 0|1", "pre" */

/* digital zoom 1.0 .. 4.0 (the resizer's input window, while streaming; photos use the same window) */
void cam_zoom(cam_t * c, float z);
float cam_zoom_get(cam_t * c);

/* image settings: applied at once (the viewfinder shows them) */
void cam_set_image(cam_t * c, const cam_image_t * s);
/* video in low light: true = smooth (frames up to 0.1 s, then the ISP's digital gain up to x4: at least 10 fps,
 * darker and noisier), false = bright (frames up to 0.4 s, down to 2.5 fps; photos always use this) */
void cam_video_smooth(cam_t * c, bool on);
/* the tone curve for a setting: 10-bit linear -> 8-bit, as the ISP's gamma table (photos made on the CPU use
 * it too, so both paths look the same) */
void cam_tone_curve(const cam_image_t * s, uint8_t out[1024]);
/* auto exposure and white balance on a viewfinder frame; call for every frame */
void cam_auto(cam_t * c, const uint8_t * uyvy);
/* what the picture is taken with now (for the screen and Exif) */
typedef struct {
	double exposure_s;
	int iso;		/* 100 x analogue gain x the ISP's digital gain */
	float wb_r, wb_b;	/* white balance gains (green = 1) */
	float fps;		/* the sensor's frame rate now */
	float luma;		/* mean Y of the last viewfinder frame, 0..255 */
	double frame_s;		/* the sensor's frame period now (rows + vertical blanking) */
	int rows;		/* the rows it reads a frame: 1960, binned 980 */
	uint32_t seq;		/* the last viewfinder frame's number (gaps: frames nobody took) */
} cam_state_t;
void cam_state(cam_t * c, cam_state_t * st);

/* ---- photos ---- */
typedef struct {
	int w, h, bpl;		/* the captured frame */
	bool raw;		/* 8-bit Bayer (else UYVY) */
	uint8_t * data;		/* malloc'd, owned by the job */
	cam_state_t st;		/* exposure, gain, white balance at capture */
	cam_image_t img;	/* the settings (raw photos apply colour themselves) */
	struct tm when;
	int quality;
	int flash;		/* Exif Flash: 0x10 off, 0x18 auto, 0x08 on, +1 fired; 0x20 no flash */
	char path[128];
	/* written by cam_photo_save */
	int result;		/* 0 saved, -1 failed */
	double seconds;
} cam_photo_t;

/* stops the viewfinder, takes one full frame of w x h (ISP; raw: 2608x1960 Bayer when raw is set or when
 * the ISP buffer cannot be allocated), restarts the viewfinder. The job is then saved by cam_photo_save
 * (slow: run it in a thread). 0 or -1. */
int cam_photo(cam_t * c, int w, int h, bool raw, cam_photo_t * job);
int cam_photo_save(cam_photo_t * job);	/* JPEG with Exif to job->path; frees job->data */

/* ---- video: the viewfinder frames as Motion-JPEG AVI ---- */
int cam_rec_start(cam_t * c, const char * path, int quality);
int cam_rec_frame(cam_t * c, const uint8_t * uyvy, uint64_t t_us);	/* -1: stop (error or 1 GB) */
int cam_rec_stop(cam_t * c);		/* closes the file; frames written */
bool cam_recording(cam_t * c);
double cam_rec_seconds(cam_t * c);

#endif
