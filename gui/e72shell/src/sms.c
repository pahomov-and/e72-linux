/* SPDX-License-Identifier: MIT */
/* Messages: SMS conversations, reading, replying and writing new messages.
 *
 * The messages are the files of e72-phoned (utils/e72-phoned.c): /var/lib/e72-phone/sms/inbox/<n>.new
 * (unread) and <n>.sms (read), sent/<n>.sms; each one has header lines ("from:"/"to:", "date:"), an empty
 * line and the UTF-8 text; the number at the start of the file name is the time it was stored. Opening
 * a conversation renames its .new files to .sms (e72-phoned then recounts the unread messages for the
 * status bar). Sending goes through e72-phoned's control socket: "send <number>\n<text>", one reply line
 * ("ok <parts>" / "error <reason>"), read without blocking the screen.
 *
 * Screens: the conversation list (newest first, per sender/recipient), one conversation (bubbles, the
 * newest at the bottom), the editor (recipient + text).
 * Typing in the text: input.c (Shift+Space Latin/Ukrainian, holding a key for related characters, Sym
 * for the symbol table). In the
 * recipient field the letter keys give their Fn character (r t y f g h v b n m = 1..0, i = +), as in a
 * number field. */
#include "shell.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define SMS_DIR "/var/lib/e72-phone/sms"
#define SOCK_F "/run/e72-phoned.sock"
#define MAX_MSG 600
#define MAX_THREAD 200
#define SHOW_LAST 40      /* messages shown in a conversation */
#define LIST_ROWS 5
#define ROW_H 40
#define BODY_H (SCR_H - BAR_H - HINT_H)

typedef struct {
	char addr[64];
	char path[300];
	time_t t;
	bool out, unread;
	char * text;
} msg_t;
typedef struct {
	char addr[64];
	int last;      /* index of its newest message */
	int unread, count;
} thread_t;

static msg_t msgs[MAX_MSG];
static int nmsg;
static thread_t threads[MAX_THREAD];
static int nthread;

enum { V_LIST, V_THREAD, V_EDIT };
static int view = V_LIST;
static bool visible;
static int sel, top;               /* list selection and first shown row */
static char cur[64];               /* the open conversation */
static lv_obj_t * box;             /* all views draw into it */
static lv_obj_t * conv;            /* the scrolling conversation */
static lv_obj_t * to_ta, * text_ta;
static bool focus_text;
static int edit_from;              /* the view the editor was opened from */
static time_t inbox_mtime, sent_mtime;
static int send_fd = -1;           /* a send in progress */
static uint32_t send_start;
static char reply[128];
static size_t reply_n;
static char pending_to[64];

static void draw(void);

/* ---------- files ---------- */

static void free_msgs(void) {
	for(int i = 0; i < nmsg; i++) free(msgs[i].text);
	nmsg = 0;
}

static void load_dir(const char * dir, bool out) {
	DIR * d = opendir(dir);
	if(!d) return;
	struct dirent * e;
	while(nmsg < MAX_MSG && (e = readdir(d))) {
		size_t l = strlen(e->d_name);
		bool is_new = l > 4 && !strcmp(e->d_name + l - 4, ".new");
		if(!is_new && !(l > 4 && !strcmp(e->d_name + l - 4, ".sms"))) continue;
		msg_t * m = &msgs[nmsg];
		memset(m, 0, sizeof(*m));
		snprintf(m->path, sizeof(m->path), "%s/%s", dir, e->d_name);
		FILE * f = fopen(m->path, "r");
		if(!f) continue;
		char line[256];
		while(fgets(line, sizeof(line), f) && line[0] != '\n') {
			line[strcspn(line, "\n")] = 0;
			if(!strncmp(line, out ? "to: " : "from: ", out ? 4 : 6))
				snprintf(m->addr, sizeof(m->addr), "%s", line + (out ? 4 : 6));
		}
		char * text = malloc(8192);
		size_t n = text ? fread(text, 1, 8191, f) : 0;
		fclose(f);
		if(!text) continue;
		text[n] = 0;
		m->text = text;
		m->t = (time_t)atoll(e->d_name);
		m->out = out;
		m->unread = is_new;
		nmsg++;
	}
	closedir(d);
}

static int by_time(const void * a, const void * b) {
	const msg_t * x = a, * y = b;
	if(x->t != y->t) return x->t < y->t ? -1 : 1;
	return strcmp(x->path, y->path);
}

/* the same correspondent: numbers by their last 9 digits (+380.. and 0.. forms), names as text */
static bool same_addr(const char * a, const char * b) {
	char da[24], db[24];
	int na = 0, nb = 0;
	bool num_a = true, num_b = true;
	for(const char * p = a; *p; p++) { if(*p >= '0' && *p <= '9') { if(na < 23) da[na++] = *p; } else if(*p != '+' && *p != ' ') num_a = false; }
	for(const char * p = b; *p; p++) { if(*p >= '0' && *p <= '9') { if(nb < 23) db[nb++] = *p; } else if(*p != '+' && *p != ' ') num_b = false; }
	if(num_a && num_b && na >= 7 && nb >= 7) {
		int k = na < 9 || nb < 9 ? (na < nb ? na : nb) : 9;
		return !memcmp(da + na - k, db + nb - k, k);
	}
	return !strcasecmp(a, b);
}

static int by_last(const void * a, const void * b) {
	const thread_t * x = a, * y = b;
	return y->last - x->last;   /* message indices are in time order */
}

static void load(void) {
	free_msgs();
	load_dir(SMS_DIR "/inbox", false);
	load_dir(SMS_DIR "/sent", true);
	qsort(msgs, nmsg, sizeof(msgs[0]), by_time);
	nthread = 0;
	for(int i = 0; i < nmsg; i++) {
		int t = 0;
		while(t < nthread && !same_addr(threads[t].addr, msgs[i].addr)) t++;
		if(t == nthread) {
			if(nthread == MAX_THREAD) continue;
			memset(&threads[t], 0, sizeof(threads[t]));
			snprintf(threads[t].addr, sizeof(threads[t].addr), "%s", msgs[i].addr);
			nthread++;
		}
		threads[t].last = i;
		threads[t].count++;
		if(msgs[i].unread) threads[t].unread++;
		/* prefer the international form of a number as the conversation's name */
		if(msgs[i].addr[0] == '+' && threads[t].addr[0] != '+') snprintf(threads[t].addr, sizeof(threads[t].addr), "%s", msgs[i].addr);
	}
	qsort(threads, nthread, sizeof(threads[0]), by_last);
	struct stat st;
	inbox_mtime = stat(SMS_DIR "/inbox", &st) ? 0 : st.st_mtime;
	sent_mtime = stat(SMS_DIR "/sent", &st) ? 0 : st.st_mtime;
	if(sel >= nthread) sel = nthread ? nthread - 1 : 0;
}

/* opening a conversation: its unread messages become read */
static void mark_read(const char * addr) {
	bool any = false;
	for(int i = 0; i < nmsg; i++) {
		if(!msgs[i].unread || !same_addr(msgs[i].addr, addr)) continue;
		char to[300];
		snprintf(to, sizeof(to), "%s", msgs[i].path);
		size_t l = strlen(to);
		memcpy(to + l - 4, ".sms", 4);
		if(!rename(msgs[i].path, to)) { snprintf(msgs[i].path, sizeof(msgs[i].path), "%s", to); msgs[i].unread = false; any = true; }
	}
	if(any) load();
}

static void delete_thread(const char * addr) {
	for(int i = 0; i < nmsg; i++) if(same_addr(msgs[i].addr, addr)) unlink(msgs[i].path);
	load();
}

/* ---------- text helpers ---------- */

static void when(time_t t, char * out, size_t n) {
	struct tm a, b;
	time_t now = time(NULL);
	localtime_r(&t, &a);
	localtime_r(&now, &b);
	if(a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) strftime(out, n, "%H:%M", &a);
	else if(a.tm_year == b.tm_year) strftime(out, n, "%d.%m %H:%M", &a);
	else strftime(out, n, "%d.%m.%Y", &a);
}

/* one line of preview: newlines become spaces */
static void preview(const char * s, char * out, size_t n) {
	size_t o = 0;
	for(; *s && o + 1 < n; s++) out[o++] = (*s == '\n' || *s == '\r') ? ' ' : *s;
	while(o && ((unsigned char)out[o - 1] & 0xc0) == 0x80 && o + 1 >= n) o--;   /* no cut UTF-8 */
	out[o] = 0;
}

/* SMS length: GSM 7-bit septets (extension chars count 2) or UCS-2 units; as e72-phoned splits */
static const char * const gsm7 =
	"@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ !\"#¤%&'()*+,-./0123456789:;<=>?"
	"¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà";
static int gsm7_len(uint32_t c) {
	if(c == '^' || c == '{' || c == '}' || c == '\\' || c == '[' || c == '~' || c == ']' || c == '|' || c == 0x20ac || c == '\f') return 2;
	char u[5] = {0};
	if(c < 0x80) u[0] = (char)c;
	else if(c < 0x800) { u[0] = (char)(0xc0 | c >> 6); u[1] = (char)(0x80 | (c & 0x3f)); }
	else if(c < 0x10000) { u[0] = (char)(0xe0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 0x3f)); u[2] = (char)(0x80 | (c & 0x3f)); }
	else return -1;
	if(c == 0x1b) return -1;
	return strstr(gsm7, u) ? 1 : -1;
}
static uint32_t next_cp(const char ** sp) {
	const unsigned char * s = (const unsigned char *)*sp;
	uint32_t c = *s++;
	int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if(more) c &= 0x3f >> more;
	while(more-- && (*s & 0xc0) == 0x80) c = c << 6 | (*s++ & 0x3f);
	*sp = (const char *)s;
	return c;
}
/* units used, the part size, the number of parts */
static void sms_count(const char * t, int * used, int * per, int * parts) {
	int g = 0, u = 0;
	bool ucs2 = false;
	for(const char * s = t; *s;) {
		uint32_t c = next_cp(&s);
		int l = gsm7_len(c);
		if(l < 0) ucs2 = true; else g += l;
		u += c >= 0x10000 ? 2 : 1;
	}
	int n = ucs2 ? u : g, single = ucs2 ? 70 : 160, multi = ucs2 ? 67 : 153;
	*used = n;
	*per = n <= single ? single : multi;
	*parts = n <= single ? (n ? 1 : 0) : (n + multi - 1) / multi;
}

/* ---------- list ---------- */

static void draw_list(void) {
	status_set_title(LV_SYMBOL_ENVELOPE " Messages");
	if(!nthread) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_width(l, LV_PCT(100));
		lv_obj_set_style_pad_all(l, 10, 0);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
		lv_label_set_text(l, _("No messages yet. Menu: new message."));
		shell_hint("Menu: options   Esc: back");
		return;
	}
	if(sel < top) top = sel;
	if(sel >= top + LIST_ROWS) top = sel - LIST_ROWS + 1;
	for(int i = top; i < nthread && i < top + LIST_ROWS; i++) {
		thread_t * th = &threads[i];
		msg_t * m = &msgs[th->last];
		lv_obj_t * r = lv_obj_create(box);
		lv_obj_remove_style_all(r);
		lv_obj_set_size(r, LV_PCT(100), ROW_H);
		lv_obj_set_style_radius(r, 4, 0);
		lv_obj_set_style_pad_hor(r, 6, 0);
		lv_obj_set_style_bg_color(r, C_ACCENT, 0);
		lv_obj_set_style_bg_opa(r, i == sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
		lv_obj_set_scrollable(r, false);
		lv_obj_t * name = lv_label_create(r);
		lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
		lv_obj_set_size(name, 220, lv_font_get_line_height(font_14));
		const char * who = phone_name(th->addr);
		if(!who) who = th->addr;
		if(th->unread) lv_label_set_text_fmt(name, LV_SYMBOL_ENVELOPE " %s", who);
		else lv_label_set_text(name, who);
		lv_obj_set_style_text_color(name, th->unread && i != sel ? C_ACCENT : C_TEXT, 0);
		lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 2);
		char w[24];
		when(m->t, w, sizeof(w));
		lv_obj_t * tl = lv_label_create(r);
		lv_obj_set_style_text_font(tl, font_12, 0);
		lv_obj_set_style_text_color(tl, i == sel ? C_TEXT : C_DIM, 0);
		lv_label_set_text(tl, w);
		lv_obj_align(tl, LV_ALIGN_TOP_RIGHT, 0, 3);
		char p[160];
		preview(m->text, p + 0, sizeof(p));
		lv_obj_t * pl = lv_label_create(r);
		lv_obj_set_style_text_font(pl, font_12, 0);
		lv_obj_set_style_text_color(pl, i == sel ? C_TEXT : C_DIM, 0);
		lv_label_set_long_mode(pl, LV_LABEL_LONG_MODE_DOTS);
		lv_obj_set_size(pl, 296, lv_font_get_line_height(font_12));   /* one line, "..." at its end */
		if(m->out) lv_label_set_text_fmt(pl, "%s %s", _("You:"), p);
		else lv_label_set_text(pl, p);
		lv_obj_align(pl, LV_ALIGN_BOTTOM_LEFT, 0, -3);
	}
	shell_hint("Enter: open   Call: reply   Menu: options");
}

static void list_menu_cb(int i);
static void open_editor(const char * to);

static void delete_confirm_cb(int i) {
	if(i != 0) return;
	delete_thread(cur);
	view = V_LIST;
	shell_toast("Conversation deleted");
	draw();
}

static void ask_delete(const char * addr) {
	if(addr != cur) snprintf(cur, sizeof(cur), "%s", addr);
	static const char * m[] = {"&Yes, delete", "&No"};
	menu_open(m, 2, delete_confirm_cb);
}

static void list_menu_cb(int i) {
	if(i == 0) open_editor("");
	else if(i == 1 && nthread) ask_delete(threads[sel].addr);
}

/* a reply needs a number; a name (an operator's or a service's sender) cannot be answered */
static bool can_reply(const char * addr) {
	if(!addr[0]) return false;
	for(const char * p = addr; *p; p++) if(!(*p == '+' || *p == ' ' || (*p >= '0' && *p <= '9'))) return false;
	return true;
}

static void reply_to(const char * addr) {
	if(!can_reply(addr)) { shell_toast("%s: a name, no reply possible", addr); return; }
	open_editor(addr);
}

static void list_key(const kev_t * ev) {
	switch(ev->code) {
	case LV_KEY_UP: if(sel > 0) sel--; break;
	case LV_KEY_DOWN: if(sel + 1 < nthread) sel++; break;
	case K_PGUP: sel = sel > LIST_ROWS ? sel - LIST_ROWS : 0; break;
	case K_PGDN: sel = sel + LIST_ROWS < nthread ? sel + LIST_ROWS : (nthread ? nthread - 1 : 0); break;
	case LV_KEY_HOME: sel = 0; break;
	case LV_KEY_END: sel = nthread ? nthread - 1 : 0; break;
	case LV_KEY_ENTER:
		if(!nthread) { open_editor(""); return; }
		snprintf(cur, sizeof(cur), "%s", threads[sel].addr);
		mark_read(cur);
		view = V_THREAD;
		break;
	case '\t': if(nthread) reply_to(threads[sel].addr); return;
	case K_MENU: {
		static const char * m[] = {"&New message", "&Delete conversation"};
		menu_open(m, nthread ? 2 : 1, list_menu_cb);
		return;
	}
	case LV_KEY_DEL: if(nthread) ask_delete(threads[sel].addr); return;
	case LV_KEY_ESC: case LV_KEY_BACKSPACE: shell_show(APP_HOME); return;
	case 'n': open_editor(""); return;
	default: return;
	}
	draw();
}

/* ---------- conversation ---------- */

static void draw_thread(void) {
	char t[96];
	const char * who = phone_name(cur);
	snprintf(t, sizeof(t), LV_SYMBOL_ENVELOPE " %s", who ? who : cur);
	status_set_title(t);
	conv = lv_obj_create(box);
	lv_obj_remove_style_all(conv);
	lv_obj_set_size(conv, SCR_W - 4, BODY_H - 4);
	lv_obj_set_flex_flow(conv, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(conv, 4, 0);
	lv_obj_set_style_pad_all(conv, 2, 0);
	lv_obj_set_scroll_dir(conv, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(conv, LV_SCROLLBAR_MODE_ACTIVE);
	int idx[SHOW_LAST], n = 0;
	for(int i = nmsg - 1; i >= 0 && n < SHOW_LAST; i--) if(same_addr(msgs[i].addr, cur)) idx[n++] = i;
	for(int k = n - 1; k >= 0; k--) {
		msg_t * m = &msgs[idx[k]];
		lv_obj_t * row = lv_obj_create(conv);
		lv_obj_remove_style_all(row);
		lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, m->out ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
		lv_obj_set_scrollable(row, false);
		lv_obj_t * b = lv_obj_create(row);
		lv_obj_remove_style_all(b);
		lv_obj_set_size(b, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
		lv_obj_set_style_max_width(b, 260, 0);
		lv_obj_set_style_radius(b, 6, 0);
		lv_obj_set_style_pad_all(b, 5, 0);
		lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(b, m->out ? lv_color_hex(0x1d4f8f) : C_BAR, 0);
		lv_obj_set_flex_flow(b, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_scrollable(b, false);
		lv_obj_t * tx = lv_label_create(b);
		lv_label_set_long_mode(tx, LV_LABEL_LONG_WRAP);
		lv_obj_set_style_max_width(tx, 250, 0);
		lv_obj_set_width(tx, LV_SIZE_CONTENT);
		lv_label_set_text(tx, m->text);
		char w[24];
		when(m->t, w, sizeof(w));
		lv_obj_t * wl = lv_label_create(b);
		lv_obj_set_style_text_font(wl, font_12, 0);
		lv_obj_set_style_text_color(wl, C_DIM, 0);
		lv_label_set_text(wl, w);
	}
	lv_obj_update_layout(conv);
	lv_obj_scroll_to_y(conv, LV_COORD_MAX, LV_ANIM_OFF);
	shell_hint(can_reply(cur) ? "Up/Down: scroll   Call: reply   Esc: back" : "Up/Down: scroll   Esc: back");
}

static void thread_menu_cb(int i) {
	if(i == 0) reply_to(cur);
	else if(i == 1) ask_delete(cur);
}

static void thread_key(const kev_t * ev) {
	switch(ev->code) {
	case LV_KEY_UP: lv_obj_scroll_by_bounded(conv, 0, 40, LV_ANIM_OFF); return;
	case LV_KEY_DOWN: lv_obj_scroll_by_bounded(conv, 0, -40, LV_ANIM_OFF); return;
	case K_PGUP: lv_obj_scroll_by_bounded(conv, 0, BODY_H - 30, LV_ANIM_OFF); return;
	case K_PGDN: lv_obj_scroll_by_bounded(conv, 0, -(BODY_H - 30), LV_ANIM_OFF); return;
	case LV_KEY_HOME: lv_obj_scroll_to_y(conv, 0, LV_ANIM_OFF); return;
	case LV_KEY_END: lv_obj_scroll_to_y(conv, LV_COORD_MAX, LV_ANIM_OFF); return;
	case '\t': case LV_KEY_ENTER: reply_to(cur); return;
	case K_MENU: {
		static const char * m[] = {"&Reply", "&Delete conversation"};
		menu_open(m, 2, thread_menu_cb);
		return;
	}
	case LV_KEY_DEL: ask_delete(cur); return;
	case LV_KEY_ESC: case LV_KEY_BACKSPACE: view = V_LIST; draw(); return;
	}
}

/* ---------- editor ---------- */

static char draft_to[64], draft_text[2048];

static void edit_hint(void) {
	int used, per, parts;
	sms_count(lv_textarea_get_text(text_ta), &used, &per, &parts);
	char h[160], n[16] = "";
	if(parts > 1) snprintf(n, sizeof(n), " (%d)", parts);
	snprintf(h, sizeof(h), "%s  %d/%d%s   %s", input_uk() ? "UK" : "EN", used, per, n, _("Call: send   Shift+Space: EN/UK"));
	shell_hint(h);
}

static void focus(bool text) {
	focus_text = text;
	lv_obj_set_style_border_color(to_ta, text ? C_BAR : C_ACCENT, 0);
	lv_obj_set_style_border_color(text_ta, text ? C_ACCENT : C_BAR, 0);
	if(text) { lv_obj_add_state(text_ta, LV_STATE_FOCUSED); lv_obj_remove_state(to_ta, LV_STATE_FOCUSED); }
	else { lv_obj_add_state(to_ta, LV_STATE_FOCUSED); lv_obj_remove_state(text_ta, LV_STATE_FOCUSED); }
	/* the cursor only in the field being typed into */
	lv_obj_set_style_opa(text ? text_ta : to_ta, LV_OPA_COVER, LV_PART_CURSOR);
	lv_obj_set_style_opa(text ? to_ta : text_ta, LV_OPA_TRANSP, LV_PART_CURSOR);
}

static lv_obj_t * field(int h, bool one_line) {
	lv_obj_t * ta = lv_textarea_create(box);
	lv_textarea_set_one_line(ta, one_line);
	lv_obj_set_width(ta, SCR_W - 8);
	lv_obj_set_height(ta, h);
	lv_obj_set_style_bg_color(ta, C_BG, 0);
	lv_obj_set_style_text_color(ta, C_TEXT, 0);
	lv_obj_set_style_border_width(ta, 1, 0);
	lv_obj_set_style_pad_all(ta, 4, 0);
	lv_obj_set_style_radius(ta, 4, 0);
	/* a visible cursor: a steady 2 px bar (no blinking) and the character under it highlighted */
	lv_obj_set_style_border_side(ta, LV_BORDER_SIDE_LEFT, LV_PART_CURSOR);
	lv_obj_set_style_border_width(ta, 2, LV_PART_CURSOR);
	lv_obj_set_style_border_color(ta, C_ACCENT, LV_PART_CURSOR);
	lv_obj_set_style_bg_color(ta, C_ACCENT, LV_PART_CURSOR);
	lv_obj_set_style_bg_opa(ta, LV_OPA_50, LV_PART_CURSOR);
	lv_obj_set_style_anim_duration(ta, 0, LV_PART_CURSOR);
	return ta;
}

static void draw_edit(void) {
	status_set_title(LV_SYMBOL_EDIT " New message");
	lv_obj_t * l = lv_label_create(box);
	lv_obj_set_style_text_font(l, font_12, 0);
	lv_obj_set_style_text_color(l, C_DIM, 0);
	lv_label_set_text(l, _("To (number):"));
	to_ta = field(28, true);
	lv_textarea_set_accepted_chars(to_ta, "+0123456789*#");
	lv_textarea_set_max_length(to_ta, 20);
	lv_textarea_set_text(to_ta, draft_to);
	text_ta = field(BODY_H - 28 - 22, false);
	lv_textarea_set_max_length(text_ta, 1500);
	lv_textarea_set_text(text_ta, draft_text);
	focus(draft_to[0] != 0);
	edit_hint();
}

static void open_editor(const char * to) {
	if(send_fd >= 0) { shell_toast("Sending..."); return; }
	if(strcmp(to, draft_to)) draft_text[0] = 0;   /* a draft belongs to its recipient */
	snprintf(draft_to, sizeof(draft_to), "%s", to);
	edit_from = view;
	view = V_EDIT;
	draw();
}

static void save_draft(void) {
	snprintf(draft_to, sizeof(draft_to), "%s", lv_textarea_get_text(to_ta));
	snprintf(draft_text, sizeof(draft_text), "%s", lv_textarea_get_text(text_ta));
}

static void leave_editor(void) {
	save_draft();
	view = edit_from == V_THREAD ? V_THREAD : V_LIST;
	draw();
}

static void send_now(void) {
	save_draft();
	if(!can_reply(draft_to) || strlen(draft_to) < 3) { shell_toast("Enter the number"); focus(false); return; }
	if(!draft_text[0]) { shell_toast("The text is empty"); return; }
	int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", SOCK_F);
	if(c < 0 || connect(c, (struct sockaddr *)&a, sizeof(a)) < 0) {
		if(c >= 0) close(c);
		shell_toast("SMS service (e72-phoned) is not running");
		return;
	}
	char head[96];
	int h = snprintf(head, sizeof(head), "send %s\n", draft_to);
	if(write(c, head, (size_t)h) != h || write(c, draft_text, strlen(draft_text)) != (ssize_t)strlen(draft_text)) {
		close(c);
		shell_toast("SMS service: %s", strerror(errno));
		return;
	}
	shutdown(c, SHUT_WR);
	fcntl(c, F_SETFL, O_NONBLOCK);
	send_fd = c;
	send_start = lv_tick_get();
	reply_n = 0;
	snprintf(pending_to, sizeof(pending_to), "%s", draft_to);
	shell_toast("Sending...");
	/* back to the conversation with this number; the sent copy shows when e72-phoned stores it */
	snprintf(cur, sizeof(cur), "%s", draft_to);
	draft_text[0] = 0;
	view = V_THREAD;
	draw();
}

static void edit_menu_cb(int i) {
	if(i == 0) send_now();
	else if(i == 1) { input_set_uk(!input_uk()); edit_hint(); }
	else if(i == 2) { lv_textarea_set_text(text_ta, ""); edit_hint(); }
	else if(i == 3) { draft_text[0] = 0; lv_textarea_set_text(text_ta, ""); leave_editor(); }
}

static void text_put(const char * u) { lv_textarea_add_text(text_ta, u); }
static void text_back(void) { lv_textarea_delete_char(text_ta); }
static const input_field_t text_field = {text_put, text_back, false};

static void edit_key(const kev_t * ev) {
	lv_obj_t * ta = focus_text ? text_ta : to_ta;
	/* the text: layout, held keys, the Sym table (input.c); the number field keeps its digits */
	if(focus_text && ev->code != '\t' && ev->code != K_MENU && input_key(ev, &text_field)) { edit_hint(); return; }

	switch(ev->code) {
	case '\t': send_now(); return;
	case K_MENU: {
		static const char * m[] = {"&Send", "Switch &language (EN/UK)", "&Clear text", "&Discard"};
		menu_open(m, 4, edit_menu_cb);
		return;
	}
	case LV_KEY_ESC: leave_editor(); return;
	case LV_KEY_BACKSPACE: lv_textarea_delete_char(ta); break;
	case LV_KEY_DEL: lv_textarea_delete_char_forward(ta); break;
	case LV_KEY_LEFT: lv_textarea_cursor_left(ta); return;
	case LV_KEY_RIGHT: lv_textarea_cursor_right(ta); return;
	case LV_KEY_HOME: lv_textarea_set_cursor_pos(ta, 0); return;
	case LV_KEY_END: lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST); return;
	case LV_KEY_UP: {   /* in the text: a line up; on its first line: to the start, then to the number */
		if(!focus_text) return;
		uint32_t p = lv_textarea_get_cursor_pos(ta);
		if(!p) { focus(false); return; }
		lv_textarea_cursor_up(ta);
		if(lv_textarea_get_cursor_pos(ta) == p) lv_textarea_set_cursor_pos(ta, 0);
		return;
	}
	case LV_KEY_DOWN:
		if(!focus_text) focus(true); else lv_textarea_cursor_down(ta);
		return;
	case LV_KEY_ENTER:
		if(!focus_text) focus(true); else lv_textarea_add_char(ta, '\n');
		break;
	default: {
		char letter = kbd_letter(ev->raw);
		if(!focus_text) {   /* number field: the keys' Fn characters */
			char c = letter ? kbd_fn_char(ev->raw) : (ev->code < 127 ? (char)ev->code : 0);
			if(c && strchr("+0123456789*#", c)) { char s[2] = {c, 0}; lv_textarea_add_text(ta, s); }
			return;
		}
		return;
	}
	}
	edit_hint();
}

/* from the Phone app: a new message to this number */
void sms_compose(const char * to) {
	shell_show(APP_SMS);
	if(!to || !strcmp(to, "-")) to = "";
	open_editor(to);
}

/* ---------- common ---------- */

static void draw(void) {
	input_cancel();
	if(!visible) return;
	lv_obj_clean(box);
	conv = to_ta = text_ta = NULL;
	if(view == V_EDIT) draw_edit();
	else if(view == V_THREAD) draw_thread();
	else draw_list();
}

/* every 500 ms: a send's reply; new or changed message files */
static void watch_cb(lv_timer_t * t) {
	(void)t;
	if(send_fd >= 0) {
		ssize_t k = read(send_fd, reply + reply_n, sizeof(reply) - 1 - reply_n);
		if(k > 0) reply_n += (size_t)k;
		bool done = k == 0 || (k < 0 && errno != EAGAIN) || reply_n == sizeof(reply) - 1;
		if(!done && lv_tick_get() - send_start > 90000) { done = true; reply_n = 0; }
		if(done) {
			close(send_fd);
			send_fd = -1;
			reply[reply_n] = 0;
			reply[strcspn(reply, "\n")] = 0;
			if(!strncmp(reply, "ok", 2)) shell_toast("Message sent to %s", pending_to);
			else shell_toast("Not sent: %s", reply_n > 6 ? reply + 6 : _("no answer from e72-phoned"));
			shell_wake_lights();
		}
	}
	if(!visible || view == V_EDIT) return;
	struct stat a, b;
	time_t im = stat(SMS_DIR "/inbox", &a) ? 0 : a.st_mtime, sm = stat(SMS_DIR "/sent", &b) ? 0 : b.st_mtime;
	if(im == inbox_mtime && sm == sent_mtime) return;
	load();
	if(view == V_THREAD) mark_read(cur);   /* a message into the open conversation is read at once */
	draw();
}

void sms_key(const kev_t * ev) {
	if(ev->code == K_CLOSE) { if(view == V_EDIT) save_draft(); view = V_LIST; shell_show(APP_HOME); return; }
	if(view == V_EDIT) edit_key(ev);
	else if(view == V_THREAD) thread_key(ev);
	else list_key(ev);
}

void sms_show(bool on) {
	if(visible && !on && view == V_EDIT) save_draft();
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) { input_cancel(); lv_obj_clean(box); conv = to_ta = text_ta = NULL; return; }
	load();
	if(view == V_THREAD) mark_read(cur);
	draw();
}

void sms_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, BODY_H);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_set_style_pad_row(box, 1, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_hidden(box, true);
	lv_timer_create(watch_cb, 500, NULL);
}
