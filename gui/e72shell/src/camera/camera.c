/* SPDX-License-Identifier: MIT */
/* Camera: `e72shell --camera`, a full-screen program like Sketch. The live picture fills the screen; on top
 * of it a thin status line (mode, size, white balance, exposure, ISO, shots left or the recording time) and a
 * key hint line; the settings panel opens over the right part of the picture, so every change shows at once.
 *
 *   navi centre / Enter / Space   photo, or recording start / stop
 *   Menu                          settings (Up/Down: item, Left/Right: value, Menu or Esc: close)
 *   right soft key                photo / video
 *   Call                          the last shot
 *   Up / Down                     zoom          Left / Right   exposure compensation
 *   A                             focus now (in auto focus the shutter focuses first)
 *   Esc (left soft key), End      close (a panel first)
 * Letter keys do the same as the menu, one key per setting (H shows the list). The core is cam.c. */
#include "../shell.h"
#include "../fsapp.h"
#include "cam.h"
#include <errno.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define TOP_H 18
#define BOT_H 16
#define ROW_H 17

/* ---------- settings ---------- */

static cam_t * cam;

static const struct { const char * name; int w, h; float mb; } photo_sizes[] = {
	{"5 Mpix", 2560, 1920, 1.6f}, {"3 Mpix", 2048, 1536, 1.1f}, {"2 Mpix", 1600, 1200, 0.7f},
	{"1.3 Mpix", 1280, 960, 0.45f}, {"VGA", 640, 480, 0.12f},
};
#define N_PHOTO (int)(sizeof(photo_sizes) / sizeof(photo_sizes[0]))
static const struct { const char * name; int w, h; float kbs; } video_sizes[] = {
	{"320x240", 320, 240, 70}, {"640x480", 640, 480, 220},
};
#define N_VIDEO (int)(sizeof(video_sizes) / sizeof(video_sizes[0]))
static const struct { const char * name; int q; } qualities[] = {{"standard", 85}, {"fine", 92}, {"best", 97}};
static const char * const wb_names[WB_N] = {"auto", "daylight", "cloudy", "tungsten", "fluorescent"};
static const char * const wb_short[WB_N] = {"AWB", "DAY", "CLD", "TNG", "FLU"};
static const char * const fx_names[FX_N] = {"normal", "vivid", "muted", "black and white", "sepia", "negative"};
static const char * const iso_names[ISO_N] = {"auto", "100", "200", "400", "800", "1600"};
static const char * const level_names[LVL_N] = {"off", "low", "normal", "high"};
static const int timers[] = {0, 2, 10};
enum { FOCUS_AUTO, FOCUS_FAR, FOCUS_NEAR, FOCUS_MANUAL, FOCUS_N };
static const char * const focus_names[FOCUS_N] = {"auto", "far", "near", "manual"};
/* the lens positions of the fixed modes: 0 is the far stop, beyond infinity; infinity is near 300, a diopter about
 * 68 steps (cam.c AF_FAIL_POS): far 330 holds about 1 m to infinity, near 900 is about 11 cm */
#define FOCUS_FAR_POS 330
#define FOCUS_NEAR_POS 900

typedef struct {
	bool video;
	int photo_size, video_size, quality, timer;
	int focus, focus_pos, af_src, flash;
	bool grid;
	bool vsmooth;		/* video in low light: at least 10 fps (cam_video_smooth) */
	cam_image_t img;
} settings_t;

static settings_t set = {.photo_size = 1, .quality = 1, .flash = FLASH_AUTO, .vsmooth = true,
                         .img = {.wb = WB_AUTO, .effect = FX_NORMAL, .sharpness = LV_NORMAL, .denoise = LV_NORMAL,
                                 .antibanding = true}};

static void conf_path(char * p, size_t n) {
	const char * h = getenv("HOME");
	snprintf(p, n, "%s/.config/e72shell/camera.conf", h ? h : "/root");
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void settings_load(void) {
	char p[256], line[96];
	conf_path(p, sizeof(p));
	FILE * f = fopen(p, "r");
	while(f && fgets(line, sizeof(line), f)) {
		char k[32];
		int v;
		if(sscanf(line, "%31[a-z_]=%d", k, &v) != 2) continue;
		if(!strcmp(k, "video")) set.video = v;
		else if(!strcmp(k, "photo_size")) set.photo_size = clampi(v, 0, N_PHOTO - 1);
		else if(!strcmp(k, "video_size")) set.video_size = clampi(v, 0, N_VIDEO - 1);
		else if(!strcmp(k, "video_smooth")) set.vsmooth = v;
		else if(!strcmp(k, "quality")) set.quality = clampi(v, 0, 2);
		else if(!strcmp(k, "timer")) set.timer = clampi(v, 0, 2);
		else if(!strcmp(k, "grid")) set.grid = v;
		else if(!strcmp(k, "focus")) set.focus = clampi(v, 0, FOCUS_N - 1);
		else if(!strcmp(k, "focus_pos")) set.focus_pos = clampi(v, 0, CAM_FOCUS_MAX);
		else if(!strcmp(k, "af_src")) set.af_src = clampi(v, 0, AFS_N - 1);
		else if(!strcmp(k, "flash")) set.flash = clampi(v, 0, FLASH_N - 1);
		else if(!strcmp(k, "ev")) set.img.ev = clampi(v, -6, 6);
		else if(!strcmp(k, "iso")) set.img.iso = (enum cam_iso)clampi(v, 0, ISO_N - 1);
		else if(!strcmp(k, "wb")) set.img.wb = (enum cam_wb)clampi(v, 0, WB_N - 1);
		else if(!strcmp(k, "effect")) set.img.effect = (enum cam_effect)clampi(v, 0, FX_N - 1);
		else if(!strcmp(k, "contrast")) set.img.contrast = clampi(v, -2, 2);
		else if(!strcmp(k, "brightness")) set.img.brightness = clampi(v, -2, 2);
		else if(!strcmp(k, "sharpness")) set.img.sharpness = (enum cam_level)clampi(v, 0, LVL_N - 1);
		else if(!strcmp(k, "denoise")) set.img.denoise = (enum cam_level)clampi(v, 0, LVL_N - 1);
		else if(!strcmp(k, "antibanding")) set.img.antibanding = v;
	}
	if(f) fclose(f);
}

static void settings_save(void) {
	char p[256];
	conf_path(p, sizeof(p));
	char * s = strrchr(p, '/');
	*s = 0;
	mkdir(p, 0755);
	*s = '/';
	FILE * f = fopen(p, "w");
	if(!f) return;
	fprintf(f, "video=%d\nphoto_size=%d\nvideo_size=%d\nquality=%d\ntimer=%d\ngrid=%d\nev=%d\niso=%d\nwb=%d\n"
	        "effect=%d\ncontrast=%d\nbrightness=%d\nsharpness=%d\ndenoise=%d\nantibanding=%d\nfocus=%d\n"
	        "focus_pos=%d\naf_src=%d\nflash=%d\nvideo_smooth=%d\n",
	        set.video, set.photo_size, set.video_size, set.quality, set.timer, set.grid, set.img.ev, set.img.iso,
	        set.img.wb, set.img.effect, set.img.contrast, set.img.brightness, set.img.sharpness, set.img.denoise,
	        set.img.antibanding, set.focus, set.focus_pos, set.af_src, set.flash, set.vsmooth);
	fclose(f);
}

/* ---------- the menu: one row per setting ---------- */

enum { M_MODE, M_PHOTO, M_VIDEO, M_VSMOOTH, M_QUALITY, M_FLASH, M_FOCUS, M_FOCUSPOS, M_AFSRC, M_WB, M_EV, M_ISO,
       M_EFFECT, M_CONTRAST, M_BRIGHT, M_SHARP, M_NR, M_FLICKER, M_GRID, M_TIMER, M_RESET, M_N };

static const char * menu_label(int i) {
	static const char * const l[M_N] = {"Mode", "Photo size", "Video size", "Low light video", "JPEG quality", "Flash", "Focus",
	                                    "Focus position", "AF measure", "White balance", "Exposure", "ISO", "Colour",
	                                    "Contrast", "Brightness", "Sharpness", "Noise filter", "Mains flicker", "Grid",
	                                    "Self-timer", "Reset settings"};
	return _(l[i]);
}

static const char * menu_value(int i, char * b, size_t n) {
	switch(i) {
	case M_MODE: return set.video ? _("video") : _("photo");
	case M_PHOTO: snprintf(b, n, "%s", photo_sizes[set.photo_size].name); return b;
	case M_VIDEO: return video_sizes[set.video_size].name;
	case M_VSMOOTH: return set.vsmooth ? _("10+ fps") : _("brighter");
	case M_QUALITY: return _(qualities[set.quality].name);
	case M_FLASH:	/* video: "on" is the light while recording */
		if(set.flash != FLASH_OFF && cam && !cam_flash_ready(cam)) return _("not available");
		return set.flash == FLASH_OFF ? _("off") : set.flash == FLASH_AUTO ? (set.video ? _("auto: photos only") : _("auto")) :
		       set.video ? _("video light") : _("on");
	case M_FOCUS: return _(focus_names[set.focus]);
	case M_FOCUSPOS: snprintf(b, n, "%d", cam ? cam_focus_get(cam) : set.focus_pos); return b;
	case M_AFSRC:	/* the ISP's AF block may be missing: then the viewfinder is used whatever the setting */
		if(set.af_src == AFS_ISP && cam && cam_af_source_get(cam) != AFS_ISP) return _("H3A (not available)");
		return set.af_src == AFS_ISP ? "H3A (ISP)" : _("software");
	case M_WB: return _(wb_names[set.img.wb]);
	case M_EV: snprintf(b, n, "%+.1f", set.img.ev / 3.0); return b;
	case M_ISO: return set.img.iso == ISO_AUTO ? _("auto") : iso_names[set.img.iso];
	case M_EFFECT: return _(fx_names[set.img.effect]);
	case M_CONTRAST: snprintf(b, n, "%+d", set.img.contrast); return b;
	case M_BRIGHT: snprintf(b, n, "%+d", set.img.brightness); return b;
	case M_SHARP: return _(level_names[set.img.sharpness]);
	case M_NR: return _(level_names[set.img.denoise]);
	case M_FLICKER: return set.img.antibanding ? _("50 Hz") : _("off");
	case M_GRID: return set.grid ? _("on") : _("off");
	case M_TIMER: if(!set.timer) return _("off"); snprintf(b, n, _("%d s"), timers[set.timer]); return b;
	case M_RESET: return "";
	}
	return "";
}

static int wrap(int v, int d, int n) { return ((v + d) % n + n) % n; }

/* ---------- state ---------- */

static lv_obj_t * af_box;
static uint32_t af_until;
static bool shot_after_af, rec_after_af, shot_after_pf;
static uint32_t * canvas_buf;
static lv_obj_t * canvas, * top_l, * top_c, * top_r, * hint, * toast, * timer_l, * zoom_l, * panel, * help, * thumb;
static lv_obj_t * rows[12], * grid_l[4];
static int menu_sel, menu_top;
static bool panel_open, help_open, view_last;
static volatile sig_atomic_t remote_shutter, remote_cmd;
static void on_usr1(int s) { (void)s; remote_shutter = 1; }	/* SIGUSR1: the shutter, for tests over ssh */
static void on_usr2(int s) { (void)s; remote_cmd = 1; }		/* SIGUSR2: a command, see remote_command */
static uint32_t toast_until, zoom_until;
static int countdown = -1;	/* seconds left of the self-timer, -1: off */
static uint32_t countdown_next;
static uint32_t * last_shot;	/* the viewfinder picture at the last shot (320x240) */
static char last_name[64];
static cam_photo_t job;
static pthread_t job_thread;
static volatile int job_busy;	/* 1 saving, 2 saved (the main loop reports), 0 idle */

static void show_toast(const char * fmt, ...) __attribute__((format(printf, 1, 2)));
static void show_toast(const char * fmt, ...) {
	char b[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	lv_label_set_text(toast, b);
	lv_obj_set_hidden(toast, false);
	toast_until = fsapp_tick() + 2500;
}

/* ---------- the picture: UYVY -> XRGB8888 by tables (full-range BT.601, as the ISP is set) ---------- */

static int16_t t_rv[256], t_gu[256], t_gv[256], t_bu[256];
static uint8_t t_clip[1024];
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

/* w x h UYVY into the 320x240 screen picture: 1:1, or every second pixel and line of 640x480 */
static void draw_frame(const uint8_t * src, int w, int h, uint32_t * dst) {
	int step = w / SCR_W;	/* 1 or 2 */
	for(int y = 0; y < SCR_H; y++) {
		const uint32_t * s = (const uint32_t *)(src + (size_t)y * step * w * 2);
		uint32_t * d = dst + y * SCR_W;
		for(int x = 0; x < SCR_W; x += 2) {
			uint32_t v;
			int y0, y1, u, vv;
			if(step == 1) {
				v = *s++;	/* U Y0 V Y1 */
				u = v & 0xff, y0 = v >> 8 & 0xff, vv = v >> 16 & 0xff, y1 = v >> 24;
			} else {	/* two macropixels -> two pixels */
				uint32_t a = s[0], b = s[1];
				s += 2;
				u = a & 0xff, y0 = a >> 8 & 0xff, vv = a >> 16 & 0xff, y1 = b >> 8 & 0xff;
			}
			int rv = t_rv[vv], g = t_gu[u] + t_gv[vv], bu = t_bu[u];
			d[x] = 0xff000000u | (uint32_t)CLIP(y0 + rv) << 16 | (uint32_t)CLIP(y0 + g) << 8 | CLIP(y0 + bu);
			d[x + 1] = 0xff000000u | (uint32_t)CLIP(y1 + rv) << 16 | (uint32_t)CLIP(y1 + g) << 8 | CLIP(y1 + bu);
		}
	}
	(void)h;
}

/* ---------- overlay ---------- */

static void ui_build(void) {
	lv_obj_t * scr = lv_screen_active();
	lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
	lv_obj_set_scrollable(scr, false);
	canvas_buf = calloc(SCR_W * SCR_H, 4);
	canvas = lv_canvas_create(scr);
	lv_canvas_set_buffer(canvas, canvas_buf, SCR_W, SCR_H, LV_COLOR_FORMAT_XRGB8888);
	lv_obj_set_pos(canvas, 0, 0);
	/* rule-of-thirds grid */
	for(int i = 0; i < 4; i++) {
		bool v = i < 2;
		grid_l[i] = fsapp_box(scr, v ? SCR_W * (i + 1) / 3 : 0, v ? 0 : SCR_H * (i - 1) / 3, v ? 1 : SCR_W, v ? SCR_H : 1, LV_OPA_40);
		lv_obj_set_style_bg_color(grid_l[i], lv_color_hex(0xffffff), 0);
	}
	{	/* the AF frame: the centre third of the picture */
		int x, y, w, h;
		cam_af_window(SCR_W, SCR_H, &x, &y, &w, &h);
		af_box = fsapp_box(scr, x, y, w, h, LV_OPA_TRANSP);
		lv_obj_set_style_border_width(af_box, 2, 0);
		lv_obj_set_style_border_color(af_box, lv_color_hex(0xffffff), 0);
		lv_obj_set_style_border_opa(af_box, LV_OPA_80, 0);
		lv_obj_set_hidden(af_box, true);
	}
	lv_obj_t * top = fsapp_box(scr, 0, 0, SCR_W, TOP_H, LV_OPA_50);
	top_l = fsapp_label(top, font_12, C_TEXT);
	lv_obj_align(top_l, LV_ALIGN_LEFT_MID, 4, 0);
	top_c = fsapp_label(top, font_12, C_TEXT);
	lv_obj_align(top_c, LV_ALIGN_CENTER, 6, 0);
	top_r = fsapp_label(top, font_12, C_TEXT);
	lv_obj_align(top_r, LV_ALIGN_RIGHT_MID, -4, 0);
	lv_obj_t * bot = fsapp_box(scr, 0, SCR_H - BOT_H, SCR_W, BOT_H, LV_OPA_50);
	hint = fsapp_label(bot, font_12, C_DIM);
	lv_obj_align(hint, LV_ALIGN_LEFT_MID, 4, 0);
	zoom_l = fsapp_label(scr, font_14, C_TEXT);
	lv_obj_align(zoom_l, LV_ALIGN_TOP_MID, 0, TOP_H + 4);
	lv_obj_set_hidden(zoom_l, true);
	timer_l = fsapp_label(scr, font_24, lv_color_hex(0xffffff));
	lv_obj_align(timer_l, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_hidden(timer_l, true);
	/* the last shot, small in the corner for a moment */
	thumb = lv_canvas_create(scr);
	lv_obj_set_pos(thumb, 4, SCR_H - BOT_H - 64);
	lv_obj_set_style_border_width(thumb, 1, 0);
	lv_obj_set_style_border_color(thumb, lv_color_hex(0xffffff), 0);
	lv_obj_set_hidden(thumb, true);
	toast = fsapp_label(scr, font_14, lv_color_hex(0xffffff));
	lv_obj_set_style_bg_color(toast, lv_color_hex(0x000000), 0);
	lv_obj_set_style_bg_opa(toast, LV_OPA_70, 0);
	lv_obj_set_style_pad_hor(toast, 8, 0);
	lv_obj_set_style_pad_ver(toast, 3, 0);
	lv_obj_set_style_radius(toast, 4, 0);
	lv_obj_align(toast, LV_ALIGN_BOTTOM_MID, 0, -BOT_H - 22);
	lv_obj_set_hidden(toast, true);
	/* the settings panel over the right part of the picture */
	panel = fsapp_box(scr, SCR_W - 196, TOP_H, 196, SCR_H - TOP_H - BOT_H, LV_OPA_80);
	for(int i = 0; i < 12; i++) {
		rows[i] = fsapp_box(panel, 0, i * ROW_H, 196, ROW_H, LV_OPA_TRANSP);
		lv_obj_t * n = fsapp_label(rows[i], font_12, C_TEXT), * v = fsapp_label(rows[i], font_12, C_ACCENT);
		lv_obj_align(n, LV_ALIGN_LEFT_MID, 6, 0);
		lv_obj_align(v, LV_ALIGN_RIGHT_MID, -6, 0);
	}
	lv_obj_set_hidden(panel, true);
	help = fsapp_box(scr, 0, TOP_H, SCR_W, SCR_H - TOP_H - BOT_H, LV_OPA_80);
	lv_obj_t * ht = fsapp_label(help, font_12, C_TEXT);
	lv_obj_align(ht, LV_ALIGN_TOP_LEFT, 6, 4);
	lv_label_set_text(ht, _("Centre, Enter, Space: photo / record     Menu, S: settings\n"
	                        "Right soft key, V: photo / video     Call: last shot\n"
	                        "Up / Down, Z / X: zoom     Left / Right, E / D: exposure\n"
	                        "W: white balance   I: ISO   C: colour   R: size   Q: quality\n"
	                        "K: sharpness   N: noise filter   F: mains flicker   G: grid\n"
	                        "A: focus   L: AF measure (H3A / software)   T: self-timer\n"
	                        "B: flash   H: these keys   Esc: back / close"));
	lv_obj_set_hidden(help, true);
}

static int shots_left(void) {
	static double mb = -1;
	static uint32_t when;
	if(mb < 0 || fsapp_tick() - when > 2000) {	/* the free space where the shots go, every 2 s */
		struct statvfs s;
		const char * dir = fsapp_media_dir(set.video);	/* its partition: /data or /card */
		char root[16];
		snprintf(root, sizeof(root), "%.*s", (int)(strrchr(dir, '/') - dir), dir);
		mb = statvfs(root, &s) == 0 ? (double)s.f_bavail * s.f_frsize / 1e6 : 0;
		when = fsapp_tick();
	}
	return set.video ? (int)(mb * 1000 / video_sizes[set.video_size].kbs / 60)
	                 : (int)(mb / photo_sizes[set.photo_size].mb);
}

/* ui_update runs on every pass of the loop, and LVGL redraws a label (with the bar and the live picture under it, and
 * sends that to the screen) on every set, even of the same text or colour: set them only when they change */
static void label_text(lv_obj_t * l, const char * s) {
	const char * o = lv_label_get_text(l);
	if(!o || strcmp(o, s)) lv_label_set_text(l, s);
}
static void label_color(lv_obj_t * l, lv_color_t col) {
	if(!lv_color_eq(lv_obj_get_style_text_color(l, 0), col)) lv_obj_set_style_text_color(l, col, 0);
}

static void ui_update(void) {
	char b[64], c[96];
	cam_state_t st;
	cam_state(cam, &st);
	if(set.video) snprintf(b, sizeof(b), LV_SYMBOL_VIDEO " %s", video_sizes[set.video_size].name);
	else snprintf(b, sizeof(b), LV_SYMBOL_IMAGE " %s", photo_sizes[set.photo_size].name);
	label_text(top_l, b);
	static const char * const fshort[FOCUS_N] = {"AF", "INF", "MACRO", "MF"};
	bool af_sw = set.focus == FOCUS_AUTO && cam_af_source_get(cam) == AFS_VIEW;	/* autofocus on the viewfinder */
	/* the flash: a bolt when on (the video light in video), with A in auto (photos only); "fps" goes then, so
	 * the line still fits between the side labels */
	const char * fl = !cam_flash_ready(cam) || set.flash == FLASH_OFF || (set.video && set.flash == FLASH_AUTO) ? "" :
	                  set.flash == FLASH_AUTO ? LV_SYMBOL_CHARGE "A  " : LV_SYMBOL_CHARGE "  ";
	snprintf(c, sizeof(c), "%s%s%s  %s  %+.1f  ISO %d  %s%.0f%s", fl, fshort[set.focus], af_sw ? " sw" : "",
	         wb_short[set.img.wb],
	         set.img.ev / 3.0, st.iso, set.img.effect != FX_NORMAL ? "FX  " : "", st.fps, fl[0] ? "" : " fps");
	label_text(top_c, c);
	if(cam_recording(cam)) {
		int s = (int)cam_rec_seconds(cam);
		snprintf(b, sizeof(b), "%s REC %02d:%02d", (fsapp_tick() / 500) & 1 ? LV_SYMBOL_STOP : " ", s / 60, s % 60);
		label_color(top_r, lv_color_hex(0xff4040));
	} else if(job_busy == 1) {
		snprintf(b, sizeof(b), "%s", _("saving..."));
		label_color(top_r, C_WARN);
	} else {
		int n = shots_left();
		if(set.video) snprintf(b, sizeof(b), _("%d min"), n);
		else snprintf(b, sizeof(b), "%d", n);
		label_color(top_r, C_TEXT);
	}
	label_text(top_r, b);
	if(panel_open) label_text(hint, _("Up/Down: item   Left/Right: change   Menu: close"));
	else if(view_last) label_text(hint, _("Esc: back"));
	else if(set.video) label_text(hint, cam_recording(cam) ? _("Centre: stop   Up/Down: zoom")
	                                                : _("Centre: record   Menu: settings   H: keys"));
	else label_text(hint, _("Centre: photo   Menu: settings   H: keys   Esc: exit"));
	for(int i = 0; i < 4; i++) {
		if(set.grid && !panel_open && !view_last) lv_obj_set_hidden(grid_l[i], false);
		else lv_obj_set_hidden(grid_l[i], true);
	}
	uint32_t now = fsapp_tick();
	if(!lv_obj_is_hidden(toast) && (int32_t)(now - toast_until) > 0) lv_obj_set_hidden(toast, true);
	if(!lv_obj_is_hidden(zoom_l) && (int32_t)(now - zoom_until) > 0) lv_obj_set_hidden(zoom_l, true);
	if(!lv_obj_is_hidden(thumb) && (int32_t)(now - toast_until) > 0) lv_obj_set_hidden(thumb, true);
}

static void menu_draw(void) {
	char b[32];
	int vis = (SCR_H - TOP_H - BOT_H) / ROW_H;
	if(vis > 12) vis = 12;
	if(menu_sel < menu_top) menu_top = menu_sel;
	if(menu_sel >= menu_top + vis) menu_top = menu_sel - vis + 1;
	for(int i = 0; i < 12; i++) {
		int m = menu_top + i;
		if(i >= vis || m >= M_N) { lv_obj_set_hidden(rows[i], true); continue; }
		lv_obj_set_hidden(rows[i], false);
		lv_label_set_text(lv_obj_get_child(rows[i], 0), menu_label(m));
		lv_obj_t * v = lv_obj_get_child(rows[i], 1);
		lv_label_set_text(v, m == M_RESET ? "" : menu_value(m, b, sizeof(b)));
		bool on = m == menu_sel;
		lv_obj_set_style_bg_color(rows[i], C_ACCENT, 0);
		lv_obj_set_style_bg_opa(rows[i], on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
		lv_obj_set_style_text_color(v, on ? lv_color_hex(0xffffff) : C_ACCENT, 0);
	}
}

/* ---------- actions ---------- */

static void restart_view(void) {
	int w = set.video ? video_sizes[set.video_size].w : SCR_W, h = set.video ? video_sizes[set.video_size].h : SCR_H;
	if(cam_view_w(cam) == w && cam_view_h(cam) == h && cam_view_fd(cam) >= 0) return;
	cam_view_stop(cam);
	if(cam_view_start(cam, w, h)) show_toast("%s", cam_error());
}

static void apply(void) {
	cam_set_image(cam, &set.img);
	cam_video_smooth(cam, set.video && set.vsmooth);
	settings_save();
}

/* the AF frame around the area autofocus judges: white while it works, green or red after */
static void af_frame(lv_color_t col, bool show) {
	lv_obj_set_style_border_color(af_box, col, 0);
	lv_obj_set_hidden(af_box, !show);
}

static void autofocus(void) {
	cam_af_start(cam);
	af_frame(lv_color_hex(0xffffff), true);
	af_until = 0;
}

/* the lens for the focus setting; start: also run autofocus in auto */
static void focus_apply(bool start) {
	switch(set.focus) {
	case FOCUS_AUTO: if(start) autofocus(); break;
	case FOCUS_FAR: cam_focus_set(cam, FOCUS_FAR_POS); break;
	case FOCUS_NEAR: cam_focus_set(cam, FOCUS_NEAR_POS); break;
	case FOCUS_MANUAL: cam_focus_set(cam, set.focus_pos); break;
	}
}

/* one step of setting m in direction d (also the hotkeys); returns the text for a toast */
static void change(int m, int d) {
	char b[32];
	switch(m) {
	case M_MODE:
		if(cam_recording(cam)) return;
		set.video = !set.video;
		restart_view();
		break;
	case M_PHOTO: set.photo_size = wrap(set.photo_size, -d, N_PHOTO); break;
	case M_VIDEO:
		if(cam_recording(cam)) return;
		set.video_size = wrap(set.video_size, d, N_VIDEO);
		restart_view();
		break;
	case M_VSMOOTH: set.vsmooth = !set.vsmooth; break;	/* apply() hands it to the camera */
	case M_QUALITY: set.quality = wrap(set.quality, d, 3); break;
	case M_FOCUS:
		set.focus = wrap(set.focus, d, FOCUS_N);
		focus_apply(true);
		break;
	case M_FOCUSPOS:	/* moving the lens by hand makes the focus manual */
		set.focus = FOCUS_MANUAL;
		set.focus_pos = clampi(cam_focus_get(cam) + d * 32, 0, CAM_FOCUS_MAX);
		cam_focus_set(cam, set.focus_pos);
		break;
	case M_FLASH:
		set.flash = wrap(set.flash, d, FLASH_N);
		cam_flash_mode(cam, (enum cam_flash)set.flash);
		if(cam_recording(cam)) cam_torch(cam, set.flash == FLASH_ON);
		break;
	case M_AFSRC:
		set.af_src = wrap(set.af_src, d, AFS_N);
		cam_af_source(cam, (enum cam_af_src)set.af_src);
		break;
	case M_WB: set.img.wb = (enum cam_wb)wrap(set.img.wb, d, WB_N); break;
	case M_EV: set.img.ev = clampi(set.img.ev + d, -6, 6); break;
	case M_ISO: set.img.iso = (enum cam_iso)wrap(set.img.iso, d, ISO_N); break;
	case M_EFFECT: set.img.effect = (enum cam_effect)wrap(set.img.effect, d, FX_N); break;
	case M_CONTRAST: set.img.contrast = clampi(set.img.contrast + d, -2, 2); break;
	case M_BRIGHT: set.img.brightness = clampi(set.img.brightness + d, -2, 2); break;
	case M_SHARP: set.img.sharpness = (enum cam_level)wrap(set.img.sharpness, d, LVL_N); break;
	case M_NR: set.img.denoise = (enum cam_level)wrap(set.img.denoise, d, LVL_N); break;
	case M_FLICKER: set.img.antibanding = !set.img.antibanding; break;
	case M_GRID: set.grid = !set.grid; break;
	case M_TIMER: set.timer = wrap(set.timer, d, 3); break;
	case M_RESET:
		if(d) return;
		set = (settings_t){.video = set.video, .photo_size = 1, .quality = 1, .flash = FLASH_AUTO, .vsmooth = true,
		                   .img = {.wb = WB_AUTO, .effect = FX_NORMAL, .sharpness = LV_NORMAL, .denoise = LV_NORMAL,
		                           .antibanding = true}};
		cam_af_source(cam, (enum cam_af_src)set.af_src);
		cam_flash_mode(cam, (enum cam_flash)set.flash);
		if(cam_recording(cam)) cam_torch(cam, false);
		restart_view();
		break;
	}
	apply();
	if(!panel_open) show_toast("%s: %s", menu_label(m), m == M_RESET ? _("done") : menu_value(m, b, sizeof(b)));
	if(panel_open) menu_draw();
}

static void * save_thread(void * arg) {
	cam_photo_save((cam_photo_t *)arg);
	job_busy = 2;
	return NULL;
}

static void take_photo(void) {
	if(job_busy) { show_toast("%s", _("still saving the last photo")); return; }
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	if(!last_shot) last_shot = malloc(SCR_W * SCR_H * 4);
	if(last_shot) memcpy(last_shot, canvas_buf, SCR_W * SCR_H * 4);
	/* the viewfinder stops for the full frame: show it is being taken */
	show_toast("%s", _("taking the photo..."));
	lv_refr_now(NULL);
	if(cam_photo(cam, photo_sizes[set.photo_size].w, photo_sizes[set.photo_size].h, false, &job)) {
		show_toast(_("photo failed: %s"), cam_error());
		return;
	}
	const char * dir = fsapp_media_dir(false);
	mkdir(dir, 0755);
	job.when = tm;
	job.quality = qualities[set.quality].q;
	snprintf(job.path, sizeof(job.path), "%s/IMG_%04d%02d%02d_%02d%02d%02d.jpg", dir, tm.tm_year + 1900,
	         tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	snprintf(last_name, sizeof(last_name), "%s", strrchr(job.path, '/') + 1);
	job_busy = 1;
	if(pthread_create(&job_thread, NULL, save_thread, &job)) { job_busy = 0; return; }
	pthread_detach(job_thread);
	/* the shot, small, in the corner */
	static uint32_t small[80 * 60];
	for(int y = 0; y < 60; y++)
		for(int x = 0; x < 80; x++) small[y * 80 + x] = canvas_buf[y * 4 * SCR_W + x * 4];
	lv_canvas_set_buffer(thumb, small, 80, 60, LV_COLOR_FORMAT_XRGB8888);
	lv_obj_set_hidden(thumb, false);
	show_toast("%s", job.raw ? _("saving (on the processor, a few seconds)...") : _("saving..."));
}

static void record(void) {
	if(cam_recording(cam)) {
		cam_torch(cam, false);
		int n = cam_rec_stop(cam);
		if(n < 0) show_toast("%s", _("video failed"));
		else show_toast(_("saved %s"), last_name);
		return;
	}
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char p[128];
	const char * dir = fsapp_media_dir(true);
	mkdir(dir, 0755);
	snprintf(p, sizeof(p), "%s/VID_%04d%02d%02d_%02d%02d%02d.avi", dir, tm.tm_year + 1900, tm.tm_mon + 1,
	         tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	if(cam_rec_start(cam, p, 80)) { show_toast(_("cannot record: %s"), cam_error()); return; }
	if(set.flash == FLASH_ON) cam_torch(cam, true);
	snprintf(last_name, sizeof(last_name), "%s", strrchr(p, '/') + 1);
}

/* a photo, the pre-flash first when the flash will fire (the main loop takes the photo after it) */
static void shoot(void) {
	if(job_busy) { take_photo(); return; }	/* it says the last photo is still being saved */
	if(cam_flash_wanted(cam)) {
		cam_preflash_start(cam);
		if(cam_preflash_running(cam)) { shot_after_pf = true; return; }
	}
	take_photo();
}

static void shutter(void) {
	/* the shot follows the focusing or the pre-flash already going on */
	if(cam_af_state(cam) == AF_RUNNING || shot_after_pf) return;
	if(set.video) {
		if(!cam_recording(cam) && set.focus == FOCUS_AUTO) { autofocus(); rec_after_af = true; return; }
		record();
		return;
	}
	if(countdown >= 0) { countdown = -1; lv_obj_set_hidden(timer_l, true); return; }	/* cancel */
	if(timers[set.timer]) {
		countdown = timers[set.timer];
		countdown_next = fsapp_tick() + 1000;
		lv_label_set_text_fmt(timer_l, "%d", countdown);
		lv_obj_set_hidden(timer_l, false);
		return;
	}
	if(set.focus == FOCUS_AUTO) { autofocus(); shot_after_af = true; return; }
	shoot();
}

/* ---------- "perf": where the time of a frame goes (development, a log line every 2 s) ---------- */

static struct {
	bool on;
	int frames;		/* frames the program took */
	uint32_t seq0;		/* the sensor's frame number at the start */
	double t0, cpu0, mark;	/* wall and process CPU time at the start; the last stage's end */
	double take, aut, draw, rec, lv;	/* summed stage times */
} perf;

static double clock_s(clockid_t id) {
	struct timespec t;
	clock_gettime(id, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
/* the time since the last stage's end goes to a stage */
#define PERF(stage) do { if(perf.on) { double t_ = clock_s(CLOCK_MONOTONIC); perf.stage += t_ - perf.mark; perf.mark = t_; } } while(0)
#define PERF_MARK() do { if(perf.on) perf.mark = clock_s(CLOCK_MONOTONIC); } while(0)

static void perf_start(bool on) {
	cam_state_t st;
	cam_state(cam, &st);
	memset(&perf, 0, sizeof(perf));
	perf.on = on;
	perf.seq0 = st.seq;
	perf.t0 = clock_s(CLOCK_MONOTONIC);
	perf.cpu0 = clock_s(CLOCK_PROCESS_CPUTIME_ID);
}

static void perf_report(void) {
	double el = clock_s(CLOCK_MONOTONIC) - perf.t0;
	if(!perf.on || el < 2 || !perf.frames) return;
	cam_state_t st;
	cam_state(cam, &st);
	double n = perf.frames;
	fprintf(stderr, "camera: perf %.1f s: %d frames taken of %u from the sensor (%.1f fps, a sensor frame %.1f ms "
	        "of %d rows); ms per frame: take %.1f, auto %.1f, draw %.1f, video %.1f, lvgl %.1f; CPU %.0f%%; "
	        "exposure %.1f ms, ISO %d%s\n",
	        el, perf.frames, st.seq - perf.seq0, n / el, st.frame_s * 1e3, st.rows, perf.take / n * 1e3,
	        perf.aut / n * 1e3, perf.draw / n * 1e3, perf.rec / n * 1e3, perf.lv / n * 1e3,
	        (clock_s(CLOCK_PROCESS_CPUTIME_ID) - perf.cpu0) / el * 100, st.exposure_s * 1e3, st.iso,
	        cam_recording(cam) ? ", recording" : "");
	perf_start(true);
}

/* development, over ssh: echo 'scan 32' > /tmp/camera.cmd; kill -USR2 <pid>; the results go to the log
 *   af          autofocus, no shot          focus N    the lens to N (0 far .. 1023 near)
 *   scan STEP   the whole lens range in steps of STEP, up and back down, the sharpness at each position
 *   shot        a photo, the lens as it is (the flash as set)
 *   lenstime    the lens drive's speed for moves of several lengths
 *   perf        on / off: every 2 s, frames taken and from the sensor, ms per stage of a frame, CPU, exposure
 *   double N    moves of N steps or more as double steps
 *   h3a ...     the ISP's AF statistics: c0/c1 <11 coefficients>, rgb N, words FV SUM, detail X, dump 0|1, retry
 *   src N       autofocus measures 0 the ISP's statistics, 1 the viewfinder (the setting, not saved)
 *   fl ...      the flash: fire MA MS, torch 0|1, pre (the pre-flash alone)
 *   bin 0|1     the viewfinder from the sensor's 2x2 binning (about 21 fps) or scaled 1/2 (10.7 fps): the ccs
 *               module's e72_binning set, the viewfinder restarted in that mode */
static void remote_command(void) {
	char b[64] = "";
	int v;
	FILE * f = fopen("/tmp/camera.cmd", "r");
	if(!f) return;
	if(!fgets(b, sizeof(b), f)) b[0] = 0;
	fclose(f);
	b[strcspn(b, "\n")] = 0;
	fprintf(stderr, "camera: command '%s'\n", b);
	if(!strcmp(b, "af")) autofocus();
	else if(sscanf(b, "scan %d", &v) == 1) { cam_af_scan(cam, v); af_frame(lv_color_hex(0xffffff), true); af_until = 0; }
	else if(sscanf(b, "focus %d", &v) == 1) cam_focus_set(cam, v);
	else if(!strcmp(b, "shot")) { if(!shot_after_pf) shoot(); }	/* the lens as it is, the flash as set */
	else if(!strcmp(b, "lenstime")) cam_lens_timing(cam);
	else if(!strcmp(b, "perf")) perf_start(!perf.on);
	else if(sscanf(b, "double %d", &v) == 1) cam_lens_double(v);
	else if(!strncmp(b, "h3a ", 4)) { if(cam_h3a_debug(cam, b + 4)) fprintf(stderr, "camera: h3a: not understood\n"); }
	else if(sscanf(b, "src %d", &v) == 1 && v >= 0 && v < AFS_N) { set.af_src = v; cam_af_source(cam, (enum cam_af_src)v); }
	else if(!strncmp(b, "fl ", 3)) { if(cam_flash_debug(cam, b + 3)) fprintf(stderr, "camera: fl: not understood\n"); }
	else if(sscanf(b, "bin %d", &v) == 1) {
		int on = cam_binning(v != 0);
		if(on < 0) fprintf(stderr, "camera: binning: the ccs module has no e72_binning parameter\n");
		else {
			cam_view_stop(cam);	/* the sensor takes the mode as its stream starts */
			restart_view();
			perf_start(perf.on);	/* the new stream numbers its frames from 0 again */
			if(cam_recording(cam) && set.flash == FLASH_ON) cam_torch(cam, true);	/* it went out */
			cam_state_t st;
			cam_state(cam, &st);
			fprintf(stderr, "camera: binning %s (%d rows)\n", on ? "on" : "off", st.rows);
		}
	}
	if(panel_open) menu_draw();
}

static void set_zoom(float z) {
	cam_zoom(cam, z);
	lv_label_set_text_fmt(zoom_l, "x%.1f", (double)cam_zoom_get(cam));
	lv_obj_set_hidden(zoom_l, false);
	zoom_until = fsapp_tick() + 1500;
}

static void show_last(bool on) {
	view_last = on && last_shot;
	if(view_last) {
		memcpy(canvas_buf, last_shot, SCR_W * SCR_H * 4);
		lv_obj_invalidate(canvas);
		show_toast("%s", last_name);
	}
}

/* ---------- keys ---------- */

static void key(int code, int scan) {
	static const int hot_menu[][2] = {	/* letter -> menu row (direction +1) */
		{KEY_W, M_WB}, {KEY_I, M_ISO}, {KEY_C, M_EFFECT}, {KEY_R, -1}, {KEY_Q, M_QUALITY}, {KEY_K, M_SHARP},
		{KEY_N, M_NR}, {KEY_F, M_FLICKER}, {KEY_G, M_GRID}, {KEY_T, M_TIMER}, {KEY_V, M_MODE},
		{KEY_L, M_AFSRC}, {KEY_B, M_FLASH}};
	(void)scan;
	if(help_open) { help_open = false; lv_obj_set_hidden(help, true); return; }
	if(view_last) { show_last(false); return; }
	if(panel_open) {
		switch(code) {
		case KEY_UP: menu_sel = wrap(menu_sel, -1, M_N); menu_draw(); return;
		case KEY_DOWN: menu_sel = wrap(menu_sel, 1, M_N); menu_draw(); return;
		case KEY_LEFT: change(menu_sel, -1); return;
		case KEY_RIGHT: change(menu_sel, 1); return;
		case KEY_ENTER: case KEY_SPACE: change(menu_sel, menu_sel == M_RESET ? 0 : 1); return;
		case KEY_LEFTALT: case KEY_ESC: case KEY_S: case KEY_END:
			panel_open = false;
			lv_obj_set_hidden(panel, true);
			return;
		}
		return;
	}
	switch(code) {
	case KEY_ENTER: case KEY_SPACE: shutter(); return;
	case KEY_LEFTALT: case KEY_S:
		panel_open = true;
		menu_draw();
		lv_obj_set_hidden(panel, false);
		return;
	case KEY_ESC: case KEY_END:
		if(countdown >= 0) { countdown = -1; lv_obj_set_hidden(timer_l, true); return; }
		fsapp_quit = 1;
		return;
	case KEY_LEFTMETA: change(M_MODE, 1); return;
	case KEY_TAB: show_last(true); return;
	case KEY_UP: case KEY_Z: set_zoom(cam_zoom_get(cam) * 1.25f); return;
	case KEY_DOWN: case KEY_X: set_zoom(cam_zoom_get(cam) / 1.25f); return;
	case KEY_LEFT: case KEY_D: change(M_EV, -1); return;
	case KEY_RIGHT: case KEY_E: change(M_EV, 1); return;
	case KEY_H: help_open = true; lv_obj_set_hidden(help, false); return;
	case KEY_A: autofocus(); return;
	}
	for(size_t i = 0; i < sizeof(hot_menu) / sizeof(hot_menu[0]); i++)
		if(hot_menu[i][0] == code) {
			change(hot_menu[i][1] < 0 ? (set.video ? M_VIDEO : M_PHOTO) : hot_menu[i][1], 1);
			return;
		}
}

/* ---------- main ---------- */

int camera_main(void) {
	signal(SIGUSR1, on_usr1);
	signal(SIGUSR2, on_usr2);
	fsapp_init();
	tables_init();
	settings_load();
	cam = cam_open();
	if(!cam) { fsapp_error(_("The camera is not available."), cam_error()); return 1; }
	cam_af_source(cam, (enum cam_af_src)set.af_src);
	cam_flash_mode(cam, (enum cam_flash)set.flash);
	ui_build();
	apply();
	restart_view();
	if(cam_view_fd(cam) < 0) { fsapp_error(_("The camera is not available."), cam_error()); cam_close(cam); return 1; }
	focus_apply(true);
	uint32_t woke = 0;
	int scan = 0;
	while(!fsapp_quit) {
		uint32_t now = fsapp_tick();
		if(now - woke > 10000) { fsapp_wake_lights(); woke = now; }	/* the screen light dims after 15 s */
		struct input_event ev;
		while(fsapp_read(&ev)) {
			if(ev.type == EV_MSC && ev.code == MSC_SCAN) scan = ev.value;
			else if(ev.type == EV_KEY && (ev.value == 1 || (ev.value == 2 && (ev.code == KEY_UP || ev.code == KEY_DOWN ||
			        ((ev.code == KEY_LEFT || ev.code == KEY_RIGHT) && panel_open))))) key(ev.code, scan);
		}
		if(remote_shutter) { remote_shutter = 0; shutter(); }
		if(remote_cmd) { remote_cmd = 0; remote_command(); }
		/* a frame: auto exposure, white balance and focus first (a lens move ordered early in the frame
		 * spoils fewer frames), then the picture and video */
		uint64_t t;
		PERF_MARK();
		const uint8_t * f = cam_view_frame(cam, &t);
		if(f) {
			PERF(take);
			cam_auto(cam, f);
			PERF(aut);
			/* recording at more than 15 fps (the binned 21), the screen shows every second frame: the picture
			 * (~11 ms) and LVGL (~13 ms) on top of the encoder kept a 320x240 recording at 19.5 of 21 fps */
			static unsigned shown;
			cam_state_t cs;
			cam_state(cam, &cs);
			bool show = !cam_recording(cam) || cs.frame_s > 1 / 15.0 || (++shown & 1);
			if(!view_last && show) {
				draw_frame(f, cam_view_w(cam), cam_view_h(cam), canvas_buf);
				lv_obj_invalidate(canvas);
			}
			PERF(draw);
			if(cam_recording(cam) && cam_rec_frame(cam, f, t) < 0) {
				cam_torch(cam, false);
				cam_rec_stop(cam);
				show_toast("%s", _("recording stopped (card full or 1 GB)"));
			}
			PERF(rec);
			perf.frames += perf.on;
		}
		if(countdown >= 0 && (int32_t)(now - countdown_next) >= 0) {
			if(--countdown <= 0) {
				countdown = -1;
				lv_obj_set_hidden(timer_l, true);
				if(set.focus == FOCUS_AUTO) { autofocus(); shot_after_af = true; }
				else shoot();
			} else {
				lv_label_set_text_fmt(timer_l, "%d", countdown);
				countdown_next = now + 1000;
			}
		}
		{	/* autofocus finished: the frame colour, then the shot or the recording that waited for it */
			enum cam_af s = cam_af_state(cam);
			if(s != AF_RUNNING && !lv_obj_is_hidden(af_box) && !af_until) {
				af_frame(s == AF_OK ? lv_color_hex(0x40e040) : lv_color_hex(0xff4040), true);
				af_until = now + 1500;
				if(shot_after_af) { shot_after_af = false; shoot(); }
				if(rec_after_af) { rec_after_af = false; record(); }
				if(panel_open) menu_draw();
			}
			if(af_until && (int32_t)(now - af_until) > 0) { af_frame(lv_color_hex(0xffffff), false); af_until = 0; }
		}
		if(job_busy == 2) {
			job_busy = 0;
			if(job.result) show_toast("%s", _("the photo could not be saved"));
			else show_toast(_("saved %s (%.1f s)"), last_name, job.seconds);
		}
		if(shot_after_pf && !cam_preflash_running(cam)) {	/* the pre-flash has measured: the photo */
			shot_after_pf = false;
			take_photo();
		}
		if(fsapp_resumed) {	/* the shell stopped us (a call): the guard put the video light out */
			fsapp_resumed = 0;
			if(cam_recording(cam) && set.flash == FLASH_ON) {
				cam_torch(cam, false);
				cam_torch(cam, true);
			}
		}
		ui_update();
		static uint32_t logged;
		if(now - logged > 10000) {	/* a status line for /tmp/camera.log (camera.sh) */
			cam_state_t st;
			cam_state(cam, &st);
			fprintf(stderr, "camera: %.1f fps, Y %.0f, exposure %.1f ms, ISO %d, wb %.2f %.2f, zoom %.1f\n",
			        (double)st.fps, (double)st.luma, st.exposure_s * 1e3, st.iso, (double)st.wb_r, (double)st.wb_b,
			        (double)cam_zoom_get(cam));
			logged = now;
		}
		PERF_MARK();
		uint32_t idle = lv_timer_handler();
		PERF(lv);
		perf_report();
		struct pollfd p[2] = {{.fd = cam_view_fd(cam), .events = POLLIN}, {.fd = fsapp_keypad(), .events = POLLIN}};
		poll(p, 2, idle > 30 ? 30 : (int)idle);
	}
	cam_torch(cam, false);	/* before the slow end of a video file */
	if(cam_recording(cam)) cam_rec_stop(cam);
	for(int i = 0; job_busy == 1 && i < 200; i++) usleep(50000);	/* let a photo being saved finish */
	cam_close(cam);
	return 0;
}
