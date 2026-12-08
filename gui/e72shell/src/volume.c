/* SPDX-License-Identifier: MIT */
/* Volume: the side keys (volume up / down, the voice key = mute), a speaker
 * icon in the status bar and a pop-up bar. The level lives in /etc/e72-volume
 * (LEVEL=0..100, MUTE=0|1) for every program; with a sound card it is applied
 * to the card's playback mixer straight through the ALSA control ioctls (no
 * alsa-lib, no amixer fork). Without a card (the E72 has none yet: the audio
 * goes through the modem DSP, docs/audio.md) only the level is kept.
 * During a voice call the up / down keys set the call volume instead: e72-phoned's level 0..9 (the modem's
 * speech gain, /etc/e72-call.conf), asked over its control socket. */
#include "shell.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#define CONF "/etc/e72-volume"
#define CTL "/dev/snd/controlC0"
#define STEP 5
#define PHONED_SOCK "/run/e72-phoned.sock"
#define CALL_F "/run/e72-phoned.call"
#define CALL_MAX 9

static int level = 60;
static bool muted;
static lv_obj_t * st_icon, * osd, * osd_icon, * osd_bar, * osd_pct;
static lv_timer_t * hide_t;

static void load(void) {
	FILE * f = fopen(CONF, "r");
	char l[48];
	while(f && fgets(l, sizeof(l), f)) {
		if(!strncmp(l, "LEVEL=", 6)) level = atoi(l + 6);
		else if(!strncmp(l, "MUTE=", 5)) muted = atoi(l + 5) != 0;
	}
	if(f) fclose(f);
	if(level < 0) level = 0;
	if(level > 100) level = 100;
}

static void save(void) {
	FILE * f = fopen(CONF ".tmp", "w");
	if(!f) return;
	fprintf(f, "LEVEL=%d\nMUTE=%d\n", level, muted);
	if(fclose(f) == 0) rename(CONF ".tmp", CONF);
}

/* the card's main playback controls: "Master", else "PCM", "Speaker", else the
 * first "... Playback Volume"; the matching "... Playback Switch" mutes */
static int pick(const struct snd_ctl_elem_id * ids, unsigned n, const char * suffix) {
	static const char * pref[] = {"Master", "PCM", "Speaker", "Headphone"};
	char want[64];
	for(unsigned p = 0; p < sizeof(pref) / sizeof(pref[0]); p++) {
		snprintf(want, sizeof(want), "%s %s", pref[p], suffix);
		for(unsigned i = 0; i < n; i++)
			if(ids[i].iface == SNDRV_CTL_ELEM_IFACE_MIXER && !strcmp((const char *)ids[i].name, want)) return (int)i;
	}
	for(unsigned i = 0; i < n; i++) {
		const char * nm = (const char *)ids[i].name;
		size_t a = strlen(nm), b = strlen(suffix);
		if(ids[i].iface == SNDRV_CTL_ELEM_IFACE_MIXER && a > b && !strcmp(nm + a - b, suffix)) return (int)i;
	}
	return -1;
}

static void put(int fd, const struct snd_ctl_elem_id * id, bool is_switch) {
	struct snd_ctl_elem_info info;
	memset(&info, 0, sizeof(info));
	info.id = *id;
	if(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0) return;
	struct snd_ctl_elem_value v;
	memset(&v, 0, sizeof(v));
	v.id = *id;
	unsigned cnt = info.count < 128 ? info.count : 128;
	for(unsigned c = 0; c < cnt; c++) {
		if(is_switch) v.value.integer.value[c] = !muted;
		else {
			long lo = info.value.integer.min, hi = info.value.integer.max;
			v.value.integer.value[c] = lo + (hi - lo) * level / 100;   /* the switch mutes */
		}
	}
	ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v);
}

/* true when a card took the level */
static bool apply(void) {
	int fd = open(CTL, O_RDWR | O_CLOEXEC);
	if(fd < 0) return false;
	struct snd_ctl_elem_list list;
	memset(&list, 0, sizeof(list));
	bool ok = false;
	if(ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0 && list.count) {
		struct snd_ctl_elem_id * ids = calloc(list.count, sizeof(*ids));
		list.space = list.count;
		list.pids = ids;
		if(ids && ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0) {
			int vi = pick(ids, list.used, "Playback Volume");
			int si = pick(ids, list.used, "Playback Switch");
			if(vi >= 0) { put(fd, &ids[vi], false); ok = true; }
			if(si >= 0) put(fd, &ids[si], true);
			else if(vi >= 0 && muted) {   /* no switch: mute = volume 0 */
				int keep = level;
				level = 0;
				put(fd, &ids[vi], false);
				level = keep;
			}
		}
		free(ids);
	}
	close(fd);
	return ok;
}

static const char * icon(void) {
	return muted || !level ? LV_SYMBOL_MUTE : level < 50 ? LV_SYMBOL_VOLUME_MID : LV_SYMBOL_VOLUME_MAX;
}

static void show(bool card) {
	if(st_icon) {
		lv_label_set_text(st_icon, icon());
		lv_obj_set_style_text_color(st_icon, card ? C_TEXT : C_DIM, 0);
	}
}

static void hide(lv_timer_t * t) { lv_obj_set_hidden(osd, true); lv_timer_pause(t); }

static void osd_create(void) {
	osd = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(osd);
	lv_obj_set_size(osd, 200, 40);
	lv_obj_align(osd, LV_ALIGN_BOTTOM_MID, 0, -26);
	lv_obj_set_style_bg_color(osd, C_BAR, 0);
	lv_obj_set_style_bg_opa(osd, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(osd, 6, 0);
	lv_obj_set_style_border_color(osd, C_ACCENT, 0);
	lv_obj_set_style_border_width(osd, 1, 0);
	lv_obj_set_style_text_color(osd, C_TEXT, 0);
	osd_icon = lv_label_create(osd);
	lv_obj_set_style_text_font(osd_icon, font_20, 0);
	lv_obj_align(osd_icon, LV_ALIGN_LEFT_MID, 8, 0);
	osd_bar = lv_bar_create(osd);
	lv_obj_set_size(osd_bar, 110, 8);
	lv_obj_align(osd_bar, LV_ALIGN_LEFT_MID, 40, 0);
	lv_bar_set_range(osd_bar, 0, 100);
	lv_obj_set_style_bg_color(osd_bar, lv_color_hex(0x3a434c), LV_PART_MAIN);
	lv_obj_set_style_bg_color(osd_bar, C_ACCENT, LV_PART_INDICATOR);
	osd_pct = lv_label_create(osd);
	lv_obj_set_style_text_font(osd_pct, font_12, 0);
	lv_obj_align(osd_pct, LV_ALIGN_RIGHT_MID, -8, 0);
	lv_obj_set_hidden(osd, true);
	hide_t = lv_timer_create(hide, 1500, NULL);
	lv_timer_pause(hide_t);
}

static void popup(bool card) {
	if(!osd) osd_create();
	lv_label_set_text(osd_icon, icon());
	lv_bar_set_value(osd_bar, muted ? 0 : level, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(osd_bar, muted ? C_DIM : C_ACCENT, LV_PART_INDICATOR);
	if(muted) lv_label_set_text(osd_pct, _("mute"));
	else if(card) lv_label_set_text_fmt(osd_pct, "%d%%", level);
	else lv_label_set_text_fmt(osd_pct, "%d%% *", level);   /* *: no sound device */
	lv_obj_set_hidden(osd, false);
	lv_obj_move_foreground(osd);
	lv_timer_reset(hide_t);
	lv_timer_resume(hide_t);
}

/* a call with speech: e72-phoned's state word (/run/e72-phoned.call) */
static bool in_call(void) {
	static const char * talk[] = {"answered", "active", "holding", "held", "retrieving", "reconnecting", "swapping"};
	char s[32] = "";
	FILE * f = fopen(CALL_F, "r");
	if(!f) return false;
	if(!fgets(s, sizeof(s), f)) s[0] = 0;
	fclose(f);
	for(unsigned i = 0; i < sizeof(talk) / sizeof(talk[0]); i++)
		if(!strncmp(s, talk[i], strlen(talk[i]))) return true;
	return false;
}

/* "volume +" / "volume -" to e72-phoned: the new call level, -1 on failure */
static int call_volume(const char * arg) {
	int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", PHONED_SOCK);
	if(c < 0 || connect(c, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if(c >= 0) close(c);
		return -1;
	}
	struct timeval tv = {1, 0};
	setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	char req[16], r[32] = "";
	int n = snprintf(req, sizeof(req), "volume %s\n", arg);
	if(write(c, req, (size_t)n) == n) {
		shutdown(c, SHUT_WR);
		ssize_t k = read(c, r, sizeof(r) - 1);
		r[k > 0 ? k : 0] = 0;
	}
	close(c);
	return strncmp(r, "ok ", 3) ? -1 : atoi(r + 3);
}

static void popup_call(int l) {
	if(!osd) osd_create();
	lv_label_set_text(osd_icon, LV_SYMBOL_CALL);
	lv_bar_set_value(osd_bar, l * 100 / CALL_MAX, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(osd_bar, C_ACCENT, LV_PART_INDICATOR);
	lv_label_set_text_fmt(osd_pct, "%d/%d", l, CALL_MAX);
	lv_obj_set_hidden(osd, false);
	lv_obj_move_foreground(osd);
	lv_timer_reset(hide_t);
	lv_timer_resume(hide_t);
}

void volume_init(void) {
	load();
	show(apply());
}

void volume_status(lv_obj_t * bar) {
	st_icon = lv_label_create(bar);
	show(access(CTL, F_OK) == 0);
}

int volume_level(void) { return muted ? 0 : level; }

bool volume_key(const kev_t * ev, bool osd_on) {
	if((ev->code == K_VOLUP || ev->code == K_VOLDN) && in_call()) {
		int l = call_volume(ev->code == K_VOLUP ? "+" : "-");
		if(l >= 0 && osd_on) popup_call(l);
		return true;
	}
	if(ev->code == K_VOLUP) { level = level + STEP > 100 ? 100 : level + STEP; muted = false; }
	else if(ev->code == K_VOLDN) { level = level - STEP < 0 ? 0 : level - STEP; }
	else if(ev->code == K_VOICE) muted = !muted;
	else return false;
	save();
	bool card = apply();
	show(card);
	if(osd_on) popup(card);
	return true;
}
