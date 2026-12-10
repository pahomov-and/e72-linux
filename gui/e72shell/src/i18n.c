/* SPDX-License-Identifier: MIT */
/* Interface language: every user-visible string goes through _("English text") (shell.h), and
 * tr() returns its translation from the catalog of the current language, or the English text.
 *
 * Languages: en (built in, no catalog) and uk. The language is LANG= in /etc/e72-lang.conf
 * (Settings -> Language writes it). A catalog is /usr/share/e72/lang/<lang>.lang, UTF-8, one
 * entry per line:
 *     "English text" = "translation"
 * with \n, \t, \" and \\ inside the quotes; lines starting with # are comments. A format string
 * keeps its conversions in the same order (%s, %d...). The fonts (fonts.c) have Cyrillic. */
#include "shell.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LANG_CONF "/etc/e72-lang.conf"
#define LANG_DIR "/usr/share/e72/lang"
#define NSLOT 2048   /* power of two, well above the number of strings */

typedef struct { char * key, * val; } entry_t;
static entry_t * table;   /* the current catalog; NULL = English */
static char lang[8] = "en";

static uint32_t hash(const char * s) {
	uint32_t h = 2166136261u;   /* FNV-1a */
	while(*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
	return h;
}

const char * tr(const char * s) {
	if(!table || !s) return s;
	for(uint32_t i = hash(s) & (NSLOT - 1);; i = (i + 1) & (NSLOT - 1)) {
		if(!table[i].key) return s;
		if(!strcmp(table[i].key, s)) return table[i].val;
	}
}

/* one quoted string from *p; returns a malloc'ed copy with the escapes resolved, or NULL */
static char * quoted(const char ** p) {
	const char * s = *p;
	while(*s == ' ' || *s == '\t') s++;
	if(*s++ != '"') return NULL;
	char * out = malloc(strlen(s) + 1), * o = out;
	if(!out) return NULL;
	for(; *s && *s != '"'; s++) {
		if(*s == '\\' && s[1]) {
			s++;
			*o++ = *s == 'n' ? '\n' : *s == 't' ? '\t' : *s;
		} else *o++ = *s;
	}
	if(*s != '"') { free(out); return NULL; }
	*o = 0;
	*p = s + 1;
	return out;
}

static entry_t * load(const char * code) {
	char path[256], line[4096];	/* a whole entry: the camera's key help is over 1 KB */
	snprintf(path, sizeof(path), LANG_DIR "/%s.lang", code);
	FILE * f = fopen(path, "r");
	if(!f) { fprintf(stderr, "i18n: %s: no catalog, English\n", path); return NULL; }
	entry_t * t = calloc(NSLOT, sizeof(*t));
	int n = 0, bad = 0;
	while(t && fgets(line, sizeof(line), f)) {
		const char * p = line;
		while(*p == ' ' || *p == '\t') p++;
		if(*p == '#' || *p == '\n' || !*p) continue;
		char * k = quoted(&p), * v = NULL;
		while(*p == ' ' || *p == '\t') p++;
		if(k && *p == '=') { p++; v = quoted(&p); }
		if(!k || !v || !*v || n >= NSLOT / 2) { free(k); free(v); bad++; continue; }
		uint32_t i = hash(k) & (NSLOT - 1);
		while(t[i].key && strcmp(t[i].key, k)) i = (i + 1) & (NSLOT - 1);
		if(t[i].key) { free(t[i].val); free(k); t[i].val = v; continue; }   /* the later one wins */
		t[i] = (entry_t){k, v};
		n++;
	}
	fclose(f);
	fprintf(stderr, "i18n: %s: %d strings%s\n", path, n, bad ? ", some lines skipped" : "");
	return t;
}

/* an old catalog is never freed: LVGL objects may still point at its strings */
static void use(const char * code) {
	if(!strcmp(code, "uk")) {
		entry_t * t = load(code);
		if(t) { table = t; snprintf(lang, sizeof(lang), "%s", code); return; }
	}
	table = NULL;
	snprintf(lang, sizeof(lang), "en");
}

void i18n_init(void) {
	char line[64], code[8] = "en";
	FILE * f = fopen(LANG_CONF, "r");
	while(f && fgets(line, sizeof(line), f))
		if(!strncmp(line, "LANG=", 5)) sscanf(line + 5, "%7[a-z]", code);
	if(f) fclose(f);
	use(code);
}

/* "<symbol>  Text" -> "<symbol>  translation": leading LVGL symbols and spaces stay, the rest is
 * looked up whole, else as "Head: value" (Head translated, value looked up alone). The symbols are
 * FontAwesome private-use characters U+F000..U+F8FF, 3 bytes in UTF-8 starting with 0xEF; Cyrillic
 * (already translated text) starts with 0xD0..0xD3 and is not skipped. */
const char * tr_label(const char * s, char * buf, size_t n) {
	if(!table || !s) return s;
	const char * t = s;
	for(;;) {
		if(*t == ' ') t++;
		else if((unsigned char)t[0] == 0xEF && t[1] && t[2]) t += 3;
		else break;
	}
	const char * w = tr(t), * c;
	if(w != t) snprintf(buf, n, "%.*s%s", (int)(t - s), s, w);
	else if((c = strstr(t, ": ")) && c > t) {
		char head[64];
		snprintf(head, sizeof(head), "%.*s", (int)(c - t), t);
		snprintf(buf, n, "%.*s%s: %s", (int)(t - s), s, tr(head), tr(c + 2));
	} else return s;
	return buf;
}

const char * i18n_lang(void) { return lang; }

/* the current language's name in that language: the catalog's "@language" entry (no Ukrainian text
 * in the code), "English" without a catalog */
const char * i18n_name(void) {
	if(!table) return "English";
	const char * n = tr("@language");
	return strcmp(n, "@language") ? n : lang;
}

void i18n_set(const char * code) {
	use(code);
	FILE * f = fopen(LANG_CONF ".tmp", "w");
	if(!f) return;
	fprintf(f, "# written by e72shell Settings: en | uk\nLANG=%s\n", lang);
	fclose(f);
	rename(LANG_CONF ".tmp", LANG_CONF);
}
