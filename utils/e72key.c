// SPDX-License-Identifier: MIT
/* e72key: press E72 keys from software (for tests and scripts). Writes key
 * events into the keypad's evdev node; every reader (e72shell, e72-lights)
 * sees them as real keys.
 *
 * usage: e72key TOKEN...   text 'hello', or {name}: {enter} {up} {down} {left}
 *        {right} {esc} {bs} {tab}=call key {del}/{end}=end key {menu} {shift}
 *        {fn} {ctrl} {sym} (the Sym key) {rsoft} (right softkey) {f1}..{f8} {space}  {sleep:0.5}  {hold:end:1.2}
 *        side keys: {volup} {voldn} {voice}; {navi} = the navi centre; {hold:<key>:<s>} holds any of these or a letter / , . ; '
 * example: e72key '{menu}' t 'ls -la' '{enter}' */
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>

static int fd;
enum { VOLUP = 1000, VOLDN, VOICE, NAVI };   /* side keys, see side() */
static const struct { const char * n; int k; } names[] = {
	{"esc", 1}, {"bs", 14}, {"tab", 15}, {"enter", 28}, {"ctrl", 29}, {"shift", 42}, {"menu", 56},
	{"space", 57}, {"fn", 97}, {"up", 103}, {"left", 105}, {"right", 106}, {"down", 108},
	{"end", 107}, {"del", 107}, {"sym", 100}, {"rsoft", 125}, {"f1", 59}, {"f2", 60}, {"f3", 61}, {"f4", 62},
	{"f5", 63}, {"f6", 64}, {"f7", 65}, {"f8", 66},
	{"volup", VOLUP}, {"voldn", VOLDN}, {"voice", VOICE}, {"navi", NAVI},
};
static const char * rows[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
static const int rowbase[3] = {16, 30, 44};
/* Fn layer and second symbol layer (as e72-kmap.py / e72shell kbd.c) */
static const char * fnsym = "!@|123*+=-~$%456#()<>&7890/?\\";
static const char * fnkey = "qwertyuiopasdfghjklzxcvbnm,.;";
static const char * s2sym = "[]{}_`^\"";
static const char * s2key = "rtyueqwa";

static void ev(int type, int code, int val) {
	struct input_event e = {0};
	gettimeofday(&e.time, NULL);
	e.type = type; e.code = code; e.value = val;
	if(write(fd, &e, sizeof(e))) {}
}
/* side keys: their own codes (e72.dts patch 0006) or, on an older device
 * tree, F1/F3/F8 with the matrix scan code that tells them apart */
static int side(int k, int * scan) {
	static const int code[3] = {KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_VOICECOMMAND}, old[3] = {KEY_F1, KEY_F3, KEY_F8}, sc[3] = {35, 46, 62};
	unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1] = {0};
	int i = k - VOLUP;
	*scan = sc[i];
	ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(bits)), bits);
	return (bits[code[i] / (8 * sizeof(long))] >> (code[i] % (8 * sizeof(long)))) & 1 ? code[i] : old[i];
}
/* Enter is on the matrix twice: the keyboard key (scan 42, row 5 col 2) and the navi centre
 * (scan 60, row 7 col 4), which SDL apps take as the mouse button: send the scan like the keypad */
static int scan_of(int * k) {
	int s = -1;
	if(*k >= VOLUP && *k <= VOICE) *k = side(*k, &s);
	else if(*k == NAVI) { *k = KEY_ENTER; s = 60; }
	else if(*k == KEY_ENTER) s = 42;
	return s;
}
static void down(int k) { int s = scan_of(&k); if(s >= 0) ev(EV_MSC, MSC_SCAN, s); ev(EV_KEY, k, 1); ev(EV_SYN, 0, 0); }
static void up(int k) { int s = scan_of(&k); if(s >= 0) ev(EV_MSC, MSC_SCAN, s); ev(EV_KEY, k, 0); ev(EV_SYN, 0, 0); }
static void tap(int k) { down(k); up(k); usleep(40000); }

static int letter(char c) {
	for(int r = 0; r < 3; r++) {
		const char * p = strchr(rows[r], c);
		if(p) return rowbase[r] + (int)(p - rows[r]);
	}
	return -1;
}
static int punct(char c) { return c == ';' ? 39 : c == '\'' ? 40 : c == ',' ? 51 : c == '.' ? 52 : c == ' ' ? 57 : -1; }
static int name_key(const char * n, size_t len) {
	for(size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if(strlen(names[i].n) == len && !strncmp(names[i].n, n, len)) return names[i].k;
	if(len == 1) {   /* a letter or , . ; ' key, e.g. {hold:s:0.8} */
		int k = letter(*n);
		return k >= 0 ? k : punct(*n);
	}
	return -1;
}

static int type_char(char c) {
	int k;
	const char * p;
	if(c >= 'A' && c <= 'Z') { tap(42); tap(letter((char)(c + 32))); return 0; }
	if((k = letter(c)) >= 0) { tap(k); return 0; }
	if((k = punct(c)) >= 0) { tap(k); return 0; }
	if(c == ':') { tap(42); tap(39); return 0; }
	if((p = strchr(fnsym, c))) {
		char kc = fnkey[p - fnsym];
		tap(97);   /* Fn (KEY_RIGHTCTRL); KEY_RIGHTALT is the Sym key */
		tap(letter(kc) >= 0 ? letter(kc) : punct(kc));
		return 0;
	}
	if((p = strchr(s2sym, c))) { tap(125); tap(letter(s2key[p - s2sym])); return 0; }
	fprintf(stderr, "e72key: no key for '%c'\n", c);
	return 1;
}

static int find_keypad(char * path, size_t n) {
	DIR * d = opendir("/sys/class/input");
	struct dirent * e;
	snprintf(path, n, "/dev/input/event1");
	while(d && (e = readdir(d))) {
		if(strncmp(e->d_name, "event", 5)) continue;
		char p[300], nm[64] = "";
		snprintf(p, sizeof(p), "/sys/class/input/%s/device/name", e->d_name);
		FILE * f = fopen(p, "r");
		if(f) { if(fgets(nm, sizeof(nm), f) && strstr(nm, "keyboard")) snprintf(path, n, "/dev/input/%.20s", e->d_name); fclose(f); }
	}
	if(d) closedir(d);
	return 0;
}

int main(int argc, char ** argv) {
	char path[64];
	if(argc < 2) { fprintf(stderr, "usage: e72key TOKEN...  (see the source header)\n"); return 2; }
	find_keypad(path, sizeof(path));
	fd = open(path, O_WRONLY | O_CLOEXEC);
	if(fd < 0) { perror(path); return 1; }
	int rc = 0;
	for(int a = 1; a < argc; a++) {
		for(const char * s = argv[a]; *s;) {
			if(*s == '{') {
				const char * e = strchr(s, '}');
				if(!e) { rc |= type_char(*s++); continue; }
				const char * t = s + 1;
				size_t len = (size_t)(e - t);
				if(len > 6 && !strncmp(t, "sleep:", 6)) usleep((useconds_t)(atof(t + 6) * 1e6));
				else if(len > 5 && !strncmp(t, "hold:", 5)) {   /* {hold:end:1.2} */
					const char * c = memchr(t + 5, ':', len - 5);
					int k = name_key(t + 5, c ? (size_t)(c - t - 5) : len - 5);
					if(k >= 0) { down(k); usleep((useconds_t)((c ? atof(c + 1) : 1.0) * 1e6)); up(k); }
					else rc = 1;
				} else {
					int k = name_key(t, len);
					if(k >= 0) tap(k); else { fprintf(stderr, "e72key: no key {%.*s}\n", (int)len, t); rc = 1; }
				}
				s = e + 1;
			} else rc |= type_char(*s++);
		}
	}
	return rc;
}
