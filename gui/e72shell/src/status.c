/* SPDX-License-Identifier: MIT */
/* Status bar: title | unread SMS (envelope + count) | cellular (bars + 2G/3G), wifi (fan of arcs), volume,
 * battery %, clock.
 * The two radios look different on purpose: bars = mobile network, arcs = Wi-Fi.
 * 2G/3G is green while mobile data is connected (e72-gprsd), blue while it connects, orange when the
 * modem's SIM link is lost (e72rt, until reboot), a dim "off" in flight mode.
 * Unread messages: /run/e72-phoned.state ("unread <n>", utils/e72-phoned.c), read every second; a rise
 * shows a toast, wakes the screen and buzzes (not in a call).
 * Calls (phone.c): a green handset during a call, an orange one with the count of missed calls not seen
 * yet (a rise shows a toast).
 * Location (gps.c) while it is on: green = GPS, blue = Wi-Fi or online, orange = the cell, an estimate
 * from the last GPS fix, or a receiver that does not answer; dim = no position yet. */
#include "shell.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static lv_obj_t * title, * clock_l, * bat_l, * wifi_box, * wifi_arcs[3], * wifi_dot, * wifi_x;
static lv_obj_t * cell_box, * cell_bars[4], * cell_l, * sms_l, * layout_l, * call_l, * gps_l;
static int sms_seen = -1, missed_seen = -1;
static bool call_shown;
int cell_poll(int * signal, int * gen);
int cell_data(void);
#define C_OFF lv_color_hex(0x3a434c)

static int read_int(const char * path, int def) {
	FILE * f = fopen(path, "r");
	int v = def;
	if(f) { if(fscanf(f, "%d", &v) != 1) v = def; fclose(f); }
	return v;
}
static void read_str(const char * path, char * buf, size_t n) {
	FILE * f = fopen(path, "r");
	buf[0] = 0;
	if(f) { if(fgets(buf, (int)n, f)) buf[strcspn(buf, "\n")] = 0; fclose(f); }
}

/* -1 = no wlan0, 0 = down, 1 = associated without ip, 2 = with ip; *dbm */
static int wifi_state(int * dbm) {
	char op[16];
	read_str("/sys/class/net/wlan0/operstate", op, sizeof(op));
	if(!op[0]) return -1;
	if(strcmp(op, "up")) return 0;
	/* no /proc/net/wireless (no wext in the kernel): the level from wpa_supplicant */
	if(wifi_signal(dbm) < 1) *dbm = -100;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq ifr = {0};
	snprintf(ifr.ifr_name, IFNAMSIZ, "wlan0");
	int ip = s >= 0 && ioctl(s, SIOCGIFADDR, &ifr) == 0;
	if(s >= 0) close(s);
	return ip ? 2 : 1;
}

/* the modem's SIM link is lost until a restart (e72rt's sim-stalled: a FIFO overflow, or the card that
 * stopped answering): ask once, with a buzz and the lights, whether to restart into Linux now */
static void sim_lost_pick(int i) { if(i == 0) shell_restart_into_linux(); }
static void sim_lost_ask(void) {
	static bool asked;
	if(asked || cell_data() != -1 || phone_in_call() || menu_active()) return;
	asked = true;
	shell_wake_lights();
	phone_vibrate(300);
	/* the menu says it all: a toast would sit under it */
	static const char * m[] = {"SIM lost: &restart now", "&Later (Menu: Restart into Linux)"};
	menu_open(m, 2, sim_lost_pick);
}

static void update_slow(lv_timer_t * t) {
	(void)t;
	/* battery: every second (update_battery), so a plugged cable shows at once */
	int gi = gps_indicator();
	lv_obj_set_hidden(gps_l, gi < 0);
	if(gi >= 0) lv_obj_set_style_text_color(gps_l, gi == 1 ? C_OK : gi == 3 ? C_ACCENT : gi == 2 || gi == 4 ? C_WARN : C_DIM, 0);
	/* cellular (only while the modem runtime exists): 4 bars by signal %, 2G/3G or x */
	int sig = 0, gen = 0, c = cell_poll(&sig, &gen);
	sim_lost_ask();
	lv_obj_set_hidden(cell_box, c < 0);
	if(c >= 0) {
		int b = c < 1 ? 0 : sig > 75 ? 4 : sig > 50 ? 3 : sig > 25 ? 2 : sig > 0 ? 1 : 0;
		for(int i = 0; i < 4; i++) lv_obj_set_style_bg_color(cell_bars[i], i < b ? C_TEXT : C_OFF, 0);
		int d = cell_data();
		if(c < 1 && d != -2 && d != -1) d = 0;
		lv_label_set_text(cell_l, d == -2 ? _("off") : c < 1 ? "x" : gen == 3 ? "3G" : gen == 2 ? "2G" : "");
		lv_obj_set_style_text_color(cell_l, d == -2 ? C_DIM : c < 1 || d == -1 ? C_WARN : d == 2 ? C_OK : d == 1 ? C_ACCENT : C_TEXT, 0);
	}
	/* wifi: fan of 3 arcs by dBm; grey = down / no signal, orange = no ip yet */
	int dbm = -100, w = wifi_state(&dbm);
	lv_obj_set_hidden(wifi_x, true);
	if(w < 0) { lv_obj_set_hidden(wifi_box, true); return; }
	lv_obj_set_hidden(wifi_box, false);
	int n = w < 1 ? 0 : dbm > -55 ? 3 : dbm > -67 ? 2 : dbm > -78 ? 1 : 0;
	lv_color_t on = w == 2 ? C_TEXT : C_WARN;
	lv_obj_set_style_bg_color(wifi_dot, w >= 1 ? on : C_OFF, 0);
	for(int i = 0; i < 3; i++) lv_obj_set_style_arc_color(wifi_arcs[i], i < n ? on : C_OFF, 0);
	if(w == 0) lv_obj_set_hidden(wifi_x, false);
}

/* battery: level icon and %; green lightning = charging, green = full, green plug = held at the charge
 * limit, orange plug = a cable is in but nothing charges (a fault: e.g. the charger left in high
 * impedance), orange % = 10 % or less */
static void update_battery(void) {
	int cap = read_int("/sys/class/power_supply/battery/capacity", -1);
	int cable = read_int("/sys/class/power_supply/usb/online", 0) > 0;
	char st[24] = "", text[48];
	read_str("/sys/class/power_supply/battery/status", st, sizeof(st));
	if(cap < 0) { lv_label_set_text(bat_l, ""); return; }
	const char * sym = cap > 80 ? LV_SYMBOL_BATTERY_FULL : cap > 55 ? LV_SYMBOL_BATTERY_3 :
	                   cap > 30 ? LV_SYMBOL_BATTERY_2 : cap > 10 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
	bool charging = !strcmp(st, "Charging"), full = !strcmp(st, "Full");
	/* held by the charge limit (Settings): not a fault */
	int lim = read_int("/sys/class/power_supply/battery/charge_control_end_threshold", 100);
	bool held = cable && !charging && lim < 100 && cap >= lim - 5;
	lv_color_t c = charging || full || held ? C_OK : cable || cap <= 10 ? C_WARN : C_TEXT;
	snprintf(text, sizeof(text), "%s%s %d%%", charging ? LV_SYMBOL_CHARGE " " : cable && !full ? LV_SYMBOL_USB " " : "", sym, cap);
	if(strcmp(text, lv_label_get_text(bat_l))) lv_label_set_text(bat_l, text);
	lv_obj_set_style_text_color(bat_l, c, 0);
}

static void update_sms(void) {
	char st[32];
	int n = 0;
	read_str("/run/e72-phoned.state", st, sizeof(st));
	if(sscanf(st, "unread %d", &n) != 1) n = 0;
	if(n == sms_seen) return;
	if(n > sms_seen && sms_seen >= 0) {
		shell_toast("New message (%d unread)", n);
		shell_wake_lights();
		if(!phone_in_call()) phone_vibrate(300);   /* the ringing has its own; in a call the earpiece is at the ear */
	}
	sms_seen = n;
	char t[24];
	snprintf(t, sizeof(t), LV_SYMBOL_ENVELOPE " %d", n);
	lv_label_set_text(sms_l, t);
	lv_obj_set_hidden(sms_l, n <= 0);
}

static void update_call(void) {
	int m = phone_missed();
	bool talk = phone_in_call();
	if(m > missed_seen && missed_seen >= 0) shell_toast("Missed call (%d)", m);
	if(m == missed_seen && talk == call_shown) return;
	missed_seen = m;
	call_shown = talk;
	if(talk) lv_label_set_text(call_l, LV_SYMBOL_CALL);
	else lv_label_set_text_fmt(call_l, LV_SYMBOL_CALL " %d", m);
	lv_obj_set_style_text_color(call_l, talk ? C_OK : C_WARN, 0);
	lv_obj_set_hidden(call_l, !talk && m <= 0);
}

static void update_clock(lv_timer_t * t) {
	(void)t;
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	char buf[8];
	if(tm.tm_year + 1900 < 2025) snprintf(buf, sizeof(buf), "--:--");   /* no rtc, not set yet */
	else strftime(buf, sizeof(buf), "%H:%M", &tm);
	if(strcmp(buf, lv_label_get_text(clock_l))) lv_label_set_text(clock_l, buf);
	update_battery();
	update_sms();
	update_call();
}

/* the keyboard layout (input.c): "UK" while Ukrainian is on */
void status_layout(bool uk) { lv_obj_set_hidden(layout_l, !uk); }

void status_set_title(const char * t) { char b[96]; lv_label_set_text(title, tr_label(t, b, sizeof(b))); }

void status_create(lv_obj_t * parent) {
	lv_obj_t * bar = lv_obj_create(parent);
	lv_obj_remove_style_all(bar);
	lv_obj_set_size(bar, SCR_W, BAR_H);
	lv_obj_set_pos(bar, 0, 0);
	lv_obj_set_style_bg_color(bar, C_BAR, 0);
	lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(bar, C_TEXT, 0);
	lv_obj_set_style_text_font(bar, font_12, 0);
	lv_obj_set_style_pad_hor(bar, 4, 0);
	lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_style_pad_column(bar, 8, 0);

	title = lv_label_create(bar);
	lv_obj_set_flex_grow(title, 1);
	lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_height(title, lv_font_get_line_height(font_12));   /* one line: "..." instead of wrapping */
	lv_label_set_text(title, "E72");

	layout_l = lv_label_create(bar);
	lv_obj_set_style_text_color(layout_l, C_WARN, 0);
	lv_label_set_text(layout_l, "UK");
	lv_obj_set_hidden(layout_l, true);

	call_l = lv_label_create(bar);
	lv_label_set_text(call_l, "");
	lv_obj_set_hidden(call_l, true);

	sms_l = lv_label_create(bar);
	lv_obj_set_style_text_color(sms_l, C_ACCENT, 0);
	lv_label_set_text(sms_l, "");
	lv_obj_set_hidden(sms_l, true);

	gps_l = lv_label_create(bar);
	lv_label_set_text(gps_l, LV_SYMBOL_GPS);
	lv_obj_set_hidden(gps_l, true);

	/* mobile network: rising bars + generation */
	cell_box = lv_obj_create(bar);
	lv_obj_remove_style_all(cell_box);
	lv_obj_set_size(cell_box, 32, 16);
	for(int i = 0; i < 4; i++) {
		lv_obj_t * b = cell_bars[i] = lv_obj_create(cell_box);
		lv_obj_remove_style_all(b);
		lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
		lv_obj_set_size(b, 3, 3 + 3 * i);
		lv_obj_set_pos(b, i * 4, 14 - (3 + 3 * i));
	}
	cell_l = lv_label_create(cell_box);
	lv_obj_set_style_text_font(cell_l, font_12, 0);
	lv_obj_set_pos(cell_l, 17, 0);
	lv_label_set_text(cell_l, "");
	lv_obj_set_hidden(cell_box, true);

	/* Wi-Fi: a fan (dot + 3 quarter arcs around the bottom centre) */
	wifi_box = lv_obj_create(bar);
	lv_obj_remove_style_all(wifi_box);
	lv_obj_set_size(wifi_box, 18, 12);
	for(int i = 0; i < 3; i++) {
		int r = 4 + 4 * i;   /* 4, 8, 12 */
		lv_obj_t * a = wifi_arcs[i] = lv_arc_create(wifi_box);
		lv_obj_remove_style_all(a);
		lv_obj_set_clickable(a, false);
		lv_obj_set_size(a, 2 * r, 2 * r);
		lv_obj_set_pos(a, 9 - r, 12 - r);
		lv_arc_set_bg_angles(a, 225, 315);
		lv_obj_set_style_arc_width(a, 2, 0);
		lv_obj_set_style_arc_rounded(a, true, 0);
		lv_obj_set_style_arc_opa(a, LV_OPA_COVER, 0);
	}
	wifi_dot = lv_obj_create(wifi_box);
	lv_obj_remove_style_all(wifi_dot);
	lv_obj_set_style_bg_opa(wifi_dot, LV_OPA_COVER, 0);
	lv_obj_set_style_radius(wifi_dot, 2, 0);
	lv_obj_set_size(wifi_dot, 3, 3);
	lv_obj_set_pos(wifi_dot, 8, 9);
	wifi_x = lv_label_create(wifi_box);
	lv_label_set_text(wifi_x, "x");
	lv_obj_set_style_text_color(wifi_x, C_WARN, 0);
	lv_obj_set_pos(wifi_x, 11, -4);

	volume_status(bar);
	bat_l = lv_label_create(bar);
	clock_l = lv_label_create(bar);
	lv_label_set_text(clock_l, "");

	update_slow(NULL);
	update_clock(NULL);
	lv_timer_create(update_slow, 5000, NULL);
	lv_timer_create(update_clock, 1000, NULL);
}
