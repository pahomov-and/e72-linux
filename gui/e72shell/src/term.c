/* SPDX-License-Identifier: MIT */
/* Terminal: libvterm (escape sequences, screen) + forkpty + our own cell
 * renderer into an LVGL canvas with a console PSF font (Terminus).
 *
 * Tabs: up to 8, each its own pty + scrollback (SB_LINES lines).
 * Keys: Shift+Up/Down = scroll a line, Shift+Fn+Up/Down = a page,
 *       Shift+Left/Right = previous / next tab, menu key = terminal menu
 *       (new tab, close, next, font, home). Any other key scrolls back down
 *       and goes to the program. */
#include "shell.h"
#include "psf.h"
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vterm.h>

#define MAXTABS 8
#define SB_LINES 1000
#define MAXC 80
#define TW SCR_W
#define TH (SCR_H - BAR_H)
#define DEF_FG 0xd0d4d8
#define DEF_BG 0x101418
#define UL_BIT 0x01000000u   /* underline flag kept in fg */

typedef struct { uint32_t ch, fg, bg; } cell_t;
typedef struct { cell_t c[MAXC]; uint8_t cols; } sbline_t;
typedef struct {
	VTerm * vt;
	VTermScreen * scr;
	int fd;
	pid_t pid;
	bool dead, is_app;
	bool game;            /* from the Games folder: stopped while the call screen is up */
	char title[32];
	sbline_t * sb;
	int sb_head, sb_n;    /* ring: oldest at sb_head */
	int scroll;           /* lines scrolled back */
	VTermPos cur;
	bool cur_vis;
	int trackpad;         /* OFN_* while this tab is shown, -1 = desktop's */
	int cpu;              /* CPU_* while this tab is shown, -1 = desktop's */
	int fonti, rows, cols; /* each tab has its own font (games: 4x6 = 80 columns) */
} tab_t;

static tab_t tabs[MAXTABS];
static int ntabs, cur;
/* smallest first; the misc-fixed ones come with e72shell (gui/e72shell/fonts) */
static const char * fonts[] = {"/usr/share/e72/fonts/fixed-4x6.psf", "/usr/share/e72/fonts/fixed-5x8.psf",
                               "/usr/share/e72/fonts/fixed-6x10.psf", "/usr/share/e72/fonts/terminus-6x12.psf",
                               "/usr/share/e72/fonts/terminus-8x14.psf", "/usr/share/e72/fonts/terminus-8x16.psf"};
/* the full Terminus is built from source (1356 glyphs); without it, Alpine's console cut (256 glyphs) */
static const char * fonts_alt[] = {NULL, NULL, NULL, "/usr/share/consolefonts/ter-u12n.psf.gz",
                                   "/usr/share/consolefonts/ter-u14n.psf.gz", "/usr/share/consolefonts/ter-u16n.psf.gz"};
static const char * fontname[] = {"4x6", "5x8", "6x10", "6x12", "8x14", "8x16"};
#define NFONTS 6
static psf_t fontc[NFONTS];         /* loaded on first use */
static bool fontok[NFONTS];
static psf_t font;                   /* the shown tab's */
static int fonti = 3, rows, cols;    /* the shown tab's */
static int def_font = 3;             /* for new tabs (menu choice, saved): 6x12 */
static lv_obj_t * canvas;
static uint32_t * buf;
static uint64_t dirty;
static bool visible;

static void update_title(void);

/* ---------- rendering ---------- */
static void mark_all(void) { dirty = ~0ull; }
static void mark_row(int r) { if(r >= 0 && r < 64) dirty |= 1ull << r; }

static uint32_t rgb(VTermScreen * s, VTermColor c) {
	vterm_screen_convert_color_to_rgb(s, &c);
	return (uint32_t)c.rgb.red << 16 | c.rgb.green << 8 | c.rgb.blue;
}

static void conv(VTermScreen * s, const VTermScreenCell * c, cell_t * o) {
	uint32_t f = rgb(s, c->fg), b = rgb(s, c->bg);
	if(c->attrs.reverse) { uint32_t t = f; f = b; b = t; }
	if(c->attrs.bold && f == DEF_FG) f = 0xffffff;
	if(c->attrs.underline) f |= UL_BIT;
	o->ch = c->chars[0] ? c->chars[0] : ' ';
	o->fg = f; o->bg = b;
}

static void draw_cell(int x, int y, const cell_t * c, bool cursor) {
	uint32_t fg = c->fg & 0xffffff, bg = c->bg;
	if(cursor) { uint32_t t = fg; fg = bg ? bg : DEF_BG; bg = t; if(bg == fg) bg = DEF_FG; }
	const uint8_t * g = psf_glyph(&font, c->ch);
	uint32_t * p = buf + (size_t)y * font.h * TW + (size_t)x * font.w;
	for(uint32_t r = 0; r < font.h; r++, p += TW, g += font.stride) {
		bool ul = (c->fg & UL_BIT) && r == font.h - 1;
		for(uint32_t i = 0; i < font.w; i++)
			p[i] = 0xff000000u | ((ul || (g[i >> 3] & (0x80 >> (i & 7)))) ? fg : bg);
	}
}

static sbline_t * sb_at(tab_t * t, int i) { return &t->sb[(t->sb_head + i) % SB_LINES]; }

static void render(void) {
	if(!visible || !ntabs || !dirty) return;
	tab_t * t = &tabs[cur];
	int lo = -1, hi = -1;
	for(int y = 0; y < rows; y++) {
		if(!(dirty & (1ull << y))) continue;
		if(lo < 0) lo = y;
		hi = y;
		int off = t->scroll;
		if(y < off) {
			sbline_t * l = sb_at(t, t->sb_n - off + y);
			cell_t blank = {' ', DEF_FG, DEF_BG};
			for(int x = 0; x < cols; x++) draw_cell(x, y, x < l->cols ? &l->c[x] : &blank, false);
		} else {
			for(int x = 0; x < cols; x++) {
				VTermScreenCell vc;
				cell_t c;
				vterm_screen_get_cell(t->scr, (VTermPos){.row = y - off, .col = x}, &vc);
				conv(t->scr, &vc, &c);
				draw_cell(x, y, &c, off == 0 && t->cur_vis && y == t->cur.row && x == t->cur.col);
			}
		}
	}
	dirty = 0;
	if(lo >= 0) {
		lv_area_t a;
		lv_obj_get_coords(canvas, &a);
		int top = a.y1;
		a.y1 = top + lo * (int)font.h;
		a.y2 = top + (hi + 1) * (int)font.h - 1;
		lv_obj_invalidate_area(canvas, &a);
	}
}

static void clear_canvas(void) {
	for(size_t i = 0; i < (size_t)TW * TH; i++) buf[i] = 0xff000000u | DEF_BG;
	lv_obj_invalidate(canvas);
	mark_all();
}

/* ---------- libvterm callbacks ---------- */
static int cb_damage(VTermRect r, void * u) {
	tab_t * t = u;
	if(t != &tabs[cur]) return 1;
	if(t->scroll) { mark_all(); return 1; }
	for(int y = r.start_row; y < r.end_row; y++) mark_row(y);
	return 1;
}
static int cb_movecursor(VTermPos p, VTermPos old, int vis, void * u) {
	tab_t * t = u;
	t->cur = p;
	if(t == &tabs[cur]) { mark_row(old.row + t->scroll); mark_row(p.row + t->scroll); }
	return 1;
}
static int cb_prop(VTermProp prop, VTermValue * v, void * u) {
	tab_t * t = u;
	if(prop == VTERM_PROP_CURSORVISIBLE) { t->cur_vis = v->boolean; if(t == &tabs[cur]) mark_row(t->cur.row + t->scroll); }
	return 1;
}
static int cb_push(int n, const VTermScreenCell * cells, void * u) {
	tab_t * t = u;
	sbline_t * l;
	if(t->sb_n < SB_LINES) l = sb_at(t, t->sb_n++);
	else { l = sb_at(t, 0); t->sb_head = (t->sb_head + 1) % SB_LINES; }
	l->cols = n > MAXC ? MAXC : n;
	for(int i = 0; i < l->cols; i++) conv(t->scr, &cells[i], &l->c[i]);
	if(t->scroll && t->scroll < t->sb_n) t->scroll++;   /* keep the view where it is */
	return 1;
}
static int cb_pop(int n, VTermScreenCell * cells, void * u) {
	tab_t * t = u;
	if(!t->sb_n) return 0;
	sbline_t * l = sb_at(t, --t->sb_n);
	for(int i = 0; i < n; i++) {
		memset(&cells[i], 0, sizeof(cells[i]));
		cells[i].width = 1;
		const cell_t * c = i < l->cols ? &l->c[i] : NULL;
		cells[i].chars[0] = c ? c->ch : ' ';
		uint32_t f = c ? c->fg & 0xffffff : DEF_FG, b = c ? c->bg : DEF_BG;
		vterm_color_rgb(&cells[i].fg, f >> 16, f >> 8 & 0xff, f & 0xff);
		vterm_color_rgb(&cells[i].bg, b >> 16, b >> 8 & 0xff, b & 0xff);
	}
	if(t->scroll > t->sb_n) t->scroll = t->sb_n;
	return 1;
}
static int cb_sbclear(void * u) { tab_t * t = u; t->sb_n = t->sb_head = t->scroll = 0; return 1; }
static const VTermScreenCallbacks cbs = {
	.damage = cb_damage, .movecursor = cb_movecursor, .settermprop = cb_prop,
	.sb_pushline = cb_push, .sb_popline = cb_pop, .sb_clear = cb_sbclear,
};

static void cb_output(const char * s, size_t len, void * u) {
	tab_t * t = u;
	while(len && t->fd >= 0) {
		ssize_t w = write(t->fd, s, len);
		if(w < 0) { if(errno == EINTR) continue; if(errno == EAGAIN) { usleep(1000); continue; } break; }
		s += w; len -= (size_t)w;
	}
}

/* ---------- tabs ---------- */
int term_font_index(const char * name) {
	for(int i = 0; i < NFONTS; i++) if(name && !strcmp(name, fontname[i])) return i;
	return -1;
}

static bool get_font(int i) {
	if(i < 0 || i >= NFONTS) return false;
	if(!fontok[i]) fontok[i] = psf_load(&fontc[i], fonts[i]) || (fonts_alt[i] && psf_load(&fontc[i], fonts_alt[i]));
	return fontok[i];
}

/* make font i the shown one (rows/cols follow); false: not loadable */
static bool use_font(int i) {
	if(!get_font(i) && !get_font(i = 3)) return false;
	font = fontc[i];
	fonti = i;
	rows = TH / (int)font.h;
	cols = TW / (int)font.w;
	if(cols > MAXC) cols = MAXC;
	if(rows > 64) rows = 64;
	return true;
}

static void resize_tab(tab_t * t) {
	t->fonti = fonti; t->rows = rows; t->cols = cols;
	vterm_set_size(t->vt, rows, cols);
	struct winsize ws = {.ws_row = rows, .ws_col = cols};
	if(t->fd >= 0) ioctl(t->fd, TIOCSWINSZ, &ws);
}

static void conf_font(bool save) {
	char p[256], n[16] = "";
	const char * h = getenv("HOME");
	snprintf(p, sizeof(p), "%s/.config/e72shell/termfont", h ? h : "/root");
	if(save) {
		FILE * f = fopen(p, "w");
		if(f) { fprintf(f, "%s\n", fontname[def_font]); fclose(f); }
	} else {
		FILE * f = fopen(p, "r");
		if(f) { if(fscanf(f, "%15s", n) == 1 && term_font_index(n) >= 0) def_font = term_font_index(n); fclose(f); }
	}
}

static void switch_to(int i) {
	if(!ntabs) return;
	cur = (i + ntabs) % ntabs;
	if(visible) { ofn_set_active(tabs[cur].trackpad); cpu_set_active(tabs[cur].cpu); }
	use_font(tabs[cur].fonti);
	clear_canvas();
	update_title();
}

static void close_tab(int i) {
	tab_t * t = &tabs[i];
	if(t->fd >= 0) close(t->fd);
	if(t->pid > 0 && !t->dead) { kill(-t->pid, SIGHUP); kill(-t->pid, SIGCONT); waitpid(t->pid, NULL, WNOHANG); }
	vterm_free(t->vt);
	free(t->sb);
	memmove(&tabs[i], &tabs[i + 1], (size_t)(ntabs - i - 1) * sizeof(tab_t));
	ntabs--;
	/* the callbacks hold tab pointers: re-point them after the move */
	for(int k = 0; k < ntabs; k++) {
		vterm_screen_set_callbacks(tabs[k].scr, &cbs, &tabs[k]);
		vterm_output_set_callback(tabs[k].vt, cb_output, &tabs[k]);
	}
	if(!ntabs) { shell_show(APP_HOME); return; }
	switch_to(cur >= ntabs ? ntabs - 1 : cur > i ? cur - 1 : cur);
}

bool term_new(const char * title, const char * cmd, const char * cwd, int trackpad, int fontreq, int cpu) {
	if(ntabs >= MAXTABS) { shell_toast("max %d tabs", MAXTABS); return false; }
	if(!use_font(fontreq >= 0 ? fontreq : def_font)) { shell_toast("no console font (font-terminus)"); return false; }
	tab_t * t = &tabs[ntabs];
	memset(t, 0, sizeof(*t));
	t->sb = malloc(sizeof(sbline_t) * SB_LINES);
	if(!t->sb) return false;
	snprintf(t->title, sizeof(t->title), "%s", title);
	t->is_app = cmd != NULL;
	t->fonti = fonti; t->rows = rows; t->cols = cols;
	t->trackpad = trackpad == OFN_POINTER ? OFN_ARROWS : trackpad;   /* no mouse in the terminal yet */
	t->cpu = cpu;
	t->cur_vis = true;
	t->vt = vterm_new(rows, cols);
	vterm_set_utf8(t->vt, 1);
	t->scr = vterm_obtain_screen(t->vt);
	VTermColor fg, bg;
	vterm_color_rgb(&fg, DEF_FG >> 16, DEF_FG >> 8 & 0xff, DEF_FG & 0xff);
	vterm_color_rgb(&bg, DEF_BG >> 16, DEF_BG >> 8 & 0xff, DEF_BG & 0xff);
	vterm_state_set_default_colors(vterm_obtain_state(t->vt), &fg, &bg);
	vterm_state_set_bold_highbright(vterm_obtain_state(t->vt), 1);   /* bold blue = bright blue, readable */
	vterm_screen_set_callbacks(t->scr, &cbs, t);
	vterm_screen_enable_altscreen(t->scr, 1);
	vterm_screen_reset(t->scr, 1);
	vterm_output_set_callback(t->vt, cb_output, t);

	struct winsize ws = {.ws_row = rows, .ws_col = cols};
	t->pid = forkpty(&t->fd, NULL, NULL, &ws);
	if(t->pid < 0) { vterm_free(t->vt); free(t->sb); shell_toast("forkpty: %s", strerror(errno)); return false; }
	if(t->pid == 0) {
		setenv("TERM", "xterm-256color", 1);
		const char * h = getenv("HOME");
		if(!(cwd && cwd[0] && chdir(cwd) == 0) && h && chdir(h)) {}
		signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGHUP, SIG_DFL); signal(SIGPIPE, SIG_DFL);
		if(cmd) execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		/* login shell (/etc/profile): bash when installed (its line editor handles UTF-8: Cyrillic typed
		 * through input.c shows as typed; the boot busybox's ash prints '?'), else sh */
		else if(!access("/bin/bash", X_OK)) { setenv("SHELL", "/bin/bash", 1); execl("/bin/bash", "-bash", (char *)NULL); }
		else execl("/bin/sh", "-sh", (char *)NULL);
		_exit(127);
	}
	fcntl(t->fd, F_SETFL, fcntl(t->fd, F_GETFL) | O_NONBLOCK);
	fcntl(t->fd, F_SETFD, FD_CLOEXEC);
	ntabs++;
	shell_show(APP_TERM);
	switch_to(ntabs - 1);
	return true;
}

void term_open(void) {
	if(ntabs) { shell_show(APP_TERM); switch_to(cur); }
	else term_new("sh", NULL, NULL, -1, -1, -1);
}

int term_count(void) { return ntabs; }

/* the tab term_new() just made runs a game (main.c: a shortcut in the Games folder) */
void term_mark_game(void) { if(ntabs) tabs[ntabs - 1].game = true; }

/* a call: games in tabs stop (a terminal game keeps running otherwise: Snake ends itself while the player
 * talks), and go on after it */
void term_pause_games(bool on) {
	static bool paused;
	if(on == paused) return;
	paused = on;
	for(int i = 0; i < ntabs; i++)
		if(tabs[i].game && tabs[i].pid > 0 && !tabs[i].dead) kill(-tabs[i].pid, on ? SIGSTOP : SIGCONT);
}
int term_current(void) { return cur; }
const char * term_title(int i) { return i >= 0 && i < ntabs ? tabs[i].title : ""; }
/* the switcher (task.c): this tab on the screen */
void term_open_tab(int i) {
	if(i < 0 || i >= ntabs) return;
	shell_show(APP_TERM);
	switch_to(i);
}

/* ---------- io ---------- */
int term_pollfds(struct pollfd * p, int max) {
	int n = 0;
	for(int i = 0; i < ntabs && n < max; i++)
		if(tabs[i].fd >= 0) p[n++] = (struct pollfd){.fd = tabs[i].fd, .events = POLLIN};
	return n;
}

static void child_gone(int i) {
	tab_t * t = &tabs[i];
	int st = 0;
	close(t->fd);
	t->fd = -1;
	waitpid(t->pid, &st, 0);
	t->dead = true;
	int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	if(!t->is_app || code == 0) { close_tab(i); return; }   /* `exit` in a shell, or the app finished */
	char m[96];
	int n = snprintf(m, sizeof(m), "\r\n\033[7m[%s: exit %d, any key closes]\033[0m", t->title, code);
	vterm_input_write(t->vt, m, (size_t)n);
	if(i == cur) update_title();
}

void term_io(void) {
	char b[4096];
	for(int i = 0; i < ntabs; i++) {
		tab_t * t = &tabs[i];
		for(int k = 0; k < 16 && t->fd >= 0; k++) {   /* at most 64 KB per tab per pass: stay responsive */
			ssize_t n = read(t->fd, b, sizeof(b));
			if(n > 0) { vterm_input_write(t->vt, b, (size_t)n); continue; }
			if(n < 0 && (errno == EAGAIN || errno == EINTR)) break;
			child_gone(i);     /* EOF / EIO: the child closed the pty */
			i = -1;            /* tabs may have moved */
			break;
		}
		if(i < 0) continue;
	}
	render();
}

/* ---------- ui ---------- */
static void update_title(void) {
	if(!visible || !ntabs) return;
	tab_t * t = &tabs[cur];
	char s[96];
	int n = snprintf(s, sizeof(s), LV_SYMBOL_KEYBOARD " %d/%d %s", cur + 1, ntabs, t->title);
	if(t->scroll) snprintf(s + n, sizeof(s) - n, "  " LV_SYMBOL_UP "%d", t->scroll);
	else if(t->dead) snprintf(s + n, sizeof(s) - n, "  (exited)");
	status_set_title(s);
}

static void scroll_by(int d) {
	tab_t * t = &tabs[cur];
	int s = t->scroll + d;
	if(s < 0) s = 0;
	if(s > t->sb_n) s = t->sb_n;
	if(s != t->scroll) { t->scroll = s; mark_all(); update_title(); }
}

static void on_menu(int i) {
	switch(i) {
	case 0: term_new("sh", NULL, NULL, -1, -1, -1); break;
	case 1: close_tab(cur); break;
	case 2: switch_to(cur + 1); break;
	case 3:   /* this tab's font; also the default for new tabs */
		if(use_font((fonti + 1) % NFONTS)) {
			resize_tab(&tabs[cur]);
			def_font = fonti;
			conf_font(true);
			clear_canvas();
			shell_toast("font %s: %dx%d", fontname[fonti], cols, rows);
		}
		break;
	case 4: shell_show(APP_HOME); break;
	}
}

static void term_put(const char * u) {
	if(!ntabs || tabs[cur].dead) return;
	/* one UTF-8 character -> its code point for libvterm (which writes UTF-8 to the pty) */
	const unsigned char * s = (const unsigned char *)u;
	uint32_t c = *s++;
	int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if(more) c &= 0x3f >> more;
	while(more-- && (*s & 0xc0) == 0x80) c = c << 6 | (*s++ & 0x3f);
	if(tabs[cur].scroll) { tabs[cur].scroll = 0; mark_all(); update_title(); }
	vterm_keyboard_unichar(tabs[cur].vt, c, VTERM_MOD_NONE);
}
static void term_back(void) { if(ntabs && !tabs[cur].dead) vterm_keyboard_key(tabs[cur].vt, VTERM_KEY_BACKSPACE, VTERM_MOD_NONE); }
static const input_field_t term_field = {term_put, term_back, false};

void term_key(const kev_t * ev) {
	if(!ntabs) return;
	tab_t * t = &tabs[cur];
	if(!t->dead && ev->code != K_MENU && ev->code != K_CLOSE && input_key(ev, &term_field)) return;
	if(ev->code == K_MENU) {
		static char fl[40];
		snprintf(fl, sizeof(fl), LV_SYMBOL_SETTINGS "  &Font: %s", fontname[fonti]);
		const char * m[] = {LV_SYMBOL_PLUS "  &New tab", LV_SYMBOL_CLOSE "  &Close tab",
		                    LV_SYMBOL_RIGHT "  Ne&xt tab", fl, LV_SYMBOL_HOME "  &Home"};
		menu_open(m, 5, on_menu);
		return;
	}
	if(t->dead || ev->code == K_CLOSE) { close_tab(cur); return; }
	if(ev->mods & MOD_SHIFT) {
		switch(ev->code) {
		case LV_KEY_UP: scroll_by(1); return;
		case LV_KEY_DOWN: scroll_by(-1); return;
		case K_PGUP: scroll_by(rows - 1); return;
		case K_PGDN: scroll_by(-(rows - 1)); return;
		case LV_KEY_LEFT: switch_to(cur - 1); return;
		case LV_KEY_RIGHT: switch_to(cur + 1); return;
		}
	}
	if(t->scroll) { t->scroll = 0; mark_all(); update_title(); }
	VTermModifier m = VTERM_MOD_NONE;
	if(ev->mods & MOD_CTRL) m |= VTERM_MOD_CTRL;
	if(ev->mods & MOD_ALT) m |= VTERM_MOD_ALT;
	VTermKey k = VTERM_KEY_NONE;
	switch(ev->code) {
	case LV_KEY_ENTER: k = VTERM_KEY_ENTER; break;
	case '\t': k = VTERM_KEY_TAB; break;
	case LV_KEY_BACKSPACE: k = VTERM_KEY_BACKSPACE; break;
	case LV_KEY_ESC: k = VTERM_KEY_ESCAPE; break;
	case LV_KEY_DEL: k = VTERM_KEY_DEL; break;
	case LV_KEY_UP: k = VTERM_KEY_UP; break;
	case LV_KEY_DOWN: k = VTERM_KEY_DOWN; break;
	case LV_KEY_LEFT: k = VTERM_KEY_LEFT; break;
	case LV_KEY_RIGHT: k = VTERM_KEY_RIGHT; break;
	case LV_KEY_HOME: k = VTERM_KEY_HOME; break;
	case LV_KEY_END: k = VTERM_KEY_END; break;
	case K_PGUP: k = VTERM_KEY_PAGEUP; break;
	case K_PGDN: k = VTERM_KEY_PAGEDOWN; break;
	}
	if(ev->code >= K_F1 && ev->code < K_F1 + 8) k = VTERM_KEY_FUNCTION(ev->code - K_F1 + 1);
	if(ev->mods & MOD_SHIFT) m |= VTERM_MOD_SHIFT;
	if(k != VTERM_KEY_NONE) vterm_keyboard_key(t->vt, k, m);
	else if(ev->code >= ' ' && ev->code < 0xE000) vterm_keyboard_unichar(t->vt, ev->code, m);
}

void term_show(bool on) {
	if(visible && !on) input_cancel();
	visible = on;
	lv_obj_set_hidden(canvas, !on);
	if(on) { mark_all(); update_title(); shell_hint(NULL); if(ntabs) { ofn_set_active(tabs[cur].trackpad); cpu_set_active(tabs[cur].cpu); } }
}

void term_init(lv_obj_t * scr) {
	conf_font(false);
	buf = malloc((size_t)TW * TH * 4);
	canvas = lv_canvas_create(scr);
	lv_canvas_set_buffer(canvas, buf, TW, TH, LV_COLOR_FORMAT_XRGB8888);
	lv_obj_set_pos(canvas, 0, BAR_H);
	lv_obj_set_hidden(canvas, true);
	use_font(def_font);
	clear_canvas();
}
