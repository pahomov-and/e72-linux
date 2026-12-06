/* SPDX-License-Identifier: MIT */
/* Cellular state for the status bar, straight from the modem over Phonet (no forks).
 * The modem firmware runs under Linux in the e72rt runtime (3G boot, docs/mobile.md);
 * /run/e72-mobile/state exists only then. Every poll: read the replies to the previous
 * requests, then ask again (legacy NET resource 0x0a, as e72-mobile-boot.sh / pnping):
 *   NET_REG_STATUS_GET 0xe0 -> 0xe1, status byte [6]: 0 home, 1 roaming, else no service
 *   NET_RSSI_GET 0x0b 00 02 -> 0x0c, sub-block 0x04: signal %
 *   NET_RAT 0x36 -> 0x37, sub-block 0x2c: 1 GSM, 2 UMTS (the E72 firmware answers without it)
 *   GSS (0x32) selected RAT read 0x9c -> 0x01 9c .. sub-block 0x0b: 1 GSM only, 2 UMTS only (fallback) */
#include "shell.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/phonet.h>

#ifndef AF_PHONET
#define AF_PHONET 35
#endif
#define NET_RES 0x0a

static int fd = -1;
static int reg = -1, pct = -1, rat = 0, sel = 0, missed;
static unsigned char tid = 0x60;

static int sub_byte(const unsigned char * m, int n, int sb, int first) {
	/* sub-blocks from byte 4: id, len, data... */
	for(int i = first; i + 2 < n;) {
		int len = m[i + 1];
		if(m[i] == sb && i + 2 < n) return m[i + 2];
		if(len < 2) break;
		i += len;
	}
	return -1;
}

static void open_sock(void) {
	fd = socket(AF_PHONET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, PN_PROTO_PHONET);
	if(fd < 0) return;
	struct sockaddr_pn local = {.spn_family = AF_PHONET, .spn_dev = 0x6c, .spn_obj = 0};
	if(bind(fd, (struct sockaddr *)&local, sizeof(local))) { close(fd); fd = -1; }
}

static void send_req(int res, const unsigned char * body, size_t n) {
	unsigned char m[8];
	m[0] = tid++;
	memcpy(m + 1, body, n);
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = 0, .spn_resource = (unsigned char)res};
	if(sendto(fd, m, n + 1, 0, (struct sockaddr *)&to, sizeof(to)) < 0 && errno != EAGAIN) {
		close(fd); fd = -1;   /* phonet0 down or no address yet: retry next poll */
	}
}

/* mobile data (utils/e72-gprsd.c, /run/e72-gprsd.state): 2 = connected, 1 = connecting or waiting to
 * retry, 0 = off / no daemon / no modem / no network; -1 = the modem's SIM link is lost
 * (/run/e72-mobile/sim-stalled from e72rt, cell/0021: reboot); -2 = radio off (flight mode) */
int cell_data(void) {
	char st[24] = "";
	if(!access("/run/e72-mobile/sim-stalled", F_OK)) return -1;
	FILE * f = fopen("/run/e72-gprsd.state", "r");
	if(!f) return 0;
	if(!fgets(st, sizeof(st), f)) st[0] = 0;
	fclose(f);
	if(!strncmp(st, "on ", 3)) return 2;
	if(!strncmp(st, "radio-off", 9)) return -2;
	if(!strncmp(st, "connecting", 10) || !strncmp(st, "retry", 5)) return 1;
	return 0;
}

/* -1 = no modem runtime (hide); 0 = runtime, no service; 1 = registered */
int cell_poll(int * signal, int * gen) {
	char st[24] = "";
	FILE * f = fopen("/run/e72-mobile/state", "r");
	if(!f) { if(fd >= 0) { close(fd); fd = -1; } return -1; }
	if(!fgets(st, sizeof(st), f)) st[0] = 0;
	fclose(f);
	if(!strncmp(st, "stopped", 7) || !strncmp(st, "unavailable", 11) || !strncmp(st, "no-imei", 7) ||
	   !strncmp(st, "bad-imei", 8) || !strncmp(st, "too-late", 8)) {
		*signal = 0; *gen = 0; return 0;
	}
	if(fd < 0) open_sock();
	if(fd >= 0) {
		unsigned char m[256];
		int got = 0;
		ssize_t n;
		while((n = recv(fd, m, sizeof(m), 0)) > 0) {
			got = 1;
			if(n >= 7 && m[1] == 0xe1 && m[2] == 0) reg = m[6];
			else if(n >= 4 && m[1] == 0x0c && m[2] == 0) { int v = sub_byte(m, (int)n, 0x04, 4); if(v >= 0) pct = v; }
			else if(n >= 4 && m[1] == 0x37) { int v = sub_byte(m, (int)n, 0x2c, 4); if(v >= 0) rat = v; }
			else if(n >= 7 && m[1] == 0x01 && m[2] == 0x9c) { int v = sub_byte(m, (int)n, 0x0b, 4); if(v >= 0) sel = v; }
		}
		missed = got ? 0 : missed + 1;
		static const unsigned char q_reg[] = {0xe0, 0x00}, q_rssi[] = {0x0b, 0x00, 0x02}, q_rat[] = {0x36},
			q_sel[] = {0x00, 0x9c};   /* read only: never write GSS from Linux (docs/mobile.md) */
		if(fd >= 0) send_req(NET_RES, q_reg, sizeof(q_reg));
		if(fd >= 0) send_req(NET_RES, q_rssi, sizeof(q_rssi));
		if(fd >= 0) send_req(NET_RES, q_rat, sizeof(q_rat));
		if(fd >= 0 && !rat) send_req(0x32, q_sel, sizeof(q_sel));
	}
	if(missed > 3) { reg = -1; pct = -1; }   /* runtime gone quiet */
	int r = rat ? rat : sel;
	*gen = r == 1 ? 2 : r == 2 ? 3 : 0;
	*signal = pct < 0 ? 0 : pct;
	return reg == 0 || reg == 1 ? 1 : 0;
}

/* the values from the last cell_poll() (the status bar polls every second): no requests of its own */
int cell_peek(int * signal, int * gen) {
	char st[24] = "";
	FILE * f = fopen("/run/e72-mobile/state", "r");
	if(!f) return -1;
	if(!fgets(st, sizeof(st), f)) st[0] = 0;
	fclose(f);
	int r = rat ? rat : sel;
	*gen = r == 1 ? 2 : r == 2 ? 3 : 0;
	*signal = pct < 0 ? 0 : pct;
	if(!strncmp(st, "stopped", 7)) return 0;
	return reg == 0 || reg == 1 ? 1 : 0;
}
