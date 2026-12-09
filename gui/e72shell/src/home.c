/* SPDX-License-Identifier: MIT */
/* Home screen: shortcuts as a 4x3 grid, a small list or a large list (Tab
 * switches, remembered in ~/.config/e72shell/view). Typing letters filters by
 * name; arrows move; Enter runs; the menu key opens the menu. */
#include "shell.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum { V_GRID, V_LIST, V_LARGE, V_N };
static const char * vname[V_N] = {"grid", "list", "large"};

static app_t * apps;
static int napps;
static int shown[128], nshown, sel, view;
static char filter[32];
/* folders: apps with Categories=Game etc. live in one ("Games"); the top level
 * shows a folder entry for each. shown[k] < 0 = folder -(k+1) */
static app_t fapps[8];
static int nf;
static char infolder[16];
static const app_t * ent(int k) { return shown[k] >= 0 ? &apps[shown[k]] : &fapps[-shown[k] - 1]; }
static void open_entry(int k);
static lv_obj_t * box, * hint;
static lv_obj_t * items[128];

static void conf_path(char * p, size_t n, const char * f) {
	const char * h = getenv("HOME");
	snprintf(p, n, "%s/.config/e72shell/%s", h ? h : "/root", f);
}

static void view_load(void) {
	char p[256], b[16] = "";
	conf_path(p, sizeof(p), "view");
	FILE * f = fopen(p, "r");
	if(f) { if(fgets(b, sizeof(b), f)) b[strcspn(b, "\n")] = 0; fclose(f); }
	for(int i = 0; i < V_N; i++) if(!strcmp(b, vname[i])) view = i;
}

static void view_save(void) {
	char p[256];
	const char * h = getenv("HOME");
	snprintf(p, sizeof(p), "%s/.config", h ? h : "/root"); mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/.config/e72shell", h ? h : "/root"); mkdir(p, 0755);
	conf_path(p, sizeof(p), "view");
	FILE * f = fopen(p, "w");
	if(f) { fprintf(f, "%s\n", vname[view]); fclose(f); }
}

static void set_hint(void) {
	if(filter[0]) lv_label_set_text_fmt(hint, LV_SYMBOL_EYE_OPEN " %s_   (%d)   %s", filter, nshown, _("Esc: clear"));
	else if(infolder[0]) lv_label_set_text(hint, _("Esc: back   Call: view   Enter: run"));
	else lv_label_set_text(hint, _("Menu: options   Call: view   Enter: run"));
	if(lv_obj_is_hidden(box)) return;
	if(infolder[0]) status_set_title(infolder[0] == 'G' ? LV_SYMBOL_PLAY " Games" : infolder);
	else status_set_title(LV_SYMBOL_HOME " Home");
}

static bool match(const app_t * a) {
	if(!filter[0]) return !strcmp(a->folder, infolder);   /* this level only */
	/* every word start or substring, case-insensitive */
	return strcasestr(a->name, filter) || strcasestr(a->id, filter);
}

static void style_sel(lv_obj_t * o, bool on) {
	lv_obj_set_style_bg_color(o, on ? C_ACCENT : C_BG, 0);
	lv_obj_set_style_bg_opa(o, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
}

static void select_item(int i) {
	if(nshown == 0) return;
	if(i < 0) i = 0;
	if(i >= nshown) i = nshown - 1;
	style_sel(items[sel], false);
	sel = i;
	style_sel(items[sel], true);
	lv_obj_scroll_to_view(items[sel], LV_ANIM_OFF);
}

static lv_obj_t * mk(lv_obj_t * parent) {
	lv_obj_t * o = lv_obj_create(parent);
	lv_obj_remove_style_all(o);
	lv_obj_set_style_radius(o, 6, 0);
	lv_obj_set_scrollable(o, false);
	return o;
}

static void item_clicked(lv_event_t * e) {   /* the trackpad pointer */
	int k = (int)(intptr_t)lv_event_get_user_data(e);
	if(k < 0 || k >= nshown) return;
	select_item(k);
	open_entry(k);
}

/* shown names go through the catalog: shortcut names (Name=, English) and folder names ("Games",
 * the folder key) are translated for display only; a Name[uk]= name is not in the catalog and stays */
static const char * label_of(const app_t * a) { return tr(a->name); }

static void rebuild(void) {
	lv_obj_clean(box);
	nshown = 0;
	if(!filter[0] && !infolder[0]) for(int i = 0; i < nf; i++) shown[nshown++] = -(i + 1);
	for(int i = 0; i < napps && nshown < 128; i++) if(match(&apps[i])) shown[nshown++] = i;
	if(sel >= nshown) sel = nshown ? nshown - 1 : 0;

	lv_obj_set_flex_flow(box, view == V_GRID ? LV_FLEX_FLOW_ROW_WRAP : LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_all(box, view == V_GRID ? 2 : 3, 0);
	lv_obj_set_style_pad_gap(box, view == V_GRID ? 0 : 1, 0);
	for(int k = 0; k < nshown; k++) {
		const app_t * a = ent(k);
		lv_obj_t * o = items[k] = mk(box);
		lv_obj_add_event_cb(o, item_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)k);
		if(view == V_GRID) {
			lv_obj_set_size(o, 79, 68);
			lv_obj_set_flex_flow(o, LV_FLEX_FLOW_COLUMN);
			lv_obj_set_flex_align(o, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
			lv_obj_set_style_pad_row(o, 4, 0);
			lv_obj_t * ic = lv_label_create(o);
			lv_obj_set_style_text_font(ic, font_24, 0);
			lv_label_set_text(ic, apps_symbol(a->icon));
			lv_obj_t * l = lv_label_create(o);
			lv_obj_set_style_text_font(l, font_12, 0);
			lv_obj_set_width(l, 75);
			lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
			lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
			lv_label_set_text(l, label_of(a));
		} else {
			bool big = view == V_LARGE;
			lv_obj_set_size(o, LV_PCT(100), big ? 40 : 20);
			lv_obj_set_style_pad_hor(o, 6, 0);
			lv_obj_t * ic = lv_label_create(o);
			lv_obj_set_style_text_font(ic, big ? font_20 : font_14, 0);
			lv_label_set_text(ic, apps_symbol(a->icon));
			lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);
			lv_obj_t * l = lv_label_create(o);
			lv_obj_set_style_text_font(l, big ? font_20 : font_14, 0);
			lv_label_set_text(l, label_of(a));
			lv_obj_align(l, big ? LV_ALIGN_TOP_LEFT : LV_ALIGN_LEFT_MID, big ? 34 : 24, big ? 2 : 0);
			if(big) {
				lv_obj_t * d = lv_label_create(o);
				lv_obj_set_style_text_font(d, font_12, 0);
				lv_obj_set_style_text_color(d, C_DIM, 0);
				lv_obj_set_width(d, 260);
				lv_label_set_long_mode(d, LV_LABEL_LONG_MODE_DOTS);
				lv_label_set_text(d, !strcmp(a->builtin, "folder") ? _("folder") : a->builtin[0] ? _("built-in") : a->exec);
				lv_obj_align(d, LV_ALIGN_BOTTOM_LEFT, 34, -2);
			}
		}
	}
	if(!nshown) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_text(l, filter[0] ? _("nothing matches") : _("no shortcuts in /usr/share/e72/apps"));
	} else {
		int s = sel; sel = 0;
		select_item(s);
	}
	set_hint();
}

static void open_entry(int k) {
	const app_t * a = ent(k);
	if(!strcmp(a->builtin, "folder")) {   /* into the folder */
		snprintf(infolder, sizeof(infolder), "%s", a->name);
		filter[0] = 0; sel = 0;
		rebuild();
		return;
	}
	app_t c = *a;
	if(filter[0]) { filter[0] = 0; sel = 0; rebuild(); }   /* home is clean when we come back */
	shell_launch(&c);
}

static void leave_folder(void) {
	char was[16];
	snprintf(was, sizeof(was), "%s", infolder);
	infolder[0] = 0; filter[0] = 0;
	sel = 0;
	for(int i = 0; i < nf; i++) if(!strcmp(fapps[i].name, was)) sel = i;   /* back on the folder */
	rebuild();
}

void home_reload(void) {
	napps = apps_load(&apps);
	nf = 0;
	for(int i = 0; i < napps; i++) {
		if(!apps[i].folder[0]) continue;
		int j;
		for(j = 0; j < nf && strcmp(fapps[j].name, apps[i].folder); j++) {}
		if(j < nf || nf >= 8) continue;
		app_t * f = &fapps[nf++];
		memset(f, 0, sizeof(*f));
		snprintf(f->id, sizeof(f->id), "folder-%s", apps[i].folder);
		snprintf(f->name, sizeof(f->name), "%s", apps[i].folder);
		snprintf(f->builtin, sizeof(f->builtin), "folder");
		snprintf(f->icon, sizeof(f->icon), "%s", !strcmp(apps[i].folder, "Games") ? "play" : "folder");
		f->trackpad = f->font = -1;
	}
	rebuild();
}

void home_create(lv_obj_t * parent) {
	view_load();
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_pos(box, 0, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_ACTIVE);

	hint = lv_label_create(lv_layer_top());
	lv_obj_set_size(hint, SCR_W, HINT_H);
	lv_obj_set_pos(hint, 0, SCR_H - HINT_H);
	lv_obj_set_style_bg_color(hint, C_BAR, 0);
	lv_obj_set_style_bg_opa(hint, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(hint, C_DIM, 0);
	lv_obj_set_style_text_font(hint, font_12, 0);
	lv_obj_set_style_pad_left(hint, 4, 0);
	lv_obj_set_style_pad_top(hint, 1, 0);
	home_reload();
}

/* ---- menu (menu key) ---- */
/* reboot and come back: LinuxE72 runs at Symbian's start (startup list) and boots Linux again when
 * E:\linux\autoboot-once is there (it deletes the file first, so a Linux that fails stays in Symbian).
 * About 2 minutes; also brings back a modem whose DSP has stopped */
#define AUTOBOOT_ONCE "/card/linux/autoboot-once"
void shell_restart_into_linux(void) {
	FILE * f = fopen(AUTOBOOT_ONCE, "w");
	if(!f || fprintf(f, "40\n") < 0 || fclose(f)) {
		shell_toast("%s: %s", AUTOBOOT_ONCE, strerror(errno));
		return;
	}
	shell_toast("%s", _("restarting, back in Linux in about 2 minutes..."));
	lv_refr_now(NULL);
	sync();
	if(system("reboot")) {}
}

/* reboot and stay in Symbian (e.g. for a RAM dump there): with E:\linux\autoboot the loader would boot
 * Linux again, E:\linux\symbian-once makes it stay in Symbian for this one boot (it deletes the file) */
#define SYMBIAN_ONCE "/card/linux/symbian-once"
static void reboot_into_symbian(void) {
	FILE * f = fopen(SYMBIAN_ONCE, "w");
	if(!f || fclose(f)) {
		shell_toast("%s: %s", SYMBIAN_ONCE, strerror(errno));
		return;
	}
	shell_toast("rebooting...");
	lv_refr_now(NULL);
	sync();
	if(system("reboot")) {}
}

static void on_menu(int i);
static void open_menu(void) {
	static char v[48];
	snprintf(v, sizeof(v), LV_SYMBOL_LIST "  &View: %s", vname[view]);
	const char * m[] = {v, LV_SYMBOL_KEYBOARD "  &Terminal", LV_SYMBOL_REFRESH "  &Reload shortcuts",
	                    LV_SYMBOL_CLOSE "  E&xit to console", LV_SYMBOL_LOOP "  Restart into &Linux",
	                    LV_SYMBOL_POWER "  Re&boot (Symbian)"};
	menu_open(m, 6, on_menu);
}
static void on_menu(int i) {
	switch(i) {
	case 0: view = (view + 1) % V_N; view_save(); rebuild(); open_menu(); break;
	case 1: term_open(); break;
	case 2: home_reload(); shell_toast("%d shortcuts", napps); break;
	case 3: shell_quit(); break;
	case 4: shell_restart_into_linux(); break;
	case 5: reboot_into_symbian(); break;
	}
}

void home_show(bool on) {
	lv_obj_set_hidden(box, !on);
	if(on) { lv_obj_set_hidden(hint, false); set_hint(); }
}

void shell_hint(const char * t) {
	lv_obj_set_hidden(hint, t == NULL);
	char b[160];
	if(t) lv_label_set_text(hint, tr_label(t, b, sizeof(b)));
}

void home_key(const kev_t * ev) {
	int cols = view == V_GRID ? 4 : 1, page = view == V_GRID ? 12 : view == V_LARGE ? 5 : 10;
	switch(ev->code) {
	case K_MENU: open_menu(); return;
	case '\t': view = (view + 1) % V_N; view_save(); rebuild(); return;
	case LV_KEY_RIGHT: if(cols > 1) select_item(sel + 1); return;
	case LV_KEY_LEFT: if(cols > 1) select_item(sel - 1); return;
	case LV_KEY_DOWN: select_item(sel + cols); return;
	case LV_KEY_UP: select_item(sel - cols); return;
	case K_PGDN: select_item(sel + page); return;
	case K_PGUP: select_item(sel - page); return;
	case LV_KEY_HOME: select_item(0); return;
	case LV_KEY_END: select_item(nshown - 1); return;
	case LV_KEY_ENTER: if(nshown) open_entry(sel); return;
	case LV_KEY_ESC: if(filter[0]) { filter[0] = 0; sel = 0; rebuild(); } else if(infolder[0]) leave_folder(); return;
	case LV_KEY_BACKSPACE:
		if(filter[0]) { filter[strlen(filter) - 1] = 0; sel = 0; rebuild(); }
		else if(infolder[0]) leave_folder();
		return;
	}
	if(ev->code >= ' ' && ev->code < 127 && !(ev->mods & (MOD_CTRL | MOD_ALT))) {
		size_t n = strlen(filter);
		if(ev->code == ' ' && !n) return;
		if(n + 1 < sizeof(filter)) { filter[n] = (char)ev->code; filter[n + 1] = 0; sel = 0; rebuild(); }
	}
}
