/* SPDX-License-Identifier: MIT */
/* Pop-up menu above the bottom edge: arrows + Enter, Esc / menu key closes.
 * Letters jump to the item whose hotkey (the char after '&' in the text) matches. */
#include "shell.h"
#include <stdio.h>
#include <string.h>

static lv_obj_t * box;
static char items[MENU_MAX][96];
static char keys[MENU_MAX];
static int n, sel;
static menu_cb_t cb;

static void draw(void) {
	lv_obj_clean(box);
	for(int i = 0; i < n; i++) {
		lv_obj_t * l = lv_label_create(box);
		lv_obj_set_width(l, LV_PCT(100));
		lv_obj_set_style_pad_all(l, 3, 0);
		lv_obj_set_style_radius(l, 4, 0);
		lv_label_set_text(l, items[i]);
		if(keys[i]) {
			lv_obj_t * k = lv_label_create(l);
			lv_obj_set_style_text_color(k, i == sel ? C_TEXT : C_DIM, 0);
			lv_label_set_text_fmt(k, "%c", keys[i] - 0x20);
			lv_obj_align(k, LV_ALIGN_RIGHT_MID, 0, 0);
		}
		lv_obj_set_style_bg_color(l, C_ACCENT, 0);
		lv_obj_set_style_bg_opa(l, i == sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	}
}

void menu_open(const char * const * text, int count, menu_cb_t on_select) {
	kbd_clear_sticky();
	if(box) lv_obj_delete(box);
	n = count > MENU_MAX ? MENU_MAX : count;
	for(int i = 0; i < n; i++) {
		const char * a = strchr(text[i], '&');
		keys[i] = a && a[1] ? (char)(a[1] | 0x20) : 0;
		/* drop the '&' marker, then translate: the hotkey stays the English letter (the keyboard is
		 * Latin), shown on the right */
		char plain[64], b[96], * o = plain;
		for(const char * p = text[i]; *p && o < plain + sizeof(plain) - 1; p++) if(*p != '&') *o++ = *p;
		*o = 0;
		snprintf(items[i], sizeof(items[i]), "%s", tr_label(plain, b, sizeof(b)));
	}
	cb = on_select;
	sel = 0;
	box = lv_obj_create(lv_layer_top());
	lv_obj_set_size(box, 210, LV_SIZE_CONTENT);
	lv_obj_align(box, LV_ALIGN_BOTTOM_LEFT, 2, -2);
	lv_obj_set_style_bg_color(box, C_BAR, 0);
	lv_obj_set_style_border_color(box, C_ACCENT, 0);
	lv_obj_set_style_border_width(box, 1, 0);
	lv_obj_set_style_text_color(box, C_TEXT, 0);
	lv_obj_set_style_text_font(box, font_14, 0);
	lv_obj_set_style_pad_all(box, 3, 0);
	lv_obj_set_style_pad_row(box, 1, 0);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	draw();
}

bool menu_active(void) { return box != NULL; }

void menu_close(void) {
	if(box) lv_obj_delete(box);
	box = NULL;
}

void menu_key(const kev_t * ev) {
	int pick = -1;
	switch(ev->code) {
	case LV_KEY_UP: sel = (sel + n - 1) % n; draw(); return;
	case LV_KEY_DOWN: sel = (sel + 1) % n; draw(); return;
	case LV_KEY_ESC: case K_MENU: case LV_KEY_BACKSPACE: menu_close(); return;
	case LV_KEY_ENTER: pick = sel; break;
	default:
		for(int i = 0; i < n; i++) if(keys[i] && keys[i] == (char)(ev->code | 0x20)) pick = i;
	}
	if(pick < 0) return;
	menu_cb_t c = cb;
	menu_close();
	c(pick);
}
