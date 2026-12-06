/* SPDX-License-Identifier: MIT */
/* The desktop's fonts: Montserrat Medium with Cyrillic (the Ukrainian interface), rendered at run
 * time by LVGL's tiny_ttf from the TTF in the LVGL tree (scripts/generators/built_in_font, SIL OFL
 * 1.1), which build.sh links in with .incbin (e72_ttf). LVGL's built-in lv_font_montserrat_* have
 * Latin only; they stay as the fallback for the LVGL symbols (LV_SYMBOL_*, FontAwesome), which the
 * TTF does not have: tiny_ttf reports a missing glyph and LVGL takes it from the fallback. */
#include "shell.h"
#include <stdio.h>

extern const unsigned char e72_ttf[], e72_ttf_end[];

const lv_font_t * font_12, * font_14, * font_20, * font_24;

static const lv_font_t * make(int32_t size, const lv_font_t * builtin) {
	lv_font_t * f = lv_tiny_ttf_create_data_ex(e72_ttf, (size_t)(e72_ttf_end - e72_ttf), size,
	                                           LV_FONT_KERNING_NORMAL, 256);
	if(!f) {
		fprintf(stderr, "fonts: tiny_ttf %d px failed, Latin only\n", (int)size);
		return builtin;
	}
	f->fallback = builtin;
	return f;
}

void fonts_init(void) {
	font_12 = make(12, &lv_font_montserrat_12);
	font_14 = make(14, &lv_font_montserrat_14);
	font_20 = make(20, &lv_font_montserrat_20);
	font_24 = make(24, &lv_font_montserrat_24);
}
