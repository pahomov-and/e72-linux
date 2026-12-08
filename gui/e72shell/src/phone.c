/* SPDX-License-Identifier: MIT */
/* Phone: the call screen and the Phone app (dial pad, call log, contacts).
 *
 * Calls go through e72-phoned (utils/e72-phoned.c), which owns the modem's call server:
 *   /run/e72-phoned.call          "idle" or "<state> <id> in|out <since> <number>" (since: talk start)
 *   /run/e72-phoned.audio         "speaker <0|1> mute <0|1> volume <0..9>"
 *   /var/lib/e72-phone/calls.log  one line per finished call: "<start> in|out|missed <seconds> <number>"
 *   /var/lib/e72-phone/missed     missed calls not seen yet (the status bar shows them; opening the log
 *                                 here writes 0)
 *   /run/e72-phoned.sock          control: "dial <n>", "answer", "hangup", "speaker toggle",
 *                                 "mute toggle"; one request per connection, one reply line
 * Contacts: /var/lib/e72-phone/contacts, one per line "<name>\t<number>" (private: numbers).
 *
 * The call screen sits on the top layer over every app while a call rings, dials or talks. Incoming:
 * Call key = answer, End key = reject (busy), the voice key stops the vibration. In a call: End = hang
 * up, Menu = options, s = loudspeaker, m = microphone off, the side keys = volume (volume.c), Esc =
 * hide the screen (the status bar keeps a green handset; the Call key on the home screen or in Phone
 * brings it back).
 * The Phone app: Left/Right switch Dial / Log / Contacts. Dial: the letter keys give their Fn digits (as a
 * number field), Call or Enter dials, Up/Down pick a matching contact. Log: newest first, Call/Enter
 * calls back. Contacts: typing filters by name, Call calls, Enter or Menu for more. */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SOCK_F "/run/e72-phoned.sock"
#define CALL_F "/run/e72-phoned.call"
#define AUDIO_F "/run/e72-phoned.audio"
#define PHONE_DIR "/var/lib/e72-phone"
#define LOG_F PHONE_DIR "/calls.log"
#define MISSED_F PHONE_DIR "/missed"
#define CONTACTS_F PHONE_DIR "/contacts"
#define BODY_H (SCR_H - BAR_H - HINT_H)
#define MAX_CONTACTS 500
#define MAX_LOG 300
#define ROWS 5
#define ROW_H 36

/* ---------- e72-phoned ---------- */

/* one request, the reply line into out ("" when the daemon does not answer) */
static bool phoned(const char * req, char * out, size_t n, int timeout_ms) {
	out[0] = 0;
	int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", SOCK_F);
	if(c < 0 || connect(c, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if(c >= 0) close(c);
		snprintf(out, n, "error e72-phoned is not running");
		return false;
	}
	struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
	setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	size_t l = strlen(req);
	if(write(c, req, l) == (ssize_t)l) {
		shutdown(c, SHUT_WR);
		ssize_t k = read(c, out, n - 1);
		out[k > 0 ? k : 0] = 0;
		out[strcspn(out, "\n")] = 0;
	}
	close(c);
	return !strncmp(out, "ok", 2);
}

static bool call_cmd(const char * req) {
	char r[128];
	bool ok = phoned(req, r, sizeof(r), 5000);
	if(!ok) shell_toast("%s", r[0] ? (!strncmp(r, "error ", 6) ? r + 6 : r) : _("no answer from e72-phoned"));
	return ok;
}

/* ---------- contacts ---------- */

typedef struct { char name[48]; char number[32]; } contact_t;
static contact_t contacts[MAX_CONTACTS];
static int ncontacts;
static time_t contacts_mtime = -1;

/* the same number: the last 9 digits (+380.. and 0.. forms) */
static bool same_number(const char * a, const char * b) {
	char da[24], db[24];
	int na = 0, nb = 0;
	for(const char * p = a; *p; p++) if(*p >= '0' && *p <= '9' && na < 23) da[na++] = *p;
	for(const char * p = b; *p; p++) if(*p >= '0' && *p <= '9' && nb < 23) db[nb++] = *p;
	if(na < 3 || nb < 3) return na == nb && !memcmp(da, db, na);
	int k = na < 9 || nb < 9 ? (na < nb ? na : nb) : 9;
	return !memcmp(da + na - k, db + nb - k, k);
}

static int by_name(const void * a, const void * b) {
	return strcasecmp(((const contact_t *)a)->name, ((const contact_t *)b)->name);
}

static void contacts_load(void) {
	struct stat st;
	time_t m = stat(CONTACTS_F, &st) ? 0 : st.st_mtime;
	if(m == contacts_mtime) return;
	contacts_mtime = m;
	ncontacts = 0;
	FILE * f = fopen(CONTACTS_F, "r");
	char line[128];
	while(f && ncontacts < MAX_CONTACTS && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = 0;
		char * tab = strchr(line, '\t');
		if(!tab || tab == line || !tab[1]) continue;
		*tab = 0;
		snprintf(contacts[ncontacts].name, sizeof(contacts[0].name), "%s", line);
		snprintf(contacts[ncontacts].number, sizeof(contacts[0].number), "%s", tab + 1);
		ncontacts++;
	}
	if(f) fclose(f);
	qsort(contacts, ncontacts, sizeof(contacts[0]), by_name);
}

static void contacts_save(void) {
	mkdir(PHONE_DIR, 0700);
	FILE * f = fopen(CONTACTS_F ".tmp", "w");
	if(!f) { shell_toast("Contacts: %s", strerror(errno)); return; }
	for(int i = 0; i < ncontacts; i++) fprintf(f, "%s\t%s\n", contacts[i].name, contacts[i].number);
	if(fclose(f) == 0) rename(CONTACTS_F ".tmp", CONTACTS_F);
	chmod(CONTACTS_F, 0600);
	contacts_mtime = -1;
	contacts_load();
}

const char * phone_name(const char * number) {
	contacts_load();
	if(!number || !number[0]) return NULL;
	for(int i = 0; i < ncontacts; i++) if(same_number(contacts[i].number, number)) return contacts[i].name;
	return NULL;
}

/* ---------- vibration (rapuyama-e72-vibra: force feedback, FF_RUMBLE) ---------- */

static int vib_fd = -1, vib_id = -1;

static void vib_open(void) {
	if(vib_fd >= 0) return;
	for(int i = 0; i < 16 && vib_fd < 0; i++) {
		char p[64], name[64] = "";
		snprintf(p, sizeof(p), "/sys/class/input/event%d/device/name", i);
		FILE * f = fopen(p, "r");
		if(!f) continue;
		if(!fgets(name, sizeof(name), f)) name[0] = 0;
		fclose(f);
		if(!strstr(name, "vibra")) continue;
		snprintf(p, sizeof(p), "/dev/input/event%d", i);
		vib_fd = open(p, O_RDWR | O_CLOEXEC);
	}
	if(vib_fd < 0) return;
	struct ff_effect e;
	memset(&e, 0, sizeof(e));
	e.type = FF_RUMBLE;
	e.id = -1;
	e.u.rumble.strong_magnitude = 0xc000;
	e.replay.length = 600;
	if(ioctl(vib_fd, EVIOCSFF, &e) < 0) { close(vib_fd); vib_fd = -1; return; }
	vib_id = e.id;
}

static void vib_play(bool on) {
	if(on) vib_open();
	if(vib_fd < 0 || vib_id < 0) return;
	struct input_event ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = EV_FF;
	ev.code = (uint16_t)vib_id;
	ev.value = on;
	if(write(vib_fd, &ev, sizeof(ev)) < 0) {}
}

/* ---------- the call screen ---------- */

enum { P_IDLE, P_IN, P_OUT, P_TALK, P_ENDED };
static int phase = P_IDLE;
static char c_state[16], c_number[48];
static long c_since;
static bool c_in, cs_hidden, vib_quiet, c_talked;
static int a_speaker, a_mute, a_volume = -1;
static uint32_t ended_at, vib_at;
static lv_obj_t * cs, * cs_title, * cs_name, * cs_sub, * cs_time, * cs_flags, * cs_hint;

static int phase_of(const char * st, bool in) {
	static const char * talk[] = {"answered", "active", "holding", "held", "retrieving", "reconnecting", "swapping"};
	if(!st[0] || !strcmp(st, "idle")) return P_IDLE;
	for(unsigned i = 0; i < sizeof(talk) / sizeof(talk[0]); i++) if(!strcmp(st, talk[i])) return P_TALK;
	if(!strcmp(st, "ending") || !strcmp(st, "ended")) return P_ENDED;
	if(in && (!strcmp(st, "incoming") || !strcmp(st, "ringing") || !strcmp(st, "waiting"))) return P_IN;
	return P_OUT;   /* dialing, proceeding, alerting */
}

bool phone_in_call(void) { return phase == P_IN || phase == P_OUT || phase == P_TALK; }
bool phone_call_hidden(void) { return phase == P_TALK && cs_hidden; }

static lv_obj_t * cs_label(const lv_font_t * f, lv_color_t c) {
	lv_obj_t * l = lv_label_create(cs);
	lv_obj_set_style_text_font(l, f, 0);
	lv_obj_set_style_text_color(l, c, 0);
	lv_obj_set_width(l, SCR_W - 20);
	lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
	lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
	return l;
}

static void cs_create(void) {
	cs = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(cs);
	lv_obj_set_size(cs, SCR_W, SCR_H - BAR_H);
	lv_obj_set_pos(cs, 0, BAR_H);
	lv_obj_set_style_bg_color(cs, C_BG, 0);
	lv_obj_set_style_bg_opa(cs, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(cs, false);
	cs_title = cs_label(font_14, C_DIM);
	lv_obj_align(cs_title, LV_ALIGN_TOP_MID, 0, 12);
	cs_name = cs_label(font_24, C_TEXT);
	lv_obj_align(cs_name, LV_ALIGN_TOP_MID, 0, 40);
	cs_sub = cs_label(font_14, C_DIM);
	lv_obj_align(cs_sub, LV_ALIGN_TOP_MID, 0, 74);
	cs_time = cs_label(font_20, C_OK);
	lv_obj_align(cs_time, LV_ALIGN_TOP_MID, 0, 104);
	cs_flags = cs_label(font_12, C_WARN);
	lv_obj_align(cs_flags, LV_ALIGN_TOP_MID, 0, 138);
	cs_hint = cs_label(font_12, C_TEXT);
	lv_label_set_long_mode(cs_hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_bg_color(cs_hint, C_BAR, 0);
	lv_obj_set_style_bg_opa(cs_hint, LV_OPA_COVER, 0);
	lv_obj_set_style_pad_ver(cs_hint, 3, 0);
	lv_obj_set_width(cs_hint, SCR_W);
	lv_obj_align(cs_hint, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_hidden(cs, true);
}

static void cs_draw(void) {
	bool show = phase == P_IN || phase == P_OUT || (phase == P_TALK && !cs_hidden) ||
	            (phase == P_ENDED && lv_tick_get() - ended_at < 2500);
	lv_obj_set_hidden(cs, !show);
	if(!show) return;
	lv_obj_move_foreground(cs);
	const char * name = phone_name(c_number);
	bool known = c_number[0] && strcmp(c_number, "-");
	lv_label_set_text(cs_name, name ? name : known ? c_number : _("Unknown number"));
	lv_label_set_text(cs_sub, name ? c_number : "");
	const char * title = phase == P_IN ? _("Incoming call") : phase == P_OUT ? _("Calling...") :
	                     phase == P_ENDED ? (c_in && !c_talked ? _("Missed call") : _("Call ended")) :
	                     !strcmp(c_state, "held") || !strcmp(c_state, "holding") ? _("On hold") : _("In call");
	lv_label_set_text(cs_title, title);
	lv_obj_set_style_text_color(cs_title, phase == P_IN ? C_OK : C_DIM, 0);
	if(phase == P_TALK && c_since > 0) {
		long s = (long)time(NULL) - c_since;
		if(s < 0) s = 0;
		lv_label_set_text_fmt(cs_time, "%ld:%02ld", s / 60, s % 60);
	} else lv_label_set_text(cs_time, "");
	char fl[96] = "";
	if(phase == P_TALK) {
		snprintf(fl, sizeof(fl), "%s%s%s", a_speaker ? _("Loudspeaker") : "", a_speaker && a_mute ? "   " : "",
		         a_mute ? _("Microphone off") : "");
		if(a_volume >= 0) {
			size_t l = strlen(fl);
			snprintf(fl + l, sizeof(fl) - l, "%s%s %d/9", l ? "   " : "", _("Volume"), a_volume);
		}
	}
	lv_label_set_text(cs_flags, fl);
	const char * hint = phase == P_IN ? _("Call: answer   End: reject   Voice key: silence") :
	                    phase == P_OUT ? _("End: cancel") :
	                    phase == P_TALK ? _("End: hang up   Menu: options   s: speaker   m: mute   Esc: hide") : "";
	lv_label_set_text(cs_hint, hint);
}

static void read_call(void) {
	char line[160] = "";
	FILE * f = fopen(CALL_F, "r");
	if(f) { if(!fgets(line, sizeof(line), f)) line[0] = 0; fclose(f); }
	line[strcspn(line, "\n")] = 0;
	char st[16] = "", dir[8] = "", num[48] = "";
	int id = 0;
	long since = 0;
	int n = sscanf(line, "%15s %d %7s %ld %47s", st, &id, dir, &since, num);
	bool in = n >= 3 && !strcmp(dir, "in");
	int p = n >= 1 ? phase_of(st, in) : P_IDLE;
	if(p == P_IDLE && phase != P_IDLE && phase != P_ENDED) { p = P_ENDED; ended_at = lv_tick_get(); }
	else if(p == P_IDLE && phase == P_ENDED) p = lv_tick_get() - ended_at < 2500 ? P_ENDED : P_IDLE;
	else if(p == P_ENDED && phase != P_ENDED) ended_at = lv_tick_get();
	if(p != P_ENDED && p != P_IDLE) {
		snprintf(c_state, sizeof(c_state), "%s", st);
		if(n >= 5) snprintf(c_number, sizeof(c_number), "%s", num);
		c_since = since;
		c_in = in;
		if(p == P_TALK) c_talked = true;
	}
	if(p == P_IN && phase != P_IN) { cs_hidden = false; vib_quiet = false; vib_at = 0; c_talked = false; shell_wake_lights(); }
	if(p == P_OUT && phase != P_OUT) { cs_hidden = false; c_talked = false; }
	if(p != P_IN && phase == P_IN) vib_play(false);
	if(p == P_IDLE && phase != P_IDLE) { cs_hidden = false; c_number[0] = 0; }
	phase = p;
	a_speaker = a_mute = 0;
	f = fopen(AUDIO_F, "r");
	if(f) { if(fscanf(f, "speaker %d mute %d volume %d", &a_speaker, &a_mute, &a_volume) < 3) a_volume = -1; fclose(f); }
}

static void call_tick(lv_timer_t * t) {
	(void)t;
	read_call();
	if(phase == P_IN && !vib_quiet && lv_tick_get() - vib_at > 1500) {
		vib_play(true);
		vib_at = lv_tick_get();
	}
	cs_draw();
}

static void call_menu_cb(int i) {
	if(i == 0) call_cmd("speaker toggle\n");
	else if(i == 1) call_cmd("mute toggle\n");
	else if(i == 2) { cs_hidden = true; }
	else if(i == 3) call_cmd("hangup\n");
	read_call();
	cs_draw();
}

/* keys while the call screen is up (or the Call key bringing a hidden one back): true = taken */
bool phone_call_key(const kev_t * ev) {
	if(phase == P_TALK && cs_hidden) return false;
	if(!(phase == P_IN || phase == P_OUT || phase == P_TALK)) return false;
	if(menu_active()) return false;
	if(ev->code == K_VOLUP || ev->code == K_VOLDN) return false;   /* the call volume: volume.c */
	switch(phase) {
	case P_IN:
		if(ev->code == '\t' || ev->code == LV_KEY_ENTER) {
			vib_play(false);
			call_cmd("answer\n");
		} else if(ev->code == LV_KEY_DEL || ev->code == K_CLOSE) {
			vib_play(false);
			call_cmd("hangup\n");
		} else if(ev->code == K_VOICE) { vib_quiet = true; vib_play(false); }
		break;
	case P_OUT:
		if(ev->code == LV_KEY_DEL || ev->code == K_CLOSE || ev->code == LV_KEY_ESC) call_cmd("hangup\n");
		break;
	case P_TALK:
		if(ev->code == LV_KEY_DEL || ev->code == K_CLOSE) call_cmd("hangup\n");
		else if(ev->code == 's' || ev->code == 'S') call_cmd("speaker toggle\n");
		else if(ev->code == 'm' || ev->code == 'M' || ev->code == K_VOICE) call_cmd("mute toggle\n");
		else if(ev->code == LV_KEY_ESC) cs_hidden = true;
		else if(ev->code == K_MENU || ev->code == LV_KEY_ENTER) {
			static char m0[64], m1[64];
			snprintf(m0, sizeof(m0), "&%s", a_speaker ? _("Earpiece") : _("Loudspeaker"));
			snprintf(m1, sizeof(m1), "&%s", a_mute ? _("Microphone on") : _("Microphone off"));
			static const char * m[4];
			m[0] = m0; m[1] = m1; m[2] = "&Hide (the call goes on)"; m[3] = "&Hang up";
			menu_open(m, 4, call_menu_cb);
		}
		break;
	}
	read_call();
	cs_draw();
	return true;
}

/* the Call key with a hidden call screen: show it again */
bool phone_call_unhide(void) {
	if(!(phase == P_TALK && cs_hidden)) return false;
	cs_hidden = false;
	cs_draw();
	return true;
}

/* ---------- missed calls ---------- */

int phone_missed(void) {
	FILE * f = fopen(MISSED_F, "r");
	int n = 0;
	if(f) { if(fscanf(f, "%d", &n) != 1) n = 0; fclose(f); }
	return n > 0 ? n : 0;
}

static void missed_seen(void) {
	if(!phone_missed()) return;
	FILE * f = fopen(MISSED_F ".tmp", "w");
	if(!f) return;
	fputs("0\n", f);
	if(fclose(f) == 0) rename(MISSED_F ".tmp", MISSED_F);
}

/* ---------- the Phone app ---------- */

typedef struct { time_t t; char kind; int secs; char number[32]; } entry_t;
static entry_t logv[MAX_LOG];
static int nlog;
static time_t log_mtime = -1;

enum { T_DIAL, T_LOG, T_CONTACTS, T_EDIT };
static int tab = T_DIAL, tab_back = T_CONTACTS;
static bool visible;
static lv_obj_t * box;
static char dial[32];
static int dsel = -1;                 /* dial suggestion, -1 = the typed number */
static int sel[3], top[3];
static char filter[48];
static int match[MAX_CONTACTS], nmatch;
static int edit_idx = -1;             /* the contact being edited, -1 = new */
static lv_obj_t * name_ta, * num_ta;
static bool edit_on_num;
static char edit_name[48], edit_num[32];

static void draw(void);
static void dial_menu_cb(int i);

static void log_load(void) {
	struct stat st;
	time_t m = stat(LOG_F, &st) ? 0 : st.st_mtime;
	if(m == log_mtime) return;
	log_mtime = m;
	static entry_t all[2000];
	int n = 0;
	FILE * f = fopen(LOG_F, "r");
	char line[160];
	while(f && fgets(line, sizeof(line), f)) {
		long long t, s;
		char kind[12], num[32];
		if(sscanf(line, "%lld %11s %lld %31s", &t, kind, &s, num) != 4) continue;
		entry_t * e = &all[n % 2000];
		e->t = (time_t)t;
		e->kind = kind[0];   /* i, o, m */
		e->secs = (int)s;
		snprintf(e->number, sizeof(e->number), "%s", num);
		n++;
	}
	if(f) fclose(f);
	nlog = 0;
	for(int i = n - 1; i >= 0 && i >= n - 2000 && nlog < MAX_LOG; i--) logv[nlog++] = all[i % 2000];
}

static void when(time_t t, char * out, size_t n) {
	struct tm a, b;
	time_t now = time(NULL);
	localtime_r(&t, &a);
	localtime_r(&now, &b);
	if(a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) strftime(out, n, "%H:%M", &a);
	else if(a.tm_year == b.tm_year) strftime(out, n, "%d.%m %H:%M", &a);
	else strftime(out, n, "%d.%m.%Y", &a);
}

static void do_dial(const char * number) {
	if(!number || !number[0] || !strcmp(number, "-")) { shell_toast("No number"); return; }
	if(phone_in_call()) { shell_toast("A call is in progress"); return; }
	char req[64];
	snprintf(req, sizeof(req), "dial %s\n", number);
	if(call_cmd(req)) {
		snprintf(c_number, sizeof(c_number), "%s", number);
		read_call();
		cs_hidden = false;
		cs_draw();
	}
}

static void filter_contacts(void) {
	nmatch = 0;
	for(int i = 0; i < ncontacts; i++)
		if(!filter[0] || strcasestr(contacts[i].name, filter) || strstr(contacts[i].number, filter)) match[nmatch++] = i;
}

/* the contacts whose number holds the typed digits (dial suggestions) */
static int suggest(int * out, int max) {
	int n = 0;
	if(strlen(dial) < 2) return 0;
	for(int i = 0; i < ncontacts && n < max; i++) if(strstr(contacts[i].number, dial)) out[n++] = i;
	return n;
}

static lv_obj_t * row(int i, int s, const char * left, const char * right, const char * sub, lv_color_t lc) {
	lv_obj_t * r = lv_obj_create(box);
	lv_obj_remove_style_all(r);
	lv_obj_set_size(r, LV_PCT(100), ROW_H);
	lv_obj_set_style_radius(r, 4, 0);
	lv_obj_set_style_pad_hor(r, 6, 0);
	lv_obj_set_style_bg_color(r, C_ACCENT, 0);
	lv_obj_set_style_bg_opa(r, i == s ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	lv_obj_set_scrollable(r, false);
	lv_obj_t * a = lv_label_create(r);
	lv_label_set_long_mode(a, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_size(a, 230, lv_font_get_line_height(font_14));
	lv_obj_set_style_text_color(a, i == s ? C_TEXT : lc, 0);
	lv_label_set_text(a, left);
	lv_obj_align(a, LV_ALIGN_TOP_LEFT, 0, 2);
	if(right) {
		lv_obj_t * b = lv_label_create(r);
		lv_obj_set_style_text_font(b, font_12, 0);
		lv_obj_set_style_text_color(b, i == s ? C_TEXT : C_DIM, 0);
		lv_label_set_text(b, right);
		lv_obj_align(b, LV_ALIGN_TOP_RIGHT, 0, 3);
	}
	if(sub) {
		lv_obj_t * c = lv_label_create(r);
		lv_obj_set_style_text_font(c, font_12, 0);
		lv_obj_set_style_text_color(c, i == s ? C_TEXT : C_DIM, 0);
		lv_label_set_long_mode(c, LV_LABEL_LONG_MODE_DOTS);
		lv_obj_set_size(c, 296, lv_font_get_line_height(font_12));
		lv_label_set_text(c, sub);
		lv_obj_align(c, LV_ALIGN_BOTTOM_LEFT, 0, -2);
	}
	return r;
}

static void tabs_bar(void) {
	lv_obj_t * t = lv_label_create(box);
	lv_obj_set_style_text_font(t, font_12, 0);
	lv_obj_set_width(t, LV_PCT(100));
	lv_label_set_recolor(t, true);
	char b[160];
	const char * names[3] = {_("Dial"), _("Log"), _("Contacts")};
	int m = phone_missed();
	char ms[16] = "";
	if(m) snprintf(ms, sizeof(ms), " (%d)", m);
	snprintf(b, sizeof(b), "%s%s%s   %s%s%s%s   %s%s%s",
	         tab == T_DIAL ? "#2a7fff [" : "#7d8790 ", names[0], tab == T_DIAL ? "]#" : "#",
	         tab == T_LOG ? "#2a7fff [" : "#7d8790 ", names[1], ms, tab == T_LOG ? "]#" : "#",
	         tab == T_CONTACTS ? "#2a7fff [" : "#7d8790 ", names[2], tab == T_CONTACTS ? "]#" : "#");
	lv_label_set_text(t, b);
}

static void draw_dial(void) {
	status_set_title(LV_SYMBOL_CALL " Phone");
	tabs_bar();
	lv_obj_t * n = lv_label_create(box);
	lv_obj_set_style_text_font(n, font_24, 0);
	lv_obj_set_width(n, LV_PCT(100));
	lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_ver(n, 8, 0);
	lv_obj_set_style_border_side(n, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_border_width(n, 1, 0);
	lv_obj_set_style_border_color(n, dsel < 0 ? C_ACCENT : C_BAR, 0);
	char d[40];
	snprintf(d, sizeof(d), "%s_", dial);
	lv_label_set_text(n, dial[0] ? d : _("Type a number"));
	if(!dial[0]) lv_obj_set_style_text_color(n, C_DIM, 0);
	int sg[3], ns = suggest(sg, 3);
	if(dsel >= ns) dsel = ns - 1;
	for(int i = 0; i < ns; i++) row(i, dsel, contacts[sg[i]].name, contacts[sg[i]].number, NULL, C_TEXT);
	if(phone_call_hidden()) shell_hint("Call: back to the call   Left/Right: tabs");
	else shell_hint("Call: dial   Up/Down: contact   Left/Right: tabs");
}

static void draw_log(void) {
	status_set_title(LV_SYMBOL_CALL " Call log");
	tabs_bar();
	log_load();
	int s = sel[T_LOG];
	if(!nlog) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_obj_set_style_pad_all(l, 10, 0);
		lv_label_set_text(l, _("No calls yet."));
		shell_hint("Left/Right: Dial, Contacts   Esc: back");
		return;
	}
	if(s >= nlog) s = sel[T_LOG] = nlog - 1;
	if(s < top[T_LOG]) top[T_LOG] = s;
	if(s >= top[T_LOG] + ROWS) top[T_LOG] = s - ROWS + 1;
	for(int i = top[T_LOG]; i < nlog && i < top[T_LOG] + ROWS; i++) {
		entry_t * e = &logv[i];
		const char * nm = phone_name(e->number);
		char left[96], right[24], sub[64];
		const char * arrow = e->kind == 'm' ? LV_SYMBOL_CLOSE : e->kind == 'i' ? LV_SYMBOL_DOWN : LV_SYMBOL_UP;
		snprintf(left, sizeof(left), "%s %s", arrow, nm ? nm : strcmp(e->number, "-") ? e->number : _("Unknown number"));
		when(e->t, right, sizeof(right));
		if(e->kind == 'm') snprintf(sub, sizeof(sub), "%s", _("missed"));
		else snprintf(sub, sizeof(sub), "%s  %d:%02d", e->kind == 'i' ? _("incoming") : _("outgoing"), e->secs / 60, e->secs % 60);
		row(i, s, left, right, sub, e->kind == 'm' ? C_WARN : C_TEXT);
	}
	shell_hint("Call/Enter: call back   Menu: options   Left/Right: tabs");
}

static void draw_contacts(void) {
	status_set_title(LV_SYMBOL_CALL " Contacts");
	tabs_bar();
	filter_contacts();
	int s = sel[T_CONTACTS];
	if(filter[0]) {
		lv_obj_t * f = lv_label_create(box);
		lv_obj_set_style_text_font(f, font_12, 0);
		lv_obj_set_style_text_color(f, C_WARN, 0);
		lv_label_set_text_fmt(f, "%s %s", LV_SYMBOL_EYE_OPEN, filter);
	}
	if(!nmatch) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_obj_set_style_pad_all(l, 10, 0);
		lv_obj_set_width(l, LV_PCT(100));
		lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
		lv_label_set_text(l, filter[0] ? _("Nothing matches.") : _("No contacts yet. Menu: new contact."));
		shell_hint("Menu: new contact   Left/Right: tabs");
		return;
	}
	int rows = filter[0] ? ROWS - 1 : ROWS;
	if(s >= nmatch) s = sel[T_CONTACTS] = nmatch - 1;
	if(s < top[T_CONTACTS]) top[T_CONTACTS] = s;
	if(s >= top[T_CONTACTS] + rows) top[T_CONTACTS] = s - rows + 1;
	for(int i = top[T_CONTACTS]; i < nmatch && i < top[T_CONTACTS] + rows; i++)
		row(i, s, contacts[match[i]].name, NULL, contacts[match[i]].number, C_TEXT);
	shell_hint("Call: call   Enter: options   type: search   Menu: new");
}

static lv_obj_t * field(int h) {
	lv_obj_t * ta = lv_textarea_create(box);
	lv_textarea_set_one_line(ta, true);
	lv_obj_set_width(ta, SCR_W - 8);
	lv_obj_set_height(ta, h);
	lv_obj_set_style_bg_color(ta, C_BG, 0);
	lv_obj_set_style_text_color(ta, C_TEXT, 0);
	lv_obj_set_style_border_width(ta, 1, 0);
	lv_obj_set_style_pad_all(ta, 4, 0);
	lv_obj_set_style_radius(ta, 4, 0);
	lv_obj_set_style_border_side(ta, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
	lv_obj_set_style_border_width(ta, 2, LV_PART_CURSOR);
	lv_obj_set_style_border_color(ta, C_ACCENT, LV_PART_CURSOR);
	lv_obj_set_style_anim_duration(ta, 0, LV_PART_CURSOR);
	return ta;
}

static void edit_focus(bool num) {
	edit_on_num = num;
	lv_obj_set_style_border_color(name_ta, num ? C_BAR : C_ACCENT, 0);
	lv_obj_set_style_border_color(num_ta, num ? C_ACCENT : C_BAR, 0);
	lv_obj_set_style_opa(num ? num_ta : name_ta, LV_OPA_COVER, LV_PART_CURSOR);
	lv_obj_set_style_opa(num ? name_ta : num_ta, LV_OPA_TRANSP, LV_PART_CURSOR);
	char h[128];
	snprintf(h, sizeof(h), "%s   %s", num ? "123" : input_uk() ? "UK" : "EN", _("Up/Down: field   Call: save   Esc: cancel"));
	shell_hint(h);
}

static void draw_edit(void) {
	status_set_title(edit_idx < 0 ? LV_SYMBOL_EDIT " New contact" : LV_SYMBOL_EDIT " Edit contact");
	lv_obj_t * l = lv_label_create(box);
	lv_obj_set_style_text_font(l, font_12, 0);
	lv_obj_set_style_text_color(l, C_DIM, 0);
	lv_label_set_text(l, _("Name:"));
	name_ta = field(28);
	lv_textarea_set_max_length(name_ta, 40);
	lv_textarea_set_text(name_ta, edit_name);
	l = lv_label_create(box);
	lv_obj_set_style_text_font(l, font_12, 0);
	lv_obj_set_style_text_color(l, C_DIM, 0);
	lv_label_set_text(l, _("Number:"));
	num_ta = field(28);
	lv_textarea_set_accepted_chars(num_ta, "+0123456789*#");
	lv_textarea_set_max_length(num_ta, 24);
	lv_textarea_set_text(num_ta, edit_num);
	edit_focus(edit_on_num);
}

static void open_edit(int idx, const char * number) {
	edit_idx = idx;
	snprintf(edit_name, sizeof(edit_name), "%s", idx >= 0 ? contacts[idx].name : "");
	snprintf(edit_num, sizeof(edit_num), "%s", idx >= 0 ? contacts[idx].number : number ? number : "");
	edit_on_num = edit_name[0] && !edit_num[0];
	tab_back = tab == T_EDIT ? tab_back : tab;
	tab = T_EDIT;
	kbd_clear_sticky();   /* the Menu key that may have opened the form leaves Alt pending */
	draw();
}

static void edit_save(void) {
	snprintf(edit_name, sizeof(edit_name), "%s", lv_textarea_get_text(name_ta));
	snprintf(edit_num, sizeof(edit_num), "%s", lv_textarea_get_text(num_ta));
	char * nm = edit_name;
	while(*nm == ' ') nm++;
	if(!nm[0]) { shell_toast("Enter the name"); edit_focus(false); return; }
	if(strlen(edit_num) < 3) { shell_toast("Enter the number"); edit_focus(true); return; }
	for(char * p = nm; *p; p++) if(*p == '\t') *p = ' ';
	if(edit_idx >= 0 && edit_idx < ncontacts) {
		snprintf(contacts[edit_idx].name, sizeof(contacts[0].name), "%s", nm);
		snprintf(contacts[edit_idx].number, sizeof(contacts[0].number), "%s", edit_num);
	} else if(ncontacts < MAX_CONTACTS) {
		snprintf(contacts[ncontacts].name, sizeof(contacts[0].name), "%s", nm);
		snprintf(contacts[ncontacts].number, sizeof(contacts[0].number), "%s", edit_num);
		ncontacts++;
	}
	contacts_save();
	shell_toast("Contact saved");
	tab = tab_back == T_EDIT ? T_CONTACTS : tab_back;
	draw();
}

static void name_put(const char * u) { lv_textarea_add_text(name_ta, u); }
static void name_back(void) { lv_textarea_delete_char(name_ta); }
static const input_field_t name_field = {name_put, name_back, false};

static void edit_key(const kev_t * ev) {
	lv_obj_t * ta = edit_on_num ? num_ta : name_ta;
	if(!edit_on_num && ev->code != '\t' && ev->code != K_MENU && input_key(ev, &name_field)) { edit_focus(false); return; }
	switch(ev->code) {
	case '\t': edit_save(); return;
	case LV_KEY_ESC: tab = tab_back == T_EDIT ? T_CONTACTS : tab_back; draw(); return;
	case LV_KEY_UP: edit_focus(false); return;
	case LV_KEY_DOWN: case LV_KEY_ENTER:
		if(!edit_on_num) edit_focus(true); else edit_save();
		return;
	case LV_KEY_BACKSPACE: lv_textarea_delete_char(ta); return;
	case LV_KEY_DEL: lv_textarea_delete_char_forward(ta); return;
	case LV_KEY_LEFT: lv_textarea_cursor_left(ta); return;
	case LV_KEY_RIGHT: lv_textarea_cursor_right(ta); return;
	default:
		if(edit_on_num) {
			char letter = kbd_letter(ev->raw);
			char c = letter ? kbd_fn_char(ev->raw) : (ev->code < 127 ? (char)ev->code : 0);
			if(c && strchr("+0123456789*#", c)) { char s[2] = {c, 0}; lv_textarea_add_text(ta, s); }
		}
		return;
	}
}

static const char * cur_number(void) {
	if(tab == T_LOG && nlog) return logv[sel[T_LOG]].number;
	if(tab == T_CONTACTS && nmatch) return contacts[match[sel[T_CONTACTS]]].number;
	return NULL;
}

static void delete_contact(int ci) {
	if(ci < 0 || ci >= ncontacts) return;
	memmove(&contacts[ci], &contacts[ci + 1], (size_t)(ncontacts - ci - 1) * sizeof(contacts[0]));
	ncontacts--;
	contacts_save();
	shell_toast("Contact deleted");
}

static void clear_log(void) {
	if(truncate(LOG_F, 0) && errno != ENOENT) shell_toast("Call log: %s", strerror(errno));
	log_mtime = -1;
}

static int menu_kind;   /* which menu is open: 1 log, 2 contact, 3 confirm delete contact, 4 confirm clear log, 5 edit */

static void menu_cb(int i) {
	const char * num = cur_number();
	switch(menu_kind) {
	case 1:   /* log */
		if(i == 0) do_dial(num);
		else if(i == 1) sms_compose(num);
		else if(i == 2) open_edit(-1, num);
		else if(i == 3) { static const char * m[] = {"&Yes, clear the log", "&No"}; menu_kind = 4; menu_open(m, 2, menu_cb); return; }
		break;
	case 2:   /* contact */
		if(i == 0) do_dial(num);
		else if(i == 1) sms_compose(num);
		else if(i == 2) open_edit(match[sel[T_CONTACTS]], NULL);
		else if(i == 3) { static const char * m[] = {"&Yes, delete", "&No"}; menu_kind = 3; menu_open(m, 2, menu_cb); return; }
		else if(i == 4) open_edit(-1, NULL);
		break;
	case 3: if(i == 0 && nmatch) delete_contact(match[sel[T_CONTACTS]]); break;
	case 4: if(i == 0) clear_log(); break;
	case 5:
		if(i == 0) { edit_save(); return; }
		if(i == 1) { input_set_uk(!input_uk()); edit_focus(edit_on_num); return; }
		if(i == 2) { tab = tab_back == T_EDIT ? T_CONTACTS : tab_back; }
		break;
	}
	if(visible) draw();
}

static void list_move(int t, int n, int d) {
	int s = sel[t] + d;
	if(s < 0) s = 0;
	if(s > n - 1) s = n - 1;
	if(s < 0) s = 0;
	sel[t] = s;
}

static void switch_tab(int d) {
	tab = (tab + 3 + d) % 3;
	if(tab == T_LOG) missed_seen();
	draw();
}

void phone_key(const kev_t * ev) {
	if(ev->code == K_CLOSE) { if(tab == T_EDIT) tab = tab_back; shell_show(APP_HOME); return; }
	if(tab == T_EDIT) {
		if(ev->code == K_MENU) {
			static const char * m[] = {"&Save", "Switch &language (EN/UK)", "&Cancel"};
			menu_kind = 5;
			menu_open(m, 3, menu_cb);
			return;
		}
		edit_key(ev);
		return;
	}
	if(ev->code == '\t' && phone_call_unhide()) return;
	if(ev->code == LV_KEY_LEFT) { switch_tab(-1); return; }
	if(ev->code == LV_KEY_RIGHT) { switch_tab(1); return; }
	if(tab == T_DIAL) {
		int sg[3], ns = suggest(sg, 3);
		switch(ev->code) {
		case '\t': case LV_KEY_ENTER: do_dial(dsel >= 0 && dsel < ns ? contacts[sg[dsel]].number : dial); return;
		case LV_KEY_DOWN: if(dsel + 1 < ns) dsel++; break;
		case LV_KEY_UP: if(dsel >= 0) dsel--; break;
		case LV_KEY_BACKSPACE: case LV_KEY_DEL: { size_t l = strlen(dial); if(l) dial[l - 1] = 0; else if(ev->code == LV_KEY_BACKSPACE) { shell_show(APP_HOME); return; } dsel = -1; break; }
		case LV_KEY_ESC: if(dial[0]) { dial[0] = 0; dsel = -1; break; } shell_show(APP_HOME); return;
		case K_MENU: {
			static const char * m[] = {"Save as a &contact", "&Send a message"};
			if(!dial[0]) return;
			menu_open(m, 2, dial_menu_cb);
			return;
		}
		default: {
			char letter = kbd_letter(ev->raw);
			char c = letter ? kbd_fn_char(ev->raw) : (ev->code < 127 ? (char)ev->code : 0);
			if(c && strchr("+0123456789*#", c) && strlen(dial) + 1 < sizeof(dial)) {
				size_t l = strlen(dial);
				dial[l] = c;
				dial[l + 1] = 0;
				dsel = -1;
			} else return;
		}
		}
		draw();
		return;
	}
	int n = tab == T_LOG ? nlog : nmatch;
	switch(ev->code) {
	case LV_KEY_UP: list_move(tab, n, -1); break;
	case LV_KEY_DOWN: list_move(tab, n, 1); break;
	case K_PGUP: list_move(tab, n, -ROWS); break;
	case K_PGDN: list_move(tab, n, ROWS); break;
	case '\t': do_dial(cur_number()); return;
	case LV_KEY_ENTER:
		if(tab == T_LOG) { do_dial(cur_number()); return; }
		__attribute__((fallthrough));   /* a contact: its options */
	case K_MENU:
		if(tab == T_LOG) {
			static const char * m[] = {"&Call", "Send a &message", "Save as a &contact", "Clear the &log"};
			if(!nlog) return;
			menu_kind = 1;
			menu_open(m, 4, menu_cb);
		} else {
			static const char * m[] = {"&Call", "Send a &message", "&Edit", "&Delete", "&New contact"};
			menu_kind = 2;
			if(!nmatch) { open_edit(-1, NULL); return; }
			menu_open(m, 5, menu_cb);
		}
		return;
	case LV_KEY_DEL:
		if(tab == T_CONTACTS && nmatch) { static const char * m[] = {"&Yes, delete", "&No"}; menu_kind = 3; menu_open(m, 2, menu_cb); }
		return;
	case LV_KEY_ESC:
		if(tab == T_CONTACTS && filter[0]) { filter[0] = 0; sel[T_CONTACTS] = 0; break; }
		shell_show(APP_HOME);
		return;
	case LV_KEY_BACKSPACE:
		if(tab == T_CONTACTS && filter[0]) {
			size_t l = strlen(filter);
			while(l && ((unsigned char)filter[l - 1] & 0xc0) == 0x80) l--;   /* a whole UTF-8 character */
			if(l) l--;
			filter[l] = 0;
			sel[T_CONTACTS] = 0;
			break;
		}
		shell_show(APP_HOME);
		return;
	default:
		if(tab == T_CONTACTS && ev->code >= ' ' && ev->code < 0xE000 && !(ev->mods & (MOD_CTRL | MOD_ALT))) {
			char u[5] = {0};
			uint32_t c = ev->code;
			if(c < 0x80) u[0] = (char)c;
			else if(c < 0x800) { u[0] = (char)(0xc0 | c >> 6); u[1] = (char)(0x80 | (c & 0x3f)); }
			else { u[0] = (char)(0xe0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 0x3f)); u[2] = (char)(0x80 | (c & 0x3f)); }
			if(strlen(filter) + strlen(u) < sizeof(filter)) strcat(filter, u);
			sel[T_CONTACTS] = top[T_CONTACTS] = 0;
			break;
		}
		return;
	}
	draw();
}

/* the dial pad's menu: no callback list of its own, handled here */
static void dial_menu_cb(int i) {
	if(i == 0) open_edit(-1, dial);
	else if(i == 1) sms_compose(dial);
}

static void draw(void) {
	input_cancel();
	if(!visible) return;
	lv_obj_clean(box);
	name_ta = num_ta = NULL;
	contacts_load();
	if(tab == T_EDIT) draw_edit();
	else if(tab == T_LOG) draw_log();
	else if(tab == T_CONTACTS) draw_contacts();
	else draw_dial();
}

/* every second while the app is up: a new call log line, changed contacts */
static void app_tick(lv_timer_t * t) {
	(void)t;
	if(!visible || tab == T_EDIT || menu_active()) return;
	static time_t seen_lm, seen_cm, seen_missed;
	struct stat st;
	time_t lm = stat(LOG_F, &st) ? 0 : st.st_mtime, cm = stat(CONTACTS_F, &st) ? 0 : st.st_mtime;
	time_t mm = stat(MISSED_F, &st) ? 0 : st.st_mtime;
	if(lm == seen_lm && cm == seen_cm && mm == seen_missed) return;
	seen_lm = lm; seen_cm = cm; seen_missed = mm;
	log_mtime = -1;
	draw();
}

void phone_show(bool on) {
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) { input_cancel(); lv_obj_clean(box); name_ta = num_ta = NULL; return; }
	if(tab == T_EDIT) tab = tab_back == T_EDIT ? T_CONTACTS : tab_back;
	if(phone_missed()) tab = T_LOG;   /* missed calls: straight to the log */
	/* missed calls count as seen only when the user opens the log, not on a redraw behind the call screen */
	if(tab == T_LOG) missed_seen();
	log_mtime = -1;
	draw();
}

/* the Phone app on a given tab, for the status bar's missed-calls and Messages' "call" */
void phone_open_log(void) { tab = T_LOG; shell_show(APP_PHONE); }
void phone_dial(const char * number) { do_dial(number); }

void phone_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, BODY_H);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_set_style_pad_row(box, 1, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_hidden(box, true);
	cs_create();
	lv_timer_create(call_tick, 250, NULL);
	lv_timer_create(app_tick, 1000, NULL);
}
