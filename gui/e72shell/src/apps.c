/* SPDX-License-Identifier: MIT */
/* Shortcuts: a subset of freedesktop .desktop files.
 *   system: /usr/share/e72/apps/NAME.desktop   user: $HOME/.local/share/applications/
 * (a user file with the same name replaces the system one; Hidden/NoDisplay=true
 * hides it). Order: the ids listed in $HOME/.config/e72shell/home.conf first,
 * then by name. */
#include "shell.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_APPS 128
static app_t apps[MAX_APPS];
static int napps;
static char order[MAX_APPS][64];
static int norder;

static char * trim(char * s) {
	while(*s == ' ' || *s == '\t') s++;
	char * e = s + strlen(s);
	while(e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
	return s;
}

static void cpy(char * dst, size_t n, const char * src) { snprintf(dst, n, "%s", src); }

static int find(const char * id) {
	for(int i = 0; i < napps; i++) if(!strcmp(apps[i].id, id)) return i;
	return -1;
}

static void load_file(const char * dir, const char * fname) {
	char path[512], line[512];
	snprintf(path, sizeof(path), "%s/%s", dir, fname);
	FILE * f = fopen(path, "r");
	if(!f) return;
	app_t a = {0};
	a.trackpad = OFN_OFF;   /* a program without X-E72-Trackpad gets no trackpad (the desktop's mode got in the way) */
	a.cpu = -1;
	a.font = -1;
	snprintf(a.id, sizeof(a.id), "%.*s", (int)(strlen(fname) - 8), fname);
	bool in_entry = false, hidden = false, named_local = false;
	char name_lang[16];
	snprintf(name_lang, sizeof(name_lang), "Name[%s]", i18n_lang());
	while(fgets(line, sizeof(line), f)) {
		char * l = trim(line);
		if(*l == '#' || !*l) continue;
		if(*l == '[') { in_entry = !strncmp(l, "[Desktop Entry]", 15); continue; }
		if(!in_entry) continue;
		char * eq = strchr(l, '=');
		if(!eq) continue;
		*eq = 0;
		char * k = trim(l), * v = trim(eq + 1);
		char * sc = strchr(v, ';');               /* allow "; comment" after values */
		if(sc && strcmp(k, "Categories") && sc > v && sc[-1] == ' ') { *sc = 0; v = trim(v); }
		if(!strcmp(k, "Name") && !named_local) cpy(a.name, sizeof(a.name), v);
		else if(!strcmp(k, name_lang)) { cpy(a.name, sizeof(a.name), v); named_local = true; }   /* Name[uk] */
		else if(!strcmp(k, "Exec")) {
			/* drop the %f %u ... field codes, we pass no files */
			char * o = a.exec, * end = a.exec + sizeof(a.exec) - 1;
			for(char * p = v; *p && o < end; p++) {
				if(*p == '%' && p[1]) { if(p[1] == '%') *o++ = '%'; p++; continue; }
				*o++ = *p;
			}
			*o = 0;
		}
		else if(!strcmp(k, "Icon")) cpy(a.icon, sizeof(a.icon), v);
		else if(!strcmp(k, "Terminal")) a.terminal = !strcasecmp(v, "true");
		else if(!strcmp(k, "X-E72-Builtin")) cpy(a.builtin, sizeof(a.builtin), v);
		else if(!strcmp(k, "X-E72-Font")) a.font = term_font_index(v);
		else if(!strcmp(k, "Categories")) {
			/* folders on the home screen; Game = entertainment */
			if(strstr(v, "Game")) cpy(a.folder, sizeof(a.folder), "Games");
		}
		else if(!strcmp(k, "X-E72-Folder")) cpy(a.folder, sizeof(a.folder), v);
		else if(!strcmp(k, "X-E72-Trackpad"))
			a.trackpad = !strcmp(v, "pointer") ? OFN_POINTER : !strcmp(v, "arrows") ? OFN_ARROWS : !strcmp(v, "desktop") ? -1 : OFN_OFF;
		else if(!strcmp(k, "X-E72-CPU")) a.cpu = cpu_mode_parse(v);   /* keep|auto|low|mid|high */
		else if(!strcmp(k, "X-E72-Screen")) a.screen_on = !strcmp(v, "on");
		else if(!strcmp(k, "X-E72-Cwd") || !strcmp(k, "Path")) cpy(a.cwd, sizeof(a.cwd), v);
		else if((!strcmp(k, "Hidden") || !strcmp(k, "NoDisplay")) && !strcasecmp(v, "true")) hidden = true;
	}
	fclose(f);
	int i = find(a.id);
	if(hidden || (!a.exec[0] && !a.builtin[0]) || !a.name[0]) {
		if(i >= 0) apps[i] = apps[--napps];      /* the user hid a system one */
		return;
	}
	if(i >= 0) apps[i] = a;
	else if(napps < MAX_APPS) apps[napps++] = a;
}

static void load_dir(const char * dir) {
	DIR * d = opendir(dir);
	if(!d) return;
	struct dirent * e;
	while((e = readdir(d))) {
		size_t n = strlen(e->d_name);
		if(n > 8 && !strcmp(e->d_name + n - 8, ".desktop")) load_file(dir, e->d_name);
	}
	closedir(d);
}

static int rank(const char * id) {
	for(int i = 0; i < norder; i++) if(!strcmp(order[i], id)) return i;
	return MAX_APPS;
}

static int cmp(const void * a, const void * b) {
	const app_t * x = a, * y = b;
	int r = rank(x->id) - rank(y->id);
	return r ? r : strcasecmp(x->name, y->name);
}

int apps_load(app_t ** out) {
	const char * home = getenv("HOME");
	char p[256];
	napps = norder = 0;
	load_dir(getenv("E72_APPS") ? getenv("E72_APPS") : "/usr/share/e72/apps");
	if(home) {
		snprintf(p, sizeof(p), "%s/.local/share/applications", home);
		load_dir(p);
		snprintf(p, sizeof(p), "%s/.config/e72shell/home.conf", home);
	}
	{
		FILE * f = home ? fopen(p, "r") : NULL;
		if(!f) f = fopen("/usr/share/e72/home.conf", "r");   /* the default order */
		char line[128];
		while(f && norder < MAX_APPS && fgets(line, sizeof(line), f)) {
			char * l = trim(line);
			if(*l && *l != '#') cpy(order[norder++], 64, l);
		}
		if(f) fclose(f);
	}
	qsort(apps, napps, sizeof(app_t), cmp);
	*out = apps;
	return napps;
}

/* Icon= names -> LVGL built-in symbols (PNG icons later) */
const char * apps_symbol(const char * icon) {
	static const struct { const char * n, * s; } m[] = {
		{"terminal", LV_SYMBOL_KEYBOARD}, {"keyboard", LV_SYMBOL_KEYBOARD},
		{"wifi", LV_SYMBOL_WIFI}, {"network", LV_SYMBOL_WIFI},
		{"files", LV_SYMBOL_DIRECTORY}, {"folder", LV_SYMBOL_DIRECTORY},
		{"edit", LV_SYMBOL_EDIT}, {"editor", LV_SYMBOL_EDIT},
		{"settings", LV_SYMBOL_SETTINGS}, {"chart", LV_SYMBOL_BARS}, {"list", LV_SYMBOL_LIST},
		{"power", LV_SYMBOL_POWER}, {"file", LV_SYMBOL_FILE}, {"image", LV_SYMBOL_IMAGE},
		{"audio", LV_SYMBOL_AUDIO}, {"video", LV_SYMBOL_VIDEO}, {"gps", LV_SYMBOL_GPS},
		{"mail", LV_SYMBOL_ENVELOPE}, {"call", LV_SYMBOL_CALL}, {"home", LV_SYMBOL_HOME},
		{"refresh", LV_SYMBOL_REFRESH}, {"download", LV_SYMBOL_DOWNLOAD}, {"usb", LV_SYMBOL_USB},
		{"sd", LV_SYMBOL_SD_CARD}, {"trash", LV_SYMBOL_TRASH}, {"bell", LV_SYMBOL_BELL},
		{"battery", LV_SYMBOL_BATTERY_FULL}, {"bluetooth", LV_SYMBOL_BLUETOOTH},
		{"code", LV_SYMBOL_SHUFFLE}, {"game", LV_SYMBOL_PLAY}, {"play", LV_SYMBOL_PLAY}, {"eye", LV_SYMBOL_EYE_OPEN},
	};
	for(size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++)
		if(!strcmp(icon, m[i].n)) return m[i].s;
	return LV_SYMBOL_FILE;
}
