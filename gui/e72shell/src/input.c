/* SPDX-License-Identifier: MIT */
/* Text input for every text field of the shell (the SMS editor, the terminal, the Wi-Fi password, the
 * APN): the keyboard layout, holding a key for related characters, the symbol table.
 *
 * Layout: Shift+Space switches Latin <-> Ukrainian as printed on the E72's keys (q-p: й ц у к е н г ш
 * щ з, a-l: ф і в а п р о л д, z-m: я ч с м и т ь, , . ; ': ж є ю х, the key without a Latin letter: б).
 * The status bar shows "UK" while it is on. Latin-only fields (a password, an APN) stay Latin.
 * Holding a key (HOLD_MS; the keypad repeats a held key after 250 ms, then every 34 ms): a strip of
 * related characters pops up (other Cyrillic languages, accented Latin letters, punctuation), the first
 * one already chosen: Left/Right another, Enter or the next key keeps it (that key then works as
 * usual), Esc puts back the letter typed on the press.
 * Sym: a table of symbols (quotes, brackets, punctuation, signs); arrows move, Enter types the symbol,
 * Sym or Esc closes it.
 * A field gives two callbacks: put (UTF-8 at the cursor) and back (delete the character before it). */
#include "shell.h"
#include <stdio.h>
#include <string.h>

#define HOLD_MS 450
#define POP_MAX 12

static bool uk;

bool input_uk(void) { return uk; }
void input_set_uk(bool on) { uk = on; status_layout(on); }

/* ---------- characters ---------- */

static void utf8(uint32_t c, char out[5]) {
	memset(out, 0, 5);
	if(c < 0x80) out[0] = (char)c;
	else if(c < 0x800) { out[0] = (char)(0xc0 | c >> 6); out[1] = (char)(0x80 | (c & 0x3f)); }
	else if(c < 0x10000) { out[0] = (char)(0xe0 | c >> 12); out[1] = (char)(0x80 | (c >> 6 & 0x3f)); out[2] = (char)(0x80 | (c & 0x3f)); }
	else { out[0] = (char)(0xf0 | c >> 18); out[1] = (char)(0x80 | (c >> 12 & 0x3f)); out[2] = (char)(0x80 | (c >> 6 & 0x3f)); out[3] = (char)(0x80 | (c & 0x3f)); }
}

static int utf8_len(const char * s) {
	unsigned char c = (unsigned char)*s;
	return c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
}

static uint32_t to_lower(uint32_t c) {
	if(c >= 'A' && c <= 'Z') return c + 32;
	if(c >= 0x410 && c <= 0x42f) return c + 0x20;
	if(c >= 0x400 && c <= 0x40f) return c + 0x50;
	if(c == 0x490) return 0x491;
	return c;
}

static uint32_t uk_upper(uint32_t c) {
	if(c >= 0x430 && c <= 0x44f) return c - 0x20;
	if(c >= 0x450 && c <= 0x45f) return c - 0x50;
	if(c == 0x491) return 0x490;
	return c;
}

/* the Ukrainian layout by Linux keycode; 0 = no letter there */
static const uint16_t uk_keys[128] = {
	[16] = 0x439, [17] = 0x446, [18] = 0x443, [19] = 0x43a, [20] = 0x435,   /* q w e r t: й ц у к е */
	[21] = 0x43d, [22] = 0x433, [23] = 0x448, [24] = 0x449, [25] = 0x437,   /* y u i o p: н г ш щ з */
	[30] = 0x444, [31] = 0x456, [32] = 0x432, [33] = 0x430, [34] = 0x43f,   /* a s d f g: ф і в а п */
	[35] = 0x440, [36] = 0x43e, [37] = 0x43b, [38] = 0x434,                 /* h j k l: р о л д */
	[44] = 0x44f, [45] = 0x447, [46] = 0x441, [47] = 0x43c, [48] = 0x438,   /* z x c v b: я ч с м и */
	[49] = 0x442, [50] = 0x44c,                                             /* n m: т ь */
	[51] = 0x436, [52] = 0x454, [39] = 0x44e, [40] = 0x445,                 /* , . ; ': ж є ю х */
	[65] = 0x431,                                                           /* KEY_F7, no Latin letter: б */
};

/* ---------- related characters (holding a key) ---------- */

typedef struct { uint32_t base; const char * lower, * upper; } alt_t;
static const alt_t alts[] = {
	/* Cyrillic: Ukrainian first, then Russian, Belarusian, Serbian, Macedonian, Bulgarian */
	{0x456, "їы", "ЇЫ"}, {0x433, "ґѓ", "ҐЃ"}, {0x437, "ъѕ", "ЪЅ"}, {0x435, "ёэє", "ЁЭЄ"},
	{0x443, "ў", "Ў"}, {0x438, "ыѝ", "ЫЍ"}, {0x44c, "ъ", "Ъ"}, {0x43b, "љ", "Љ"}, {0x43d, "њ", "Њ"},
	{0x434, "ђџ", "ЂЏ"}, {0x43a, "ќ", "Ќ"}, {0x447, "ћ", "Ћ"}, {0x439, "ј", "Ј"},
	{0x436, ",«»", ",«»"}, {0x454, ".э…", ".Э…"}, {0x44e, ";:", ";:"}, {0x445, "'’\"", "'’\""},
	/* Latin */
	{'a', "áàâäãåąāæ", "ÁÀÂÄÃÅĄĀÆ"}, {'c', "çćč", "ÇĆČ"}, {'d', "ďđ", "ĎĐ"}, {'e', "éèêëęěē", "ÉÈÊËĘĚĒ"},
	{'g', "ğ", "Ğ"}, {'i', "íìîïı", "ÍÌÎÏİ"}, {'l', "łľ", "ŁĽ"}, {'n', "ñńň", "ÑŃŇ"},
	{'o', "óòôöõőøœ", "ÓÒÔÖÕŐØŒ"}, {'r', "ř", "Ř"}, {'s', "śšşß", "ŚŠŞß"}, {'t', "ťţ", "ŤŢ"},
	{'u', "úùûüůű", "ÚÙÛÜŮŰ"}, {'y', "ýÿ", "ÝŸ"}, {'z', "źżž", "ŹŻŽ"},
	{',', "«»„", "«»„"}, {'.', "…", "…"}, {';', ":", ":"}, {'\'', "’\"`", "’\"`"},
};

static const alt_t * alt_find(uint32_t c) {
	uint32_t l = to_lower(c);
	for(size_t i = 0; i < sizeof(alts) / sizeof(alts[0]); i++) if(alts[i].base == l) return &alts[i];
	return NULL;
}

/* ---------- the pop-ups ---------- */

static lv_obj_t * popup(void) {
	lv_obj_t * b = lv_obj_create(lv_layer_top());
	lv_obj_remove_style_all(b);
	lv_obj_set_style_pad_all(b, 3, 0);
	lv_obj_set_style_bg_color(b, C_BAR, 0);
	lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(b, C_ACCENT, 0);
	lv_obj_set_style_border_width(b, 1, 0);
	lv_obj_set_style_radius(b, 6, 0);
	lv_obj_set_style_text_color(b, C_TEXT, 0);
	lv_obj_set_scrollable(b, false);
	return b;
}

static lv_obj_t * cell(lv_obj_t * parent, const char * text, bool selected, const lv_font_t * f, int w) {
	lv_obj_t * l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, f, 0);
	lv_obj_set_width(l, w);
	lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_radius(l, 4, 0);
	lv_obj_set_style_bg_color(l, C_ACCENT, 0);
	lv_obj_set_style_bg_opa(l, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
	lv_label_set_text(l, text);
	return l;
}

static lv_obj_t * note(lv_obj_t * parent, const char * text) {
	lv_obj_t * n = lv_label_create(parent);
	lv_obj_set_style_text_font(n, font_12, 0);
	lv_obj_set_style_text_color(n, C_DIM, 0);
	lv_obj_set_width(n, LV_SIZE_CONTENT);   /* one line; the pop-up is at least as wide */
	lv_label_set_text(n, _(text));
	return n;
}

/* related characters */
static struct { lv_obj_t * box; char item[POP_MAX][5]; int n, sel; const input_field_t * f; } pop;

static void pop_draw(void) {
	lv_obj_clean(pop.box);
	lv_obj_t * row = lv_obj_create(pop.box);
	lv_obj_remove_style_all(row);
	lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_style_pad_column(row, 2, 0);
	for(int i = 0; i < pop.n; i++) {
		lv_obj_t * c = cell(row, pop.item[i], i == pop.sel, font_20, 24);
		if(!i && pop.sel) lv_obj_set_style_text_color(c, C_DIM, 0);
	}
	note(pop.box, "Left/Right: choose   Enter: OK   Esc: undo");
}

static void pop_set(int i) {
	pop.f->back();
	pop.f->put(pop.item[i]);
	pop.sel = i;
	pop_draw();
}

static void pop_close(void) {
	if(pop.box) lv_obj_delete(pop.box);
	pop.box = NULL;
}

static void pop_open(uint32_t typed, const input_field_t * f) {
	const alt_t * a = alt_find(typed);
	if(!a) return;
	utf8(typed, pop.item[0]);
	pop.n = 1;
	for(const char * s = typed != to_lower(typed) ? a->upper : a->lower; *s && pop.n < POP_MAX;) {
		int len = utf8_len(s);
		memset(pop.item[pop.n], 0, 5);
		memcpy(pop.item[pop.n], s, (size_t)len);
		s += len;
		pop.n++;
	}
	pop.f = f;
	pop.box = popup();
	lv_obj_set_size(pop.box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(pop.box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(pop.box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_align(pop.box, LV_ALIGN_BOTTOM_MID, 0, -HINT_H - 4);
	pop_set(1);
}

/* the symbol table */
#define SYM_COLS 10
static const char * const syms_all[] = {
	".", ",", "?", "!", "'", "\"", ";", ":", "-", "_",
	"(", ")", "[", "]", "{", "}", "<", ">", "/", "\\",
	"@", "#", "$", "%", "&", "*", "+", "=", "|", "~",
	"^", "`", "«", "»", "„", "“", "”", "‘", "’", "…",
	"–", "—", "•", "°", "№", "€", "£", "¥", "₴", "§",
	"©", "®", "™", "±", "×", "÷", "¿", "¡", "²", "³",
	"½", "¼", "¾", "µ", "¶", "→", "←", "↑", "↓", "¢",
};
#define NSYM_ALL ((int)(sizeof(syms_all) / sizeof(syms_all[0])))
#define NSYM_ASCII 32   /* the first 3 rows and ^ ` */
static struct { lv_obj_t * box; int sel, n; const input_field_t * f; } sym;

static void sym_draw(void) {
	lv_obj_clean(sym.box);
	lv_obj_t * grid = lv_obj_create(sym.box);
	lv_obj_remove_style_all(grid);
	lv_obj_set_size(grid, SYM_COLS * 30, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
	for(int i = 0; i < sym.n; i++) cell(grid, syms_all[i], i == sym.sel, font_20, 30);
	note(sym.box, "Arrows: choose   Enter: type   Sym/Esc: close");
}

static void sym_close(void) {
	if(sym.box) lv_obj_delete(sym.box);
	sym.box = NULL;
}

static void sym_open(const input_field_t * f) {
	sym.f = f;
	sym.n = f->latin ? NSYM_ASCII : NSYM_ALL;
	if(sym.sel >= sym.n) sym.sel = 0;
	sym.box = popup();
	lv_obj_set_size(sym.box, SYM_COLS * 30 + 8, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(sym.box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(sym.box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_align(sym.box, LV_ALIGN_BOTTOM_MID, 0, -HINT_H - 2);
	sym_draw();
}

static void sym_key(const kev_t * ev) {
	int s = sym.sel;
	switch(ev->code) {
	case LV_KEY_LEFT: s = s ? s - 1 : sym.n - 1; break;
	case LV_KEY_RIGHT: s = s + 1 < sym.n ? s + 1 : 0; break;
	case LV_KEY_UP: s = s >= SYM_COLS ? s - SYM_COLS : s; break;
	case LV_KEY_DOWN: s = s + SYM_COLS < sym.n ? s + SYM_COLS : s; break;
	case LV_KEY_HOME: s = s - s % SYM_COLS; break;
	case LV_KEY_END: s = s - s % SYM_COLS + SYM_COLS - 1 < sym.n ? s - s % SYM_COLS + SYM_COLS - 1 : sym.n - 1; break;
	case LV_KEY_ENTER: { const input_field_t * f = sym.f; sym_close(); f->put(syms_all[sym.sel]); return; }
	case LV_KEY_ESC: case K_SYM: case K_CLOSE: case LV_KEY_BACKSPACE: sym_close(); return;
	default: return;
	}
	sym.sel = s;
	sym_draw();
}

/* ---------- keys ---------- */

static int press_raw = -1;
static uint32_t press_t, press_cp;   /* the character the press typed, 0 = none */
static bool hold_done;

bool input_active(void) { return pop.box || sym.box; }

void input_cancel(void) {
	pop_close();
	sym_close();
	press_cp = 0;
}

bool input_key(const kev_t * ev, const input_field_t * f) {
	if(sym.box) { sym_key(ev); return true; }
	if(pop.box) {
		if(ev->repeat) return true;
		switch(ev->code) {
		case LV_KEY_LEFT: pop_set((pop.sel + pop.n - 1) % pop.n); return true;
		case LV_KEY_RIGHT: pop_set((pop.sel + 1) % pop.n); return true;
		case LV_KEY_ENTER: pop_close(); return true;
		case LV_KEY_ESC: pop_set(0); pop_close(); return true;
		default: pop_close(); break;   /* keep the choice, then this key as usual */
		}
	}
	if(!ev->repeat) {
		press_raw = ev->raw;
		press_t = lv_tick_get();
		press_cp = 0;
		hold_done = false;
	} else if(ev->raw == press_raw && press_cp && alt_find(press_cp) && !(f->latin && press_cp >= 0x80)) {
		if(!hold_done && lv_tick_elaps(press_t) >= HOLD_MS) { hold_done = true; if(!f->latin) pop_open(press_cp, f); }
		return true;   /* a key with relatives does not autorepeat */
	}
	if(ev->code == K_SYM) { sym_open(f); return true; }
	if(ev->code == ' ' && (ev->mods & MOD_SHIFT) && !f->latin) {
		input_set_uk(!uk);
		shell_toast(uk ? "Layout: Ukrainian" : "Layout: Latin");
		return true;
	}
	if(ev->mods & (MOD_CTRL | MOD_ALT)) return false;
	uint32_t c = 0;
	if(uk && !f->latin && ev->raw < 128 && !(ev->mods & (MOD_FN | MOD_SYM2)) && uk_keys[ev->raw])
		c = (ev->mods & MOD_SHIFT) ? uk_upper(uk_keys[ev->raw]) : uk_keys[ev->raw];
	else if(ev->code >= ' ' && ev->code < 0xE000) c = ev->code;
	if(!c || (f->latin && c >= 0x80)) return false;
	char u[5];
	utf8(c, u);
	f->put(u);
	press_cp = c;
	return true;
}
