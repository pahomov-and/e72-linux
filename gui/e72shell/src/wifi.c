/* SPDX-License-Identifier: MIT */
/* Wi-Fi manager: talks to wpa_supplicant over its control socket (the wpa_cli
 * protocol: unix datagrams to /run/wpa_supplicant/wlan0), keeps any number of
 * saved networks in /etc/wpa_supplicant/wpa_supplicant.conf (on the card) via
 * SAVE_CONFIG, starts udhcpc on CTRL-EVENT-CONNECTED and ntpd once the clock is
 * still 1970 with an address.
 *
 * The event socket stays attached while the shell runs (not only while the app
 * is open), so DHCP / wrong-password handling work from the terminal as well. */
#include "shell.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CONF "/etc/wpa_supplicant/wpa_supplicant.conf"
#define CTRL_DIR "/run/wpa_supplicant"
#define CTRL CTRL_DIR "/wlan0"
#define MAXNET 40

typedef struct {
	char ssid[33];        /* raw bytes (utf-8 usually), NUL-terminated */
	int ssid_len;
	int dbm;              /* -999 = not in range */
	int id;               /* saved network id, -1 = not saved */
	bool secure, sae_only, wep, current, disabled;
} net_t;

static int ctl = -1, mon = -1;
static net_t nets[MAXNET];
static int nnets, sel;
static lv_obj_t * box, * head, * list, * pwbox, * pwta, * pwlabel;
static bool visible, scanning;
static int pending_id = -1;
static int retry_id = -1;      /* the network the password dialog re-asks for */      /* a network added just now: removed again on a wrong password */
static char cur_ssid[33], cur_ip[20];
static char state[24];
static bool ntp_started;
static int rssi = -100;          /* SIGNAL_POLL every 3 s while associated */
static bool associated;
static uint32_t last_check;

/* ---------- control socket ---------- */
static int open_sock(int n) {
	int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if(s < 0) return -1;
	struct sockaddr_un l = {.sun_family = AF_UNIX}, d = {.sun_family = AF_UNIX};
	snprintf(l.sun_path, sizeof(l.sun_path), "/tmp/e72shell-wpa-%d-%d", (int)getpid(), n);
	unlink(l.sun_path);
	snprintf(d.sun_path, sizeof(d.sun_path), CTRL);
	if(bind(s, (struct sockaddr *)&l, sizeof(l)) || connect(s, (struct sockaddr *)&d, sizeof(d))) {
		close(s); unlink(l.sun_path); return -1;
	}
	return s;
}

static void close_socks(void) {
	char p[64];
	if(ctl >= 0) { close(ctl); snprintf(p, sizeof(p), "/tmp/e72shell-wpa-%d-0", (int)getpid()); unlink(p); }
	if(mon >= 0) { close(mon); snprintf(p, sizeof(p), "/tmp/e72shell-wpa-%d-1", (int)getpid()); unlink(p); }
	ctl = mon = -1;
}

/* one request, the reply in r (NUL-terminated); -1 = no wpa_supplicant */
static int cmd(const char * c, char * r, size_t n) {
	if(ctl < 0) return -1;
	if(send(ctl, c, strlen(c), 0) < 0) { close_socks(); return -1; }
	struct pollfd p = {.fd = ctl, .events = POLLIN};
	for(;;) {
		if(poll(&p, 1, 3000) <= 0) return -1;
		ssize_t k = recv(ctl, r, n - 1, 0);
		if(k < 0) return -1;
		r[k] = 0;
		if(r[0] == '<') continue;            /* an event: not ours */
		return (int)k;
	}
}
static bool cmd_ok(const char * c) {
	char r[64];
	return cmd(c, r, sizeof(r)) > 0 && !strncmp(r, "OK", 2);
}

static bool connect_ctrl(void) {
	if(ctl >= 0) return true;
	ctl = open_sock(0);
	mon = open_sock(1);
	if(ctl < 0 || mon < 0) { close_socks(); return false; }
	char r[16];
	send(mon, "ATTACH", 6, 0);
	struct pollfd p = {.fd = mon, .events = POLLIN};
	if(poll(&p, 1, 2000) <= 0 || recv(mon, r, sizeof(r), 0) <= 0) { close_socks(); return false; }
	return true;
}

/* ---------- helpers ---------- */
static int run(const char * sh) { return system(sh); }

/* wpa_supplicant's printf_encode: \xNN \\ \" \n ... -> bytes */
static int unescape(const char * s, char * o, int max) {
	int n = 0;
	while(*s && *s != '\t' && *s != '\n' && n < max) {
		if(*s == '\\' && s[1] == 'x' && s[2] && s[3]) {
			char h[3] = {s[2], s[3], 0};
			o[n++] = (char)strtol(h, NULL, 16); s += 4;
		} else if(*s == '\\' && s[1]) {
			char c = s[1];
			o[n++] = c == 'n' ? '\n' : c == 'r' ? '\r' : c == 't' ? '\t' : c == 'e' ? 27 : c;
			s += 2;
		} else o[n++] = *s++;
	}
	o[n] = 0;
	return n;
}

static void hex(const char * b, int n, char * o) {
	for(int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", (unsigned char)b[i]);
	o[2 * n] = 0;
}

static bool udhcpc_pid(pid_t * out) {
	DIR * d = opendir("/proc");
	struct dirent * e;
	bool found = false;
	while(d && !found && (e = readdir(d))) {
		if(e->d_name[0] < '0' || e->d_name[0] > '9') continue;
		char p[64], b[256];
		snprintf(p, sizeof(p), "/proc/%s/cmdline", e->d_name);
		FILE * f = fopen(p, "r");
		if(!f) continue;
		size_t k = fread(b, 1, sizeof(b) - 1, f);
		fclose(f);
		for(size_t i = 0; i < k; i++) if(!b[i]) b[i] = ' ';
		b[k] = 0;
		if(strstr(b, "udhcpc") && strstr(b, "wlan0")) { *out = atoi(e->d_name); found = true; }
	}
	if(d) closedir(d);
	return found;
}

static void dhcp_kick(void) {
	pid_t p;
	if(udhcpc_pid(&p)) kill(p, SIGUSR1);   /* renew on the new network */
	else run("udhcpc -i wlan0 -b -S -t 5 -T 3 -A 10 -s /usr/share/udhcpc/default.script >/dev/null 2>&1");
}

/* the conf needs the control socket and update_config (the `wifi` script writes
 * a bare one-network file): put them in front, keep the rest */
static void ensure_conf(void) {
	FILE * f = fopen(CONF, "r");
	char * old = NULL;
	size_t n = 0;
	if(f) {
		fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
		old = calloc(1, (size_t)sz + 1);
		n = fread(old, 1, (size_t)sz, f);
		fclose(f);
	}
	if(old && strstr(old, "ctrl_interface=") && strstr(old, "update_config=1")) { free(old); return; }
	mkdir("/etc/wpa_supplicant", 0700);
	mode_t um = umask(077);
	f = fopen(CONF ".tmp", "w");
	umask(um);
	if(!f) { free(old); return; }
	fprintf(f, "ctrl_interface=" CTRL_DIR "\nupdate_config=1\n");
	if(old) {
		/* drop old copies of these two lines */
		for(char * l = strtok(old, "\n"); l; l = strtok(NULL, "\n"))
			if(strncmp(l, "ctrl_interface=", 15) && strncmp(l, "update_config=", 14)) fprintf(f, "%s\n", l);
	}
	fclose(f);
	rename(CONF ".tmp", CONF);
	free(old);
	(void)n;
}

static bool wifi_on(void) {
	if(access("/sys/class/net/wlan0", F_OK)) { shell_toast("no wlan0 (firmware?)"); return false; }
	ensure_conf();
	run("[ -r /etc/e5-wlan-mac ] && ! ip link show wlan0 | grep -q UP && "
	    "ip link set wlan0 address \"$(cat /etc/e5-wlan-mac)\"; ip link set wlan0 up; "
	    "pidof wpa_supplicant >/dev/null || wpa_supplicant -B -i wlan0 -c " CONF " >/dev/null 2>&1");
	for(int i = 0; i < 20 && !connect_ctrl(); i++) usleep(100000);
	if(ctl < 0) { shell_toast("wpa_supplicant did not start"); return false; }
	cmd_ok("SCAN");
	scanning = true;
	return true;
}

static void wifi_off(void) {
	if(ctl >= 0) { char r[16]; cmd("TERMINATE", r, sizeof(r)); }
	close_socks();
	pid_t p;
	if(udhcpc_pid(&p)) kill(p, SIGTERM);
	run("ip addr flush dev wlan0 2>/dev/null; ip link set wlan0 down 2>/dev/null");
	cur_ssid[0] = cur_ip[0] = 0;
	snprintf(state, sizeof(state), "off");
}

/* ---------- data ---------- */
static net_t * find_net(const char * ssid, int len) {
	for(int i = 0; i < nnets; i++)
		if(nets[i].ssid_len == len && !memcmp(nets[i].ssid, ssid, (size_t)len)) return &nets[i];
	return NULL;
}

static void refresh(void) {
	static char r[8192];
	nnets = 0;
	cur_ssid[0] = cur_ip[0] = 0;
	if(ctl < 0 && !connect_ctrl()) { snprintf(state, sizeof(state), "off"); return; }
	if(cmd("STATUS", r, sizeof(r)) > 0) {
		state[0] = 0;
		for(char * l = strtok(r, "\n"); l; l = strtok(NULL, "\n")) {
			if(!strncmp(l, "wpa_state=", 10)) snprintf(state, sizeof(state), "%s", l + 10);
			else if(!strncmp(l, "ssid=", 5)) unescape(l + 5, cur_ssid, 32);
			else if(!strncmp(l, "ip_address=", 11)) snprintf(cur_ip, sizeof(cur_ip), "%s", l + 11);
		}
	}
	/* scan results: bssid freq signal flags ssid */
	if(cmd("SCAN_RESULTS", r, sizeof(r)) > 0) {
		char * save;
		strtok_r(r, "\n", &save);                       /* header */
		for(char * l; (l = strtok_r(NULL, "\n", &save)) && nnets < MAXNET;) {
			char * f[5] = {0};
			int k = 0;
			for(char * p = l; k < 5; k++) { f[k] = p; p = strchr(p, '\t'); if(!p) { k++; break; } *p++ = 0; }
			if(k < 5 || !f[4][0]) continue;               /* hidden: no name */
			char ssid[33];
			int len = unescape(f[4], ssid, 32);
			int dbm = atoi(f[2]);
			net_t * n = find_net(ssid, len);
			if(n) { if(dbm > n->dbm) n->dbm = dbm; continue; }
			n = &nets[nnets++];
			memset(n, 0, sizeof(*n));
			memcpy(n->ssid, ssid, (size_t)len + 1); n->ssid_len = len;
			n->dbm = dbm; n->id = -1;
			n->secure = strstr(f[3], "WPA") || strstr(f[3], "RSN") || strstr(f[3], "WEP");
			n->wep = strstr(f[3], "WEP") != NULL;
			n->sae_only = strstr(f[3], "SAE") && !strstr(f[3], "PSK");
		}
	}
	/* saved: id ssid bssid flags */
	if(cmd("LIST_NETWORKS", r, sizeof(r)) > 0) {
		char * save;
		strtok_r(r, "\n", &save);
		for(char * l; (l = strtok_r(NULL, "\n", &save));) {
			char * t1 = strchr(l, '\t');
			if(!t1) continue;
			char ssid[33];
			int len = unescape(t1 + 1, ssid, 32);
			char * t3 = strrchr(l, '\t');
			net_t * n = find_net(ssid, len);
			if(!n && nnets < MAXNET) {
				n = &nets[nnets++];
				memset(n, 0, sizeof(*n));
				memcpy(n->ssid, ssid, (size_t)len + 1); n->ssid_len = len;
				n->dbm = -999; n->secure = true;
			}
			if(!n) continue;
			n->id = atoi(l);
			n->current = t3 && strstr(t3, "CURRENT");
			n->disabled = t3 && strstr(t3, "DISABLED");
		}
	}
	/* current first, then by signal, out-of-range saved last */
	for(int i = 1; i < nnets; i++)
		for(int j = i; j > 0; j--) {
			net_t * a = &nets[j - 1], * b = &nets[j];
			int ka = a->current ? 1000 : a->dbm, kb = b->current ? 1000 : b->dbm;
			if(kb <= ka) break;
			net_t t = *a; *a = *b; *b = t;
		}
}

/* ---------- ui ---------- */
static int bars(int dbm) { return dbm <= -999 ? 0 : dbm > -55 ? 4 : dbm > -65 ? 3 : dbm > -75 ? 2 : 1; }

static void draw(void) {
	if(!visible) return;
	if(!strcmp(state, "off") || ctl < 0)
		lv_label_set_text_fmt(head, LV_SYMBOL_WIFI "  %s", _("Wi-Fi is off   (Enter: turn on)"));
	else if(!strcmp(state, "COMPLETED"))
		lv_label_set_text_fmt(head, LV_SYMBOL_OK "  %s   %s", cur_ssid, cur_ip[0] ? cur_ip : _("getting address..."));
	else if(scanning)
		lv_label_set_text_fmt(head, LV_SYMBOL_REFRESH "  %s", _("scanning..."));
	else
		lv_label_set_text_fmt(head, LV_SYMBOL_WIFI "  %s (%s)", _("not connected"), state);
	lv_obj_clean(list);
	if(sel >= nnets) sel = nnets ? nnets - 1 : 0;
	for(int i = 0; i < nnets; i++) {
		net_t * n = &nets[i];
		lv_obj_t * row = lv_obj_create(list);
		lv_obj_remove_style_all(row);
		lv_obj_set_size(row, LV_PCT(100), 22);
		lv_obj_set_style_radius(row, 4, 0);
		lv_obj_set_style_pad_hor(row, 4, 0);
		lv_obj_set_style_bg_color(row, C_ACCENT, 0);
		lv_obj_set_style_bg_opa(row, i == sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
		lv_obj_set_scrollable(row, false);
		lv_obj_t * l = lv_label_create(row);
		lv_obj_set_width(l, 200);
		lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
		lv_label_set_text_fmt(l, "%s%s", n->current ? LV_SYMBOL_OK " " : "", n->ssid);
		if(n->dbm <= -999) lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
		lv_obj_t * t = lv_label_create(row);
		lv_obj_set_style_text_font(t, font_12, 0);
		lv_obj_set_style_text_color(t, i == sel ? C_TEXT : C_DIM, 0);
		lv_label_set_text_fmt(t, "%s%s%s", n->id >= 0 ? _("saved") : "", n->id >= 0 ? " " : "", n->wep ? "WEP" : n->secure ? "WPA" : _("open"));
		lv_obj_align(t, LV_ALIGN_RIGHT_MID, -24, 0);
		int b = bars(n->dbm);
		for(int k = 0; k < 4; k++) {
			lv_obj_t * r = lv_obj_create(row);
			lv_obj_remove_style_all(r);
			lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
			lv_obj_set_style_bg_color(r, k < b ? C_TEXT : lv_color_hex(0x3a434c), 0);
			lv_obj_set_size(r, 3, 3 + 3 * k);
			lv_obj_align(r, LV_ALIGN_RIGHT_MID, -(12 - 4 * k), 6 - (3 + 3 * k) / 2 - 1);
		}
		if(i == sel) lv_obj_scroll_to_view(row, LV_ANIM_OFF);
	}
	if(!nnets && ctl >= 0) {
		lv_obj_t * l = lv_label_create(list);
		lv_obj_set_style_text_color(l, C_DIM, 0);
		lv_label_set_text(l, scanning ? _("looking for networks...") : _("no networks (r: scan again)"));
	}
}

static void reload(void) { refresh(); draw(); }

/* ---------- password dialog ---------- */
static net_t pw_net;

static void pw_close(void) { input_cancel(); lv_obj_delete(pwbox); pwbox = NULL; shell_hint(WIFI_HINT); }

static void pw_open(const net_t * n) {
	pw_net = *n;
	kbd_clear_sticky();
	pwbox = lv_obj_create(lv_layer_top());
	lv_obj_set_size(pwbox, 300, 110);
	lv_obj_align(pwbox, LV_ALIGN_TOP_MID, 0, BAR_H + 10);
	lv_obj_set_style_bg_color(pwbox, C_BAR, 0);
	lv_obj_set_style_border_color(pwbox, C_ACCENT, 0);
	lv_obj_set_style_text_color(pwbox, C_TEXT, 0);
	lv_obj_set_style_pad_all(pwbox, 8, 0);
	lv_obj_set_scrollable(pwbox, false);
	pwlabel = lv_label_create(pwbox);
	lv_label_set_long_mode(pwlabel, LV_LABEL_LONG_MODE_DOTS);
	lv_obj_set_width(pwlabel, 280);
	lv_label_set_text_fmt(pwlabel, _("Password for %s"), n->ssid);
	pwta = lv_textarea_create(pwbox);
	lv_textarea_set_one_line(pwta, true);
	lv_textarea_set_password_mode(pwta, true);
	lv_textarea_set_max_length(pwta, 63);
	lv_obj_set_width(pwta, 280);
	lv_obj_align(pwta, LV_ALIGN_TOP_LEFT, 0, 22);
	lv_obj_add_state(pwta, LV_STATE_FOCUSED);   /* shows the cursor */
	lv_obj_t * h = lv_label_create(pwbox);
	lv_obj_set_style_text_color(h, C_DIM, 0);
	lv_obj_set_style_text_font(h, font_12, 0);
	lv_label_set_text(h, _("Enter: connect   Call: show/hide   Esc: cancel"));
	lv_obj_align(h, LV_ALIGN_BOTTOM_LEFT, 0, 0);
	shell_hint("type the password (8-63 characters)");
}

/* wpa_passphrase <ssid> <password> -> the 64 hex digit psk (no shell: argv) */
static bool psk_hash(const net_t * n, const char * pw, char * out) {
	int pfd[2];
	if(pipe(pfd)) return false;
	pid_t pid = fork();
	if(pid == 0) {
		dup2(pfd[1], 1); close(pfd[0]);
		execlp("wpa_passphrase", "wpa_passphrase", n->ssid, pw, (char *)NULL);
		_exit(127);
	}
	close(pfd[1]);
	char b[512];
	ssize_t k = 0, r;
	while(k < (ssize_t)sizeof(b) - 1 && (r = read(pfd[0], b + k, sizeof(b) - 1 - k)) > 0) k += r;
	close(pfd[0]);
	b[k > 0 ? k : 0] = 0;
	if(pid > 0) waitpid(pid, NULL, 0);
	for(char * l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) {
		while(*l == ' ' || *l == '\t') l++;
		if(!strncmp(l, "psk=", 4) && strlen(l + 4) == 64) { memcpy(out, l + 4, 65); return true; }
	}
	return false;
}

static void connect_new(const net_t * n, const char * pw) {
	char r[64], c[200], h[70];
	if(cmd("ADD_NETWORK", r, sizeof(r)) <= 0) { shell_toast("wpa_supplicant: no reply"); return; }
	int id = atoi(r);
	hex(n->ssid, n->ssid_len, h);
	snprintf(c, sizeof(c), "SET_NETWORK %d ssid %s", id, h);
	bool ok = cmd_ok(c);
	if(!n->secure) { snprintf(c, sizeof(c), "SET_NETWORK %d key_mgmt NONE", id); ok = ok && cmd_ok(c); }
	else {
		if(n->sae_only) {
			snprintf(c, sizeof(c), "SET_NETWORK %d key_mgmt SAE", id); ok = ok && cmd_ok(c);
			snprintf(c, sizeof(c), "SET_NETWORK %d ieee80211w 2", id); ok = ok && cmd_ok(c);
			snprintf(c, sizeof(c), "SET_NETWORK %d sae_password \"%s\"", id, pw);
		} else {
			/* store the PBKDF2 hash, not the password: the conf is on the FAT card */
			char k[65] = "";
			if(psk_hash(n, pw, k)) snprintf(c, sizeof(c), "SET_NETWORK %d psk %s", id, k);
			else snprintf(c, sizeof(c), "SET_NETWORK %d psk \"%s\"", id, pw);
		}
		ok = ok && cmd_ok(c);
	}
	if(n->dbm <= -999) { snprintf(c, sizeof(c), "SET_NETWORK %d scan_ssid 1", id); cmd_ok(c); } /* hidden */
	if(!ok) {
		snprintf(c, sizeof(c), "REMOVE_NETWORK %d", id); cmd_ok(c);
		shell_toast("rejected (password 8-63 chars?)");
		return;
	}
	pending_id = id;
	snprintf(c, sizeof(c), "SELECT_NETWORK %d", id);
	cmd_ok(c);
	shell_toast("connecting to %s...", n->ssid);
	reload();
}

static void pw_put(const char * u) { lv_textarea_add_text(pwta, u); }
static void pw_back(void) { lv_textarea_delete_char(pwta); }
static const input_field_t pw_field = {pw_put, pw_back, true};

static void pw_key(const kev_t * ev) {
	if(ev->code != '\t' && input_key(ev, &pw_field)) return;
	switch(ev->code) {
	case LV_KEY_ESC:
		pw_close();
		if(retry_id >= 0) {
			char c[40];
			snprintf(c, sizeof(c), "REMOVE_NETWORK %d", retry_id);
			cmd_ok(c);
			cmd_ok("ENABLE_NETWORK all");
			retry_id = pending_id = -1;
			reload();
		}
		return;
	case '\t': lv_textarea_set_password_mode(pwta, !lv_textarea_get_password_mode(pwta)); return;
	case LV_KEY_BACKSPACE: lv_textarea_delete_char(pwta); return;
	case LV_KEY_DEL: lv_textarea_delete_char_forward(pwta); return;
	case LV_KEY_LEFT: lv_textarea_cursor_left(pwta); return;
	case LV_KEY_RIGHT: lv_textarea_cursor_right(pwta); return;
	case LV_KEY_ENTER: {
		const char * pw = lv_textarea_get_text(pwta);
		size_t n = strlen(pw);
		if(n < 8 || n > 63) { shell_toast("WPA password: 8-63 characters"); return; }
		if(strchr(pw, '"')) { shell_toast("\" in a password: not supported yet"); return; }
		char p[64];
		snprintf(p, sizeof(p), "%s", pw);
		pw_close();
		if(retry_id >= 0) {   /* drop the failed entry, add it again with the new password */
			char c[40];
			snprintf(c, sizeof(c), "REMOVE_NETWORK %d", retry_id);
			cmd_ok(c);
			retry_id = pending_id = -1;
		}
		connect_new(&pw_net, p);
		return;
	}
	}
	if(ev->code >= ' ' && ev->code < 127) {
		char s[2] = {(char)ev->code, 0};
		lv_textarea_add_text(pwta, s);
	}
}

/* ---------- actions ---------- */
static void do_connect(void) {
	if(!nnets) return;
	net_t * n = &nets[sel];
	char c[64];
	if(n->current) { shell_toast("already connected"); return; }
	if(n->id >= 0) {
		snprintf(c, sizeof(c), "SELECT_NETWORK %d", n->id);
		cmd_ok(c);
		shell_toast("connecting to %s...", n->ssid);
		reload();
	} else if(n->wep) shell_toast("WEP: not supported");
	else if(n->secure) pw_open(n);
	else connect_new(n, "");
}

static void do_forget(void) {
	if(!nnets || nets[sel].id < 0) { shell_toast("not a saved network"); return; }
	char c[64];
	snprintf(c, sizeof(c), "REMOVE_NETWORK %d", nets[sel].id);
	cmd_ok(c);
	cmd_ok("SAVE_CONFIG");
	shell_toast("forgot %s", nets[sel].ssid);
	reload();
}

static void do_details(void) {
	static char r[2048];
	char s[400] = "";
	if(cmd("STATUS", r, sizeof(r)) <= 0) { shell_toast("Wi-Fi is off"); return; }
	char ssid[33] = "", bssid[20] = "", freq[8] = "", ip[20] = "-", mac[20] = "";
	for(char * l = strtok(r, "\n"); l; l = strtok(NULL, "\n")) {
		if(!strncmp(l, "ssid=", 5)) unescape(l + 5, ssid, 32);
		else if(!strncmp(l, "bssid=", 6)) snprintf(bssid, sizeof(bssid), "%s", l + 6);
		else if(!strncmp(l, "freq=", 5)) snprintf(freq, sizeof(freq), "%s", l + 5);
		else if(!strncmp(l, "ip_address=", 11)) snprintf(ip, sizeof(ip), "%s", l + 11);
		else if(!strncmp(l, "address=", 8)) snprintf(mac, sizeof(mac), "%s", l + 8);
	}
	int rssi = 0;
	if(cmd("SIGNAL_POLL", r, sizeof(r)) > 0) { char * p = strstr(r, "RSSI="); if(p) rssi = atoi(p + 5); }
	if(ssid[0]) snprintf(s, sizeof(s), "%s\nIP %s   %d dBm   %s MHz\nAP %s\nme %s", ssid, ip, rssi, freq, bssid, mac);
	else snprintf(s, sizeof(s), "%s\nme %s", _("not connected"), mac);
	shell_toast("%s", s);
}

static void on_menu(int i) {
	switch(i) {
	case 0: do_connect(); break;
	case 1: if(cmd_ok("SCAN")) { scanning = true; draw(); } break;
	case 2: do_forget(); break;
	case 3: do_details(); break;
	case 4: if(ctl >= 0) wifi_off(); else wifi_on(); reload(); break;
	case 5: shell_show(APP_HOME); break;
	}
}

void wifi_key(const kev_t * ev) {
	if(pwbox) { pw_key(ev); return; }
	if(ev->code == K_MENU) {
		const char * m[] = {LV_SYMBOL_OK "  &Connect", LV_SYMBOL_REFRESH "  &Rescan", LV_SYMBOL_TRASH "  &Forget",
		                    LV_SYMBOL_LIST "  &Details", ctl >= 0 ? LV_SYMBOL_POWER "  Wi-Fi &off" : LV_SYMBOL_POWER "  Wi-Fi &on",
		                    LV_SYMBOL_HOME "  &Home"};
		menu_open(m, 6, on_menu);
		return;
	}
	switch(ev->code) {
	case LV_KEY_UP: if(sel > 0) { sel--; draw(); } return;
	case LV_KEY_DOWN: if(sel + 1 < nnets) { sel++; draw(); } return;
	case LV_KEY_ENTER: if(ctl < 0) { wifi_on(); reload(); } else do_connect(); return;
	case LV_KEY_ESC: shell_back(); return;
	case LV_KEY_DEL: do_forget(); return;
	case '\t': do_details(); return;
	case 'r': if(cmd_ok("SCAN")) { scanning = true; draw(); } return;
	}
}

/* for the status bar: -1 no wpa_supplicant, 0 not associated, 1 associated; *dbm */
int wifi_signal(int * dbm) {
	*dbm = rssi;
	return ctl < 0 ? -1 : associated ? 1 : 0;
}

/* ---------- events ---------- */
int wifi_pollfd(struct pollfd * p) {
	if(mon < 0) return 0;
	*p = (struct pollfd){.fd = mon, .events = POLLIN};
	return 1;
}

static void on_event(const char * e) {
	fprintf(stderr, "wpa: %s\n", e);
	if(strstr(e, "CTRL-EVENT-SCAN-RESULTS")) { scanning = false; if(visible) reload(); }
	else if(strstr(e, "CTRL-EVENT-CONNECTED")) {
		dhcp_kick();
		if(pending_id >= 0) cmd_ok("ENABLE_NETWORK all");   /* the new one works: others stay enabled */
		pending_id = -1;
		cmd_ok("SAVE_CONFIG");
		if(visible) reload();
	} else if(strstr(e, "CTRL-EVENT-SSID-TEMP-DISABLED") && strstr(e, "WRONG_KEY")) {
		/* also sent for a failed 4-way handshake on a flaky link: never delete
		 * anything here. a network added just now: ask for the password again
		 * (cancel = remove it) */
		if(pending_id >= 0) {
			char c[40];
			snprintf(c, sizeof(c), "DISABLE_NETWORK %d", pending_id);
			cmd_ok(c);
			shell_toast("wrong password?");
			if(visible && !pwbox) { refresh(); draw(); pw_open(&pw_net); retry_id = pending_id; }
		}
		if(visible && !pwbox) reload();
	} else if(strstr(e, "CTRL-EVENT-DISCONNECTED") || strstr(e, "CTRL-EVENT-TERMINATING")) {
		if(strstr(e, "TERMINATING")) close_socks();
		if(visible) reload();
	}
}

void wifi_io(void) {
	char b[512];
	for(int k = 0; mon >= 0 && k < 16; k++) {
		ssize_t n = recv(mon, b, sizeof(b) - 1, MSG_DONTWAIT);
		if(n <= 0) { if(n == 0 || (errno != EAGAIN && errno != EINTR)) close_socks(); break; }
		b[n] = 0;
		on_event(b);
	}
	/* every 3 s: attach when wpa_supplicant shows up (e.g. `wifi on` at boot);
	 * set the clock once there is an address; refresh the ip shown */
	uint32_t now = lv_tick_get();
	if(now - last_check < 3000) return;
	last_check = now;
	if(ctl < 0 && !access(CTRL, F_OK)) connect_ctrl();
	if(ctl < 0) return;
	char r[1024];
	bool ip = false;
	associated = false;
	if(cmd("STATUS", r, sizeof(r)) > 0) {
		ip = strstr(r, "ip_address=") != NULL;
		associated = strstr(r, "wpa_state=COMPLETED") != NULL;
		if(visible && ip && !cur_ip[0]) reload();
	}
	if(associated && cmd("SIGNAL_POLL", r, sizeof(r)) > 0) {
		char * p = strstr(r, "AVG_RSSI=");
		if(!p) p = strstr(r, "RSSI=");
		if(p) rssi = atoi(strchr(p, '=') + 1);
	}
	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	if(ip && tm.tm_year + 1900 < 2025 && !ntp_started) {
		ntp_started = true;
		run("(timeout 30 ntpd -n -q -p pool.ntp.org >/dev/null 2>&1 &)");
	}
}

/* Settings' Wi-Fi switch: on = wpa_supplicant runs (its control socket exists) */
bool wifi_powered(void) { return ctl >= 0 || !access(CTRL, F_OK); }
bool wifi_power(bool on) {
	if(on) return wifi_on();
	if(ctl < 0) connect_ctrl();   /* started by the boot, not by us: TERMINATE needs the socket */
	wifi_off();
	return true;
}

void wifi_show(bool on) {
	visible = on;
	lv_obj_set_hidden(box, !on);
	if(!on) return;
	status_set_title(LV_SYMBOL_WIFI " Wi-Fi");
	shell_hint(WIFI_HINT);
	if(ctl >= 0 || connect_ctrl()) { if(cmd_ok("SCAN")) scanning = true; }
	reload();
}

void wifi_init(lv_obj_t * parent) {
	box = lv_obj_create(parent);
	lv_obj_remove_style_all(box);
	lv_obj_set_size(box, SCR_W, SCR_H - BAR_H - HINT_H);
	lv_obj_set_hidden(box, true);
	lv_obj_set_scrollable(box, false);
	head = lv_label_create(box);
	lv_obj_set_size(head, SCR_W, 20);
	lv_obj_set_style_pad_left(head, 4, 0);
	lv_obj_set_style_pad_top(head, 2, 0);
	lv_obj_set_style_text_color(head, C_TEXT, 0);
	lv_label_set_long_mode(head, LV_LABEL_LONG_MODE_DOTS);
	list = lv_obj_create(box);
	lv_obj_remove_style_all(list);
	lv_obj_set_size(list, SCR_W, SCR_H - BAR_H - HINT_H - 22);
	lv_obj_set_pos(list, 0, 22);
	lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_hor(list, 2, 0);
	lv_obj_set_style_pad_row(list, 1, 0);
	lv_obj_set_style_text_color(list, C_TEXT, 0);
	connect_ctrl();
}
