/* SPDX-License-Identifier: MIT */
/* e72-phoned: SMS (and later voice calls) on the Nokia E72 through the modem firmware's ISI servers.
 *
 * The modem firmware runs in Linux userspace (e72rt) and talks Phonet over phonet0. Its SMS server
 * (legacy resource 0x02, ISI 4.1, the same server oFono's isimodem driver drives on the N900) keeps the
 * mobile-terminated routing it had under Symbian: incoming messages go to SMS_PP_ROUTING_NTF on device
 * 0x6c (our phonet0 address) object 0x07, and a new SMS_PP_ROUTING_REQ from another object is refused
 * with SMS_ERR_PP_RESERVED. So the daemon binds its Phonet socket to object 0x07 and takes over that
 * route; every request it sends comes from the same object.
 *
 * Receive: SMS_PP_ROUTING_NTF -> the SMS-DELIVER TPDU (3GPP 23.040) is decoded (GSM 7-bit with the
 * extension table, 8-bit, UCS-2 incl. surrogate pairs; alphanumeric senders; concatenated messages with
 * 8- and 16-bit references) and stored, then SMS_GSM_RECEIVED_PP_REPORT_REQ acknowledges it to the
 * network (an error report when the message could not be stored, so the network retries later).
 * Send: SMS_MESSAGE_SEND_REQ with an SMS_GSM_TPDU sub block (the pre-9.1 layout), split into
 * concatenated parts when needed; the service centre comes from the SIM. The server first asks object
 * 0x07 for MO SMS control on the SIM toolkit resource (0x5a); the daemon allows every message.
 *
 * Storage (one text file per message: header lines, an empty line, the UTF-8 text):
 *   /var/lib/e72-phone/sms/inbox/<time>-<n>.new   unread received message ("from:", "date:")
 *                         inbox/<time>-<n>.sms   read (a reader renames .new to .sms)
 *                         sent/<time>-<n>.sms    sent message ("to:", "date:")
 *                         parts/                 parts of a concatenated message not complete yet
 *   /run/e72-phoned.state  "unread <n>", recounted whenever the inbox changes (inotify), so a reader that
 *                          renames or deletes a message updates the count
 *   /run/e72-phoned.sock   control socket: a client writes "send <number>\n<text>" and shuts down its
 *                          write side; the reply is one line, "ok <parts>" or "error <reason>"
 *   /run/e72-phoned.log    log (private: holds phone numbers)
 *
 *   e72-phoned [-f]                     daemon (-f: stay in the foreground, log to stderr)
 *   e72-phoned send <number> [text...]  send through the running daemon (no text: read it from stdin)
 *   e72-phoned dial <number> | answer | hangup   voice calls through the running daemon
 *
 * Calls: the daemon subscribes to the call server's indications (legacy resource 0x01), keeps
 * /run/e72-phoned.call ("idle" or "<state> <id> in|out <since> <number>") for the shell's call screen,
 * dials, answers, releases (an incoming call not answered yet is rejected as busy).
 *
 * The network's time (NITZ): the daemon subscribes to the network server's indications too (resource 0x0a)
 * and takes NET_TIME_IND (0x27; sub-block NET_TIME_INFO 0x10: year - 2000, month, day, hour, minute,
 * second, UTC offset in quarter hours, bit 6 = west, DST; 0x64 = unknown, as oFono's isimodem driver reads
 * it). The network sends it after a registration (measured 2026-12-11: ~15 s after the radio came on). It
 * sets the clock as source "network" by the rules of e72-clock.h (Settings' time source). The other network
 * indications (registration, cell, signal) are dropped without a log line: they hold the cell identity.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <linux/phonet.h>
#include "e72-clock.h"

#ifndef AF_PHONET
#define AF_PHONET 35
#endif

/* paths: -D overrides are for a host test only */
#ifndef VAR_RUN
#define VAR_RUN "/run"
#endif
#ifndef SMS_DIR
#define SMS_DIR "/var/lib/e72-phone/sms"
#endif
#define STATE_F VAR_RUN "/e72-phoned.state"
#define SOCK_F VAR_RUN "/e72-phoned.sock"
#define LOG_F VAR_RUN "/e72-phoned.log"
#define PID_F VAR_RUN "/e72-phoned.pid"

#define PN_SMS 0x02
#define PN_CALL 0x01
#define PN_COMMGR 0x10
#define SMS_OBJ 0x07	/* the object the firmware's MT routing points at */

/* SMS server messages (oFono drivers/isimodem/sms.h) */
#define SMS_MESSAGE_SEND_REQ 0x02
#define SMS_MESSAGE_SEND_RESP 0x03
#define SMS_PP_ROUTING_REQ 0x06
#define SMS_PP_ROUTING_RESP 0x07
#define SMS_PP_ROUTING_NTF 0x08
#define SMS_GSM_RECEIVED_PP_REPORT_REQ 0x09
#define SMS_GSM_RECEIVED_PP_REPORT_RESP 0x0a
#define SMS_MESSAGE_SEND_STATUS_IND 0x22
/* sub blocks */
#define SMS_GSM_DELIVER_REPORT 0x06
#define SMS_GSM_REPORT 0x0c
#define SMS_GSM_ROUTING 0x0d
#define SMS_GSM_TPDU 0x11
#define SMS_COMMON_DATA 0x80
#define SMS_ADDRESS 0x82
#define SMS_CAUSE_TYPE_GSM 0x01
#define SMS_GSM_ERR_MEMORY_CAPACITY_EXC 0x16
#define SMS_ROUTE_CS_PREF 0x03
/* SIM toolkit resource: the SMS server asks its client (object 0x07, Symbian's SAT client in the
 * firmware state, now us) for MO SMS control before every send */
#define PN_ATK 0x5a
#define ATK_SMS_CONTROL_REQ 0x35
#define ATK_SMS_CONTROL_RESP 0x36
#define ATK_CALL_CONTROL_REQ 0x0e	/* from the call server (00:30) before every outgoing call */
#define ATK_CALL_CONTROL_RESP 0x0f

#define MAX_PARTS 10
#define TEXT_MAX (MAX_PARTS * 160 * 4 + 1)	/* UTF-8 of the longest message we send or join */

static int pn = -1;		/* Phonet socket, object 0x07 */
static int sms_obj = -1;	/* the SMS server's Phonet object, learnt from its first reply */
static uint8_t tid = 1;
static int foreground;
static volatile sig_atomic_t quit;

/* ---------------------------------------------------------------- log, files */

static void logf_(const char *fmt, ...)
{
	char t[32];
	time_t now = time(NULL);
	strftime(t, sizeof(t), "%Y-%m-%d %H:%M:%S", localtime(&now));
	fprintf(stderr, "%s ", t);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static void mkdirs(const char *path)
{
	char p[256];
	snprintf(p, sizeof(p), "%s", path);
	for (char *s = p + 1; *s; s++)
		if (*s == '/') {
			*s = 0;
			mkdir(p, 0700);
			*s = '/';
		}
	mkdir(p, 0700);
}

/* write a whole file atomically: <path>.tmp, fsync, rename */
static int write_file(const char *path, const char *data, size_t len)
{
	char tmp[300];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	ssize_t w = write(fd, data, len);
	int ok = w == (ssize_t)len && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp, path) < 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static void update_state(void)
{
	int unread = 0;
	DIR *d = opendir(SMS_DIR "/inbox");
	if (d) {
		struct dirent *e;
		while ((e = readdir(d))) {
			size_t l = strlen(e->d_name);
			if (l > 4 && !strcmp(e->d_name + l - 4, ".new"))
				unread++;
		}
		closedir(d);
	}
	char s[32];
	int n = snprintf(s, sizeof(s), "unread %d\n", unread);
	write_file(STATE_F, s, n);
}

/* a new file name <dir>/<time>-<n><ext> that does not exist yet */
static void new_name(char *out, size_t sz, const char *dir, const char *ext)
{
	time_t now = time(NULL);
	for (int n = 0;; n++) {
		snprintf(out, sz, "%s/%lld-%d%s", dir, (long long)now, n, ext);
		if (access(out, F_OK) < 0)
			return;
	}
}

/* ---------------------------------------------------------------- text: GSM 7-bit, UCS-2, UTF-8 */

/* 23.038 default alphabet as UTF-8; 0x1b is the escape to the extension table */
static const char *const gsm7[128] = {
	"@", "£", "$", "¥", "è", "é", "ù", "ì", "ò", "Ç", "\n", "Ø", "ø", "\r", "Å", "å",
	"Δ", "_", "Φ", "Γ", "Λ", "Ω", "Π", "Ψ", "Σ", "Θ", "Ξ", "", "Æ", "æ", "ß", "É",
	" ", "!", "\"", "#", "¤", "%", "&", "'", "(", ")", "*", "+", ",", "-", ".", "/",
	"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", ":", ";", "<", "=", ">", "?",
	"¡", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O",
	"P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "Ä", "Ö", "Ñ", "Ü", "§",
	"¿", "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o",
	"p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "ä", "ö", "ñ", "ü", "à",
};
static const struct { uint8_t code; const char *utf8; } gsm7_ext[] = {
	{0x0a, "\f"}, {0x14, "^"}, {0x28, "{"}, {0x29, "}"}, {0x2f, "\\"},
	{0x3c, "["}, {0x3d, "~"}, {0x3e, "]"}, {0x40, "|"}, {0x65, "€"},
};

static size_t put_utf8(char *out, size_t pos, size_t sz, uint32_t c)
{
	char b[4];
	int n;
	if (c < 0x80) {
		b[0] = c;
		n = 1;
	} else if (c < 0x800) {
		b[0] = 0xc0 | c >> 6;
		b[1] = 0x80 | (c & 0x3f);
		n = 2;
	} else if (c < 0x10000) {
		b[0] = 0xe0 | c >> 12;
		b[1] = 0x80 | (c >> 6 & 0x3f);
		b[2] = 0x80 | (c & 0x3f);
		n = 3;
	} else {
		b[0] = 0xf0 | c >> 18;
		b[1] = 0x80 | (c >> 12 & 0x3f);
		b[2] = 0x80 | (c >> 6 & 0x3f);
		b[3] = 0x80 | (c & 0x3f);
		n = 4;
	}
	if (pos + n < sz) {
		memcpy(out + pos, b, n);
		pos += n;
	}
	out[pos] = 0;
	return pos;
}

static size_t put_str(char *out, size_t pos, size_t sz, const char *s)
{
	size_t l = strlen(s);
	if (pos + l < sz) {
		memcpy(out + pos, s, l);
		pos += l;
	}
	out[pos] = 0;
	return pos;
}

/* next code point of UTF-8 text; invalid bytes come out as U+FFFD */
static uint32_t get_utf8(const char **sp)
{
	const uint8_t *s = (const uint8_t *)*sp;
	uint32_t c = *s++;
	int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if (c >= 0x80 && c < 0xc0) {
		*sp = (const char *)s;
		return 0xfffd;
	}
	if (more)
		c &= 0x3f >> more;
	while (more--) {
		if ((*s & 0xc0) != 0x80) {
			*sp = (const char *)s;
			return 0xfffd;
		}
		c = c << 6 | (*s++ & 0x3f);
	}
	*sp = (const char *)s;
	return c;
}

/* septet i of packed 7-bit data that starts at bit offset `bit0` */
static uint8_t septet(const uint8_t *d, size_t len, size_t bit0, size_t i)
{
	size_t bit = bit0 + i * 7, byte = bit / 8;
	unsigned v = byte < len ? d[byte] : 0;
	if (byte + 1 < len)
		v |= d[byte + 1] << 8;
	return v >> (bit % 8) & 0x7f;
}

/* n septets of GSM 7-bit text -> UTF-8 */
static size_t gsm7_decode(const uint8_t *d, size_t len, size_t bit0, size_t n, char *out, size_t pos,
			  size_t sz)
{
	for (size_t i = 0; i < n; i++) {
		uint8_t c = septet(d, len, bit0, i);
		if (c == 0x1b && i + 1 < n) {
			uint8_t e = septet(d, len, bit0, ++i);
			const char *u = " ";
			for (size_t k = 0; k < sizeof(gsm7_ext) / sizeof(gsm7_ext[0]); k++)
				if (gsm7_ext[k].code == e)
					u = gsm7_ext[k].utf8;
			pos = put_str(out, pos, sz, u);
		} else if (c != 0x1b)
			pos = put_str(out, pos, sz, gsm7[c]);
	}
	return pos;
}

static size_t ucs2_decode(const uint8_t *d, size_t len, char *out, size_t pos, size_t sz)
{
	for (size_t i = 0; i + 1 < len; i += 2) {
		uint32_t c = d[i] << 8 | d[i + 1];
		if (c >= 0xd800 && c < 0xdc00 && i + 3 < len) {
			uint32_t lo = d[i + 2] << 8 | d[i + 3];
			if (lo >= 0xdc00 && lo < 0xe000) {
				c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
				i += 2;
			}
		}
		pos = put_utf8(out, pos, sz, c);
	}
	return pos;
}

/* GSM 7-bit code of one code point: 0..127, 0x100 | ext code, or -1 */
static int gsm7_code(uint32_t c)
{
	char u[8];
	size_t l = put_utf8(u, 0, sizeof(u), c);
	if (c == 0x1b || !l)
		return -1;
	for (int i = 0; i < 128; i++)
		if (i != 0x1b && !strcmp(gsm7[i], u))
			return i;
	for (size_t k = 0; k < sizeof(gsm7_ext) / sizeof(gsm7_ext[0]); k++)
		if (!strcmp(gsm7_ext[k].utf8, u))
			return 0x100 | gsm7_ext[k].code;
	return -1;
}

/* ---------------------------------------------------------------- addresses, time stamps */

/* 23.040 address (length in digits, type, semi-octets) -> text; returns its size in bytes, 0 if bad */
static size_t addr_decode(const uint8_t *d, size_t len, char *out, size_t sz)
{
	if (len < 2)
		return 0;
	size_t digits = d[0], bytes = (digits + 1) / 2;
	uint8_t toa = d[1];
	if (2 + bytes > len)
		return 0;
	size_t pos = 0;
	out[0] = 0;
	if ((toa & 0x70) == 0x50)	/* alphanumeric: GSM 7-bit */
		gsm7_decode(d + 2, bytes, 0, digits * 4 / 7, out, 0, sz);
	else {
		if ((toa & 0x70) == 0x10)
			pos = put_str(out, pos, sz, "+");
		for (size_t i = 0; i < digits; i++) {
			unsigned v = i & 1 ? d[2 + i / 2] >> 4 : d[2 + i / 2] & 0x0f;
			pos = put_str(out, pos, sz, (const char *[]){"0", "1", "2", "3", "4", "5", "6", "7", "8",
								     "9", "*", "#", "a", "b", "c", ""}[v]);
		}
	}
	return 2 + bytes;
}

/* number text -> 23.040 address; returns its size in bytes, 0 if the number is not valid */
static size_t addr_encode(const char *num, uint8_t *d, size_t sz)
{
	uint8_t toa = 0x81;
	if (*num == '+') {
		toa = 0x91;
		num++;
	}
	size_t n = strlen(num);
	if (!n || n > 20 || 2 + (n + 1) / 2 > sz)
		return 0;
	d[0] = n;
	d[1] = toa;
	for (size_t i = 0; i < n; i++) {
		const char *k = strchr("0123456789*#abc", num[i]);
		if (!k || !num[i])
			return 0;
		unsigned v = k - "0123456789*#abc";
		if (i & 1)
			d[2 + i / 2] = (d[2 + i / 2] & 0x0f) | v << 4;
		else
			d[2 + i / 2] = v | 0xf0;	/* the filler nibble stays only after an odd count */
	}
	return 2 + (n + 1) / 2;
}

static unsigned bcd(uint8_t b) { return (b & 0x0f) * 10 + (b >> 4); }

/* service centre time stamp (7 semi-octet bytes) -> "2026-12-07 20:10:05 +02:00" */
static void scts_decode(const uint8_t *t, char *out, size_t sz)
{
	unsigned q = (t[6] & 0x07) * 10 + (t[6] >> 4);	/* quarter hours */
	snprintf(out, sz, "20%02u-%02u-%02u %02u:%02u:%02u %c%02u:%02u", bcd(t[0]), bcd(t[1]), bcd(t[2]),
		 bcd(t[3]), bcd(t[4]), bcd(t[5]), t[6] & 0x08 ? '-' : '+', q / 4, q % 4 * 15);
}

/* ---------------------------------------------------------------- Phonet */

static int pn_send(uint8_t res, const uint8_t *m, size_t n)
{
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = 0, .spn_resource = res};
	if (sendto(pn, m, n, 0, (void *)&to, sizeof(to)) < 0) {
		logf_("send to resource %02x: %s", res, strerror(errno));
		return -1;
	}
	return 0;
}

static void handle_isi(const uint8_t *m, ssize_t n, const struct sockaddr_pn *from);
static void network_time(const uint8_t *m, ssize_t n);
static void call_ind(const uint8_t *m, ssize_t n);
static const char *call_dial(const char *number);
static const char *call_answer(void);
static const char *call_hangup(void);
static const char *audio_route(const char *arg);
static int call_volume_set(const char *arg);
static const char *call_speaker_set(const char *arg);
static const char *call_mute_set(const char *arg);
static void audio_state_write(void);
static int audio_extra_id = -1, audio_extra_val;	/* one more control sub-block, `e72-phoned ctl <id> <value>` (development) */
static int audio_app;	/* the registered audio application, defined with the speech path below */

/* send a request and wait for the response with the same transaction id and message id `resp`;
 * everything else that arrives meanwhile is handled as usual */
static ssize_t request(uint8_t res, uint8_t *m, size_t n, uint8_t resp, uint8_t *r, size_t rsz, int timeout_ms)
{
	m[0] = tid++;
	if (!tid)
		tid = 1;
	if (pn_send(res, m, n) < 0)
		return -1;
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &t);
		int left = timeout_ms - (int)((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000);
		if (left <= 0)
			return -1;
		struct pollfd p = {.fd = pn, .events = POLLIN};
		if (poll(&p, 1, left) <= 0)
			continue;
		struct sockaddr_pn from;
		socklen_t fl = sizeof(from);
		ssize_t k = recvfrom(pn, r, rsz, 0, (void *)&from, &fl);
		if (k < 2)
			continue;
		/* the SMS server answers some requests (SMS_MESSAGE_SEND_REQ) with another resource
		 * byte (0x5a seen): match its object, the transaction id and the message id */
		if (r[0] == m[0] && r[1] == resp &&
		    (from.spn_resource == res || (res == PN_SMS && from.spn_dev == 0 && from.spn_obj == sms_obj))) {
			if (from.spn_resource == PN_SMS && from.spn_dev == 0)
				sms_obj = from.spn_obj;
			return k;
		}
		handle_isi(r, k, &from);
	}
}

/* ---------------------------------------------------------------- receive */

static void deliver_report(int ok)
{
	uint8_t m[] = {0, SMS_GSM_RECEIVED_PP_REPORT_REQ, ok ? 0 : SMS_CAUSE_TYPE_GSM,
		       ok ? 0 : SMS_GSM_ERR_MEMORY_CAPACITY_EXC, 0, 0, 0, 1, SMS_GSM_DELIVER_REPORT, 8, 0, 0, 0,
		       0, 0, 0};
	m[0] = tid++;
	if (!tid)
		tid = 1;
	pn_send(PN_SMS, m, sizeof(m));	/* the response is logged by handle_isi */
}

/* a short stable key of a concatenated message: sender, reference, part count */
static unsigned part_key(const char *from, unsigned ref, unsigned total)
{
	unsigned h = 2166136261u;
	for (const char *s = from; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	h = (h ^ ref) * 16777619u;
	return (h ^ total) * 16777619u;
}

/* store a received message (or one part of it); 0 when stored */
static int store(const char *from, const char *date, const char *text, unsigned ref, unsigned total,
		 unsigned seq)
{
	static char buf[TEXT_MAX + 512];
	char path[300];
	if (total > 1) {
		unsigned key = part_key(from, ref, total);
		snprintf(path, sizeof(path), SMS_DIR "/parts/%08x.%u", key, seq);
		if (write_file(path, text, strlen(text)) < 0)
			return -1;
		size_t pos = 0;
		buf[0] = 0;
		for (unsigned i = 1; i <= total; i++) {
			snprintf(path, sizeof(path), SMS_DIR "/parts/%08x.%u", key, i);
			FILE *f = fopen(path, "r");
			if (!f) {
				logf_("part %u of %u stored (message %08x)", seq, total, key);
				return 0;
			}
			size_t got = fread(buf + 512 + pos, 1, TEXT_MAX - pos - 1, f);
			pos += got;
			fclose(f);
		}
		buf[512 + pos] = 0;
		text = buf + 512;
		int h = snprintf(path, sizeof(path), "from: %s\ndate: %s\nparts: %u\n\n", from, date, total);
		memmove(buf, path, h);
		memmove(buf + h, text, pos + 1);
		new_name(path, sizeof(path), SMS_DIR "/inbox", ".new");
		if (write_file(path, buf, h + pos) < 0)
			return -1;
		logf_("message stored: %s", path);
		for (unsigned i = 1; i <= total; i++) {
			snprintf(path, sizeof(path), SMS_DIR "/parts/%08x.%u", key, i);
			unlink(path);
		}
		update_state();
		return 0;
	} else {
		int l = snprintf(buf, sizeof(buf), "from: %s\ndate: %s\n\n%s", from, date, text);
		new_name(path, sizeof(path), SMS_DIR "/inbox", ".new");
		if (write_file(path, buf, l) < 0)
			return -1;
		logf_("message stored: %s", path);
	}
	update_state();
	return 0;
}

/* parts older than a week never get completed */
static void drop_old_parts(void)
{
	DIR *d = opendir(SMS_DIR "/parts");
	if (!d)
		return;
	struct dirent *e;
	time_t now = time(NULL);
	while ((e = readdir(d))) {
		char p[512];
		struct stat st;
		snprintf(p, sizeof(p), SMS_DIR "/parts/%s", e->d_name);
		if (e->d_name[0] != '.' && !stat(p, &st) && now - st.st_mtime > 7 * 86400)
			unlink(p);
	}
	closedir(d);
}

/* SMS-DELIVER TPDU -> stored message; 0 when handled (stored, or not a message to keep) */
static int deliver(const uint8_t *t, size_t len)
{
	if (len < 1)
		return -1;
	if ((t[0] & 0x03) == 0x02) {
		logf_("status report (ignored)");
		return 0;
	}
	if ((t[0] & 0x03) != 0x00) {
		logf_("TPDU type %u ignored", t[0] & 3);
		return 0;
	}
	char from[64];
	size_t p = 1, a = addr_decode(t + p, len - p, from, sizeof(from));
	if (!a || p + a + 10 > len)
		return -1;
	p += a;
	uint8_t pid = t[p], dcs = t[p + 1];
	char date[40];
	scts_decode(t + p + 2, date, sizeof(date));
	p += 9;
	unsigned udl = t[p++];
	const uint8_t *ud = t + p;
	size_t udlen = len - p;

	int alphabet = 0;	/* 0 GSM 7-bit, 1 8-bit, 2 UCS-2 */
	if ((dcs & 0xc0) == 0x00 || (dcs & 0xc0) == 0x40)
		alphabet = dcs >> 2 & 3;
	else if ((dcs & 0xf0) == 0xe0)
		alphabet = 2;
	else if ((dcs & 0xf0) == 0xf0)
		alphabet = dcs & 0x04 ? 1 : 0;
	if (alphabet == 3)
		alphabet = 1;
	if (pid == 0x40) {	/* type 0 ("silent") message: acknowledge, do not store */
		logf_("type 0 message ignored");
		return 0;
	}

	unsigned ref = 0, total = 1, seq = 1;
	size_t udhl = 0;	/* user data header length in bytes, incl. its length byte */
	if (t[0] & 0x40 && udlen) {
		udhl = ud[0] + 1;
		if (udhl > udlen)
			return -1;
		for (size_t i = 1; i + 1 < udhl;) {
			uint8_t iei = ud[i], iel = ud[i + 1];
			if (i + 2 + iel > udhl)
				break;
			if (iei == 0x00 && iel == 3) {
				ref = ud[i + 2];
				total = ud[i + 3];
				seq = ud[i + 4];
			} else if (iei == 0x08 && iel == 4) {
				ref = ud[i + 2] << 8 | ud[i + 3];
				total = ud[i + 4];
				seq = ud[i + 5];
			}
			i += 2 + iel;
		}
		if (!total || !seq || seq > total || total > 255)
			total = seq = 1;
	}

	static char text[TEXT_MAX];
	text[0] = 0;
	if (alphabet == 0) {
		size_t skip = (udhl * 8 + 6) / 7;	/* header septets incl. fill bits */
		if (udl > skip)
			gsm7_decode(ud, udlen, skip * 7, udl - skip, text, 0, sizeof(text));
	} else {
		size_t n = udl < udlen ? udl : udlen;
		if (n > udhl) {
			if (alphabet == 2)
				ucs2_decode(ud + udhl, n - udhl, text, 0, sizeof(text));
			else
				for (size_t i = udhl, pos = 0; i < n; i++)
					pos = put_utf8(text, pos, sizeof(text), ud[i]);	/* 8-bit: Latin-1 */
		}
	}
	logf_("SMS from %s, %s, dcs %02x, part %u/%u, %zu bytes of text", from, date, dcs, seq, total,
	      strlen(text));
	return store(from, date, text, ref, total, seq);
}

/* SMS_PP_ROUTING_NTF: tid, id, ?, sub block count, sub blocks; the SMS_GSM_TPDU sub block holds an
 * SMS_ADDRESS (service centre) and SMS_COMMON_DATA (the TPDU) */
static void routing_ntf(const uint8_t *m, size_t n)
{
	const uint8_t *tpdu = NULL;
	size_t tlen = 0;
	for (size_t i = 4; i + 2 <= n && m[i + 1] >= 2 && i + m[i + 1] <= n; i += m[i + 1]) {
		if (m[i] != SMS_GSM_TPDU)
			continue;
		size_t end = i + m[i + 1];
		for (size_t j = i + 4; j + 2 <= end && m[j + 1] >= 2 && j + m[j + 1] <= end; j += m[j + 1])
			if (m[j] == SMS_COMMON_DATA && m[j + 1] >= 4 && 4 + (size_t)m[j + 2] <= m[j + 1]) {
				tpdu = m + j + 4;
				tlen = m[j + 2];
			}
	}
	if (!tpdu) {
		logf_("routing notification without a TPDU (%zu bytes)", n);
		deliver_report(0);
		return;
	}
	deliver_report(deliver(tpdu, tlen) == 0);
}

/* MO SMS control (3GPP 31.111 7.3.2) asked by the SMS server: tid, 0x35, ?, sub block count, sub blocks
 * 0xc0 with the destination (01) and service centre (02) addresses. The answer: tid, 0x36, result,
 * sub block count; the server (c6406114/c64080a4 in 091.003) reads result 1 as "not allowed" (cause
 * SMS_ERR_SAT_MO_CONTROL_REJECT), 2 as "allowed with modifications" (new addresses in 0xc0 sub
 * blocks), anything else as allowed. Without an answer the send hangs and every later one is refused
 * with SMS_ERR_PP_RESERVED until the modem restarts. */
static void atk_sms_control(const uint8_t *m, const struct sockaddr_pn *from)
{
	uint8_t r[] = {m[0], ATK_SMS_CONTROL_RESP, 0x00 /* allowed, not modified */, 0};
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = from->spn_dev, .spn_obj = from->spn_obj,
				 .spn_resource = PN_ATK};
	if (sendto(pn, r, sizeof(r), 0, (void *)&to, sizeof(to)) < 0)
		logf_("MO SMS control answer: %s", strerror(errno));
	else
		logf_("MO SMS control: allowed");
}

/* Call control by the SIM (3GPP 31.111 7.3.1), asked by the call server before it sets up an outgoing
 * call: tid, 0x0e, 0, sub block count, sub block 0xa0 with the dialled number. Without an answer the
 * CALL_CREATE_REQ never gets its response. The answer: tid, 0x0f, result, 0 sub blocks. Unlike MO SMS
 * control, result 1 is "allowed" here; 0 and 0x80 make the server refuse the call (cause type 2, cause
 * 0x21 = SIMATKCC_REJECTED), 3 gets no answer (tried on the phone, 2026-12-08, dialling "1"). */
static void atk_call_control(const uint8_t *m, const struct sockaddr_pn *from)
{
	uint8_t r[] = {m[0], ATK_CALL_CONTROL_RESP, 0x01 /* allowed */, 0};
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = from->spn_dev, .spn_obj = from->spn_obj,
				 .spn_resource = PN_ATK};
	if (sendto(pn, r, sizeof(r), 0, (void *)&to, sizeof(to)) < 0)
		logf_("call control answer: %s", strerror(errno));
	else
		logf_("call control: allowed");
}

/* ---------------------------------------------------------------- vibra */

/* The vibra motor is driven by the DSP, not by the PMIC directly: the modem firmware (acc_vibra.c) sends the
 * DSP (resource f3) message 24 with sub-block 000e {0, on, level hi, lo}; the DSP answers 25. The level for a
 * strength 1..100 as the firmware computes it: (s / 200 + 0.75) * 32767 * 8 / 17 (100 = 0x4b4a). The motor is
 * switched off by the main loop after the requested time, at the latest after VIBRA_MAX_MS. */
#define PN_DSP 0xf3
#define PN_NETWORK 0x0a
#define NET_TIME_IND 0x27
#define NET_TIME_INFO 0x10
#define NET_INVALID_TIME 0x64
#define DSP_VIBRA_REQ 0x24
#define DSP_VIBRA_RESP 0x25
#define VIBRA_MAX_MS 5000
static long long vibra_off_at;	/* monotonic ms, 0 = off */

static long long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void vibra_send(int strength)
{
	unsigned level = 0;
	if (strength > 0) {
		if (strength > 100)
			strength = 100;
		level = (unsigned)((strength + 150) * 32767 / 200) * 8 / 17;
	}
	uint8_t m[] = {0, DSP_VIBRA_REQ, 0, 1, 0, 0x0e, 0, 8, 0, strength > 0, (uint8_t)(level >> 8), (uint8_t)level};
	if (pn_send(PN_DSP, m, sizeof(m)))
		logf_("vibra: send failed");
}

/* "vibra <ms> [strength 1..100]", 0 ms = off */
static const char *vibra_set(const char *arg)
{
	char *e;
	long ms = strtol(arg, &e, 10);
	long strength = strtol(e, &e, 10);
	if (ms < 0)
		return "bad time";
	if (ms > VIBRA_MAX_MS)
		ms = VIBRA_MAX_MS;
	if (strength <= 0 || strength > 100)
		strength = 100;
	if (!ms) {
		if (vibra_off_at)
			vibra_send(0);
		vibra_off_at = 0;
		return "ok";
	}
	vibra_send((int)strength);
	vibra_off_at = mono_ms() + ms;
	return "ok";
}

/* the main loop: switch off when due; the poll timeout until then */
static int vibra_tick(int timeout)
{
	if (!vibra_off_at)
		return timeout;
	long long left = vibra_off_at - mono_ms();
	if (left <= 0) {
		vibra_send(0);
		vibra_off_at = 0;
		return timeout;
	}
	return left < timeout ? (int)left : timeout;
}

static void handle_isi(const uint8_t *m, ssize_t n, const struct sockaddr_pn *from)
{
	if (from->spn_resource == PN_DSP && n >= 2 && m[1] == DSP_VIBRA_RESP)
		return;
	if (from->spn_resource == PN_ATK && n >= 2 && m[1] == ATK_SMS_CONTROL_REQ) {
		atk_sms_control(m, from);
		return;
	}
	if (from->spn_resource == PN_ATK && n >= 2 && m[1] == ATK_CALL_CONTROL_REQ) {
		atk_call_control(m, from);
		return;
	}
	if (from->spn_resource == PN_CALL) {
		call_ind(m, n);
		return;
	}
	if (from->spn_resource == PN_NETWORK) {	/* the others hold the cell identity: no log */
		if (n >= 4 && m[1] == NET_TIME_IND)
			network_time(m, n);
		return;
	}
	if (from->spn_resource == PN_SMS && from->spn_dev == 0 && sms_obj < 0)
		sms_obj = from->spn_obj;
	if (from->spn_resource != PN_SMS || n < 2) {
		char hx[3 * 48 + 1] = "";
		for (ssize_t i = 0; i < n && i < 48; i++)
			snprintf(hx + 3 * i, 4, " %02x", m[i]);
		logf_("message from %02x:%02x resource %02x ignored (%zd bytes:%s)", from->spn_dev, from->spn_obj,
		      from->spn_resource, n, hx);
		return;
	}
	switch (m[1]) {
	case SMS_PP_ROUTING_NTF:
		routing_ntf(m, n);
		break;
	case SMS_GSM_RECEIVED_PP_REPORT_RESP:
		if (n >= 4 && (m[2] || m[3]))
			logf_("delivery report refused: %02x %02x", m[2], m[3]);
		break;
	case SMS_MESSAGE_SEND_STATUS_IND:
		if (n >= 7)
			logf_("send status %02x ref %02x part %u/%u", m[2], m[3], m[5], m[6]);
		break;
	case SMS_PP_ROUTING_RESP:
		logf_("routing response %02x", n >= 3 ? m[2] : 0xff);
		break;
	default:
		logf_("SMS server message %02x (%zd bytes) ignored", m[1], n);
	}
}

/* ---------------------------------------------------------------- send */

/* one SMS-SUBMIT TPDU into an SMS_MESSAGE_SEND_REQ; returns NULL on success or the reason */
static const char *submit(const uint8_t *tpdu, size_t tlen, int more)
{
	uint8_t m[256], r[256];
	size_t sb = (4 + tlen + 3) & ~(size_t)3;
	if (11 + sb > sizeof(m))
		return "message too long";
	memset(m, 0, sizeof(m));
	m[1] = SMS_MESSAGE_SEND_REQ;
	m[2] = more;
	m[3] = SMS_ROUTE_CS_PREF;
	m[4] = 0;	/* not a repeated message */
	m[5] = 0;	/* sender: any */
	m[6] = 1;	/* text message */
	m[7] = 1;	/* sub blocks */
	m[8] = SMS_GSM_TPDU;
	m[9] = 4 + sb;
	m[10] = 0;
	m[11] = 1;	/* sub sub blocks: the TPDU, no service centre (the SIM's) */
	m[12] = SMS_COMMON_DATA;
	m[13] = sb;
	m[14] = tlen;
	m[15] = 0;	/* no packing */
	memcpy(m + 16, tpdu, tlen);
#ifdef E72_HOST_TEST
	return host_test_submit(m, 12 + sb);
#endif
	ssize_t n = request(PN_SMS, m, 12 + sb, SMS_MESSAGE_SEND_RESP, r, sizeof(r), 15000);
	if (n < 0)
		return "no response from the modem";
	for (ssize_t i = 4; i + 5 <= n && r[i + 1] >= 2; i += r[i + 1])
		if (r[i] == SMS_GSM_REPORT) {
			if (r[i + 2] == 0 && r[i + 3] == 0)
				return NULL;
			static char why[48];
			snprintf(why, sizeof(why), "refused: cause type %u, cause %02x", r[i + 2], r[i + 3]);
			return why;
		}
	static char raw[64];
	snprintf(raw, sizeof(raw), "unexpected response (%zd bytes, %02x %02x)", n, n > 2 ? r[2] : 0,
		 n > 3 ? r[3] : 0);
	return raw;
}

/* split UTF-8 text into SMS-SUBMIT TPDUs and send them; *parts gets the count; NULL or the reason */
static const char *send_text(const char *number, const char *text, int *parts)
{
	static uint16_t units[TEXT_MAX];	/* GSM septets (with escapes) or UTF-16 code units */
	static uint8_t ref;
	size_t nu = 0;
	int ucs2 = 0;
	for (const char *s = text; *s;) {
		int c = gsm7_code(get_utf8(&s));
		if (c < 0) {
			ucs2 = 1;
			break;
		}
	}
	for (const char *s = text; *s && nu + 2 < TEXT_MAX;) {
		uint32_t c = get_utf8(&s);
		if (ucs2) {
			if (c >= 0x10000) {
				units[nu++] = 0xd800 + ((c - 0x10000) >> 10);
				units[nu++] = 0xdc00 + ((c - 0x10000) & 0x3ff);
			} else
				units[nu++] = c;
		} else {
			int g = gsm7_code(c);
			if (g & 0x100)
				units[nu++] = 0x1b;
			units[nu++] = g & 0x7f;
		}
	}
	if (!nu)
		return "empty text";
	size_t single = ucs2 ? 70 : 160, multi = ucs2 ? 67 : 153;
	/* part boundaries: never split an escape pair or a surrogate pair */
	size_t start[MAX_PARTS + 1], np = 0, i = 0;
	while (i < nu) {
		if (np == MAX_PARTS)
			return "text too long";
		size_t room = nu - i <= single && np == 0 ? single : multi, end = i + room;
		if (end >= nu)
			end = nu;
		else if (ucs2 ? (units[end - 1] >= 0xd800 && units[end - 1] < 0xdc00) : units[end - 1] == 0x1b)
			end--;
		start[np++] = i;
		i = end;
	}
	start[np] = nu;

	uint8_t da[12];
	size_t dal = addr_encode(number, da, sizeof(da));
	if (!dal)
		return "bad number";
	ref++;
	for (size_t k = 0; k < np; k++) {
		uint8_t t[176];
		size_t p = 0;
		t[p++] = 0x01 | (np > 1 ? 0x40 : 0);	/* SMS-SUBMIT, UDHI for concatenation */
		t[p++] = 0;				/* message reference: the modem sets it */
		memcpy(t + p, da, dal);
		p += dal;
		t[p++] = 0;			/* PID */
		t[p++] = ucs2 ? 0x08 : 0x00;	/* DCS */
		size_t udl_at = p++;
		uint8_t udh[6] = {5, 0x00, 3, ref, np, k + 1};
		size_t udhl = np > 1 ? 6 : 0, n = start[k + 1] - start[k];
		uint8_t *ud = t + p;
		if (ucs2) {
			memcpy(ud, udh, udhl);
			for (size_t j = 0; j < n; j++) {
				ud[udhl + 2 * j] = units[start[k] + j] >> 8;
				ud[udhl + 2 * j + 1] = units[start[k] + j];
			}
			t[udl_at] = udhl + 2 * n;
			p += udhl + 2 * n;
		} else {
			size_t skip = (udhl * 8 + 6) / 7, septets = skip + n, bytes = (septets * 7 + 7) / 8;
			memset(ud, 0, bytes);
			memcpy(ud, udh, udhl);
			for (size_t j = 0; j < n; j++) {
				size_t bit = (skip + j) * 7;
				unsigned v = units[start[k] + j] << (bit % 8);
				ud[bit / 8] |= v;
				if (bit / 8 + 1 < bytes)
					ud[bit / 8 + 1] |= v >> 8;
			}
			t[udl_at] = septets;
			p += bytes;
		}
		const char *err = submit(t, p, k + 1 < np);
		if (err) {
			*parts = k;
			return err;
		}
	}
	*parts = np;
	return NULL;
}

static void store_sent(const char *number, const char *text)
{
	static char buf[TEXT_MAX + 256];
	char date[40], path[300];
	time_t now = time(NULL);
	strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S %z", localtime(&now));
	int l = snprintf(buf, sizeof(buf), "to: %s\ndate: %s\n\n%s", number, date, text);
	new_name(path, sizeof(path), SMS_DIR "/sent", ".sms");
	if (write_file(path, buf, l) < 0)
		logf_("could not store the sent message: %s", strerror(errno));
}

/* one control connection: "send <number>\n<text>" until EOF */
static void control(int c)
{
	static char req[TEXT_MAX + 64];
	size_t n = 0;
	struct pollfd p = {.fd = c, .events = POLLIN};
	while (n + 1 < sizeof(req) && poll(&p, 1, 3000) > 0) {
		ssize_t k = read(c, req + n, sizeof(req) - 1 - n);
		if (k <= 0)
			break;
		n += k;
	}
	req[n] = 0;
	char reply[96];
	char *nl = strchr(req, '\n');
	if (!strncmp(req, "dial ", 5) || !strncmp(req, "answer", 6) || !strncmp(req, "hangup", 6)) {
		if (nl)
			*nl = 0;
		const char *err = req[0] == 'd' ? call_dial(req + 5) : req[0] == 'a' ? call_answer() : call_hangup();
		if (err)
			logf_("%s: %s", req, err);
		snprintf(reply, sizeof(reply), err ? "error %s\n" : "ok\n", err);
	} else if (!strncmp(req, "mute", 4)) {
		const char *r = call_mute_set(req + (req[4] == ' ' ? 5 : 4));
		snprintf(reply, sizeof(reply), r[0] == 'o' ? "ok %s\n" : "error %s\n", r);
	} else if (!strncmp(req, "speaker", 7)) {
		const char *r = call_speaker_set(req + (req[7] == ' ' ? 8 : 7));
		snprintf(reply, sizeof(reply), r[0] == 'o' ? "ok %s\n" : "error %s\n", r);
	} else if (!strncmp(req, "volume", 6)) {
		snprintf(reply, sizeof(reply), "ok %d\n", call_volume_set(req + (req[6] == ' ' ? 7 : 6)));
	} else if (!strncmp(req, "vibra ", 6)) {
		const char *r = vibra_set(req + 6);
		snprintf(reply, sizeof(reply), r[0] == 'o' ? "ok\n" : "error %s\n", r);
	} else if (!strncmp(req, "ctl ", 4)) {
		char *e;
		audio_extra_id = (int)strtol(req + 4, &e, 0);
		audio_extra_val = (int)strtol(e, NULL, 0);
		logf_("speech: extra control %02x = %02x for the next control", audio_extra_id & 0xff, audio_extra_val & 0xff);
		snprintf(reply, sizeof(reply), "ok\n");
	} else if (!strncmp(req, "route ", 6)) {
		if (nl)
			*nl = 0;
		const char *err = audio_route(req + 6);
		snprintf(reply, sizeof(reply), err ? "error %s\n" : "ok\n", err);
	} else if (!strncmp(req, "isi ", 4)) {	/* debugging: "isi <resource> <byte>..." in hex */
		uint8_t m[64];
		char *p = req + 4, *e;
		unsigned long res = strtoul(p, &e, 16);
		size_t k = 0;
		for (p = e; k < sizeof(m); p = e) {
			while (*p == ' ')
				p++;
			if (!strncmp(p, "app", 3)) {	/* the audio application registered for the call */
				m[k++] = (uint8_t)(audio_app > 0 ? audio_app : 0);
				e = p + 3;
				continue;
			}
			unsigned long v = strtoul(p, &e, 16);
			if (e == p)
				break;
			m[k++] = (uint8_t)v;
		}
		logf_("isi: %zu byte(s) to resource %02lx", k, res);
		snprintf(reply, sizeof(reply), k >= 2 && res < 256 && pn_send((uint8_t)res, m, k) == 0 ? "ok\n" : "error\n");
	} else if (strncmp(req, "send ", 5) || !nl)
		snprintf(reply, sizeof(reply), "error bad request\n");
	else {
		*nl = 0;
		const char *number = req + 5, *text = nl + 1;
		int parts = 0;
		const char *err = send_text(number, text, &parts);
		if (err) {
			logf_("send to %s failed after %d part(s): %s", number, parts, err);
			snprintf(reply, sizeof(reply), "error %s\n", err);
		} else {
			logf_("sent to %s: %d part(s)", number, parts);
			store_sent(number, text);
			snprintf(reply, sizeof(reply), "ok %d\n", parts);
		}
	}
	if (write(c, reply, strlen(reply)) < 0)
		logf_("control reply: %s", strerror(errno));
}

/* ---------------------------------------------------------------- voice calls */

/* the call server (legacy resource 0x01, ISI 7.20; oFono drivers/isimodem/voicecall.c). Its indications
 * reach the objects subscribed to it through the Phonet communication manager. One call at a time. */
#define PNS_SUBSCRIBED_RESOURCES_IND 0x10
#define CALL_CREATE_REQ 0x01
#define CALL_CREATE_RESP 0x02
#define CALL_COMING_IND 0x03
#define CALL_MO_ALERT_IND 0x04
#define CALL_MT_ALERT_IND 0x05
#define CALL_ANSWER_REQ 0x07
#define CALL_ANSWER_RESP 0x08
#define CALL_RELEASE_REQ 0x09
#define CALL_RELEASE_RESP 0x0a
#define CALL_RELEASE_IND 0x0b
#define CALL_TERMINATED_IND 0x0c
#define CALL_STATUS_IND 0x0f
/* sub blocks */
#define CALL_ORIGIN_ADDRESS 0x01
#define CALL_DESTINATION_ADDRESS 0x03
#define CALL_MODE 0x07
#define CALL_CAUSE 0x08
#define CALL_STATUS 0x0a
#define CALL_ORIGIN_INFO 0x0e
#define CALL_MODE_SPEECH 0x01
#define CALL_GSM_PRESENTATION_DEFAULT 0x07
#define CALL_CAUSE_TYPE_CLIENT 0x01
#define CALL_CAUSE_RELEASE_BY_USER 0x03
#define CALL_CAUSE_BUSY_USER_REQUEST 0x04
#define CALL_F VAR_RUN "/e72-phoned.call"

static const char *const call_states[] = {
	"idle", "dialing", "incoming", "proceeding", "alerting", "ringing", "waiting", "answered", "active",
	"ending", "ending", "holding", "held", "retrieving", "reconnecting", "ended", "swapping",
};
static struct {
	int id;		/* 1..7, 0 = no call */
	int status;	/* CALL_STATUS_* */
	bool incoming;
	char number[48];
	time_t since;	/* when it became active */
	time_t start;	/* when it began (the call log) */
} call;

/* The call log, for the shell's Phone app: one line per finished call,
 *   <start> in|out|missed <seconds talked> <number or ->
 * in /var/lib/e72-phone/calls.log (private: numbers); /var/lib/e72-phone/missed holds the count of missed
 * calls not seen yet (the Phone app writes 0 when its log is looked at, the status bar shows it). */
#define CALLS_LOG "/var/lib/e72-phone/calls.log"
#define MISSED_F "/var/lib/e72-phone/missed"
static void call_log_end(void)
{
	if (!call.start)
		return;
	bool missed = call.incoming && !call.since;
	char b[128];
	int l = snprintf(b, sizeof(b), "%lld %s %lld %s\n", (long long)call.start,
			 missed ? "missed" : call.incoming ? "in" : "out",
			 call.since ? (long long)(time(NULL) - call.since) : 0LL, call.number[0] ? call.number : "-");
	int fd = open(CALLS_LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
	if (fd >= 0) {
		if (write(fd, b, (size_t)l) != l)
			logf_("call log: %s", strerror(errno));
		close(fd);
	}
	if (missed) {
		int n = 0;
		FILE *f = fopen(MISSED_F, "r");
		if (f) {
			if (fscanf(f, "%d", &n) != 1)
				n = 0;
			fclose(f);
		}
		char c[16];
		int k = snprintf(c, sizeof(c), "%d\n", n + 1);
		write_file(MISSED_F, c, k);
	}
	call.start = 0;
}

/* /run/e72-phoned.call: "idle", or "<state> <id> in|out <since> <number>" (since: the time it became
 * active, 0 before); read by the shell's call screen */
static void call_write(void)
{
	char b[128];
	int l;
	if (!call.id)
		l = snprintf(b, sizeof(b), "idle\n");
	else
		l = snprintf(b, sizeof(b), "%s %d %s %lld %s\n",
			     call.status < (int)(sizeof(call_states) / sizeof(call_states[0])) ? call_states[call.status] : "unknown",
			     call.id, call.incoming ? "in" : "out", (long long)call.since, call.number[0] ? call.number : "-");
	write_file(CALL_F, b, l);
}

/* an address sub block: id, len, type, presentation, ?, length in characters, UTF-16BE */
static void call_address(const uint8_t *sb, size_t len, char *out, size_t sz)
{
	if (len < 6)
		return;
	size_t n = sb[5], o = 0;
	if ((sb[2] & 0x70) == 0x10 && sz > 1)	/* the number type: international (0x11 = +, ISDN plan) */
		out[o++] = '+';
	for (size_t i = 0; i < n && 6 + 2 * i + 1 < len && o + 1 < sz; i++) {
		uint8_t c = sb[6 + 2 * i + 1];
		if (!sb[6 + 2 * i] && c >= ' ' && c < 127)
			out[o++] = (char)c;
	}
	out[o] = 0;
}

static void call_subscribe(void)
{
	uint8_t m[] = {0, PNS_SUBSCRIBED_RESOURCES_IND, 2, PN_CALL, PN_NETWORK};
	if (pn_send(PN_COMMGR, m, sizeof(m)) == 0)
		logf_("subscribed to the call and network servers' indications");
}

/* NET_TIME_IND: [2] ?, [3] sub-blocks from [4]: [id][length]...; NET_TIME_INFO: year - 2000, month, day,
 * hour, minute, second, UTC offset (quarter hours, bit 6 = west), DST */
static void network_time(const uint8_t *m, ssize_t n)
{
	for (ssize_t i = 4; i + 2 <= n && m[i + 1] >= 2; i += m[i + 1]) {
		const uint8_t *t = m + i + 2;
		if (m[i] != NET_TIME_INFO || m[i + 1] < 10 || i + 10 > n)
			continue;
		if (t[0] == NET_INVALID_TIME || t[1] < 1 || t[1] > 12 || t[2] < 1 || t[2] > 31 || t[3] > 23 || t[4] > 59 || t[5] > 60) {
			logf_("network time: not given (%02x %02x %02x %02x %02x %02x)", t[0], t[1], t[2], t[3], t[4], t[5]);
			return;
		}
		struct tm tm = {.tm_year = 100 + t[0], .tm_mon = t[1] - 1, .tm_mday = t[2], .tm_hour = t[3], .tm_min = t[4],
				.tm_sec = t[5]};
		int q = t[6] == NET_INVALID_TIME ? 0 : t[6] & 0x3f;
		double off;
		const char *why;
		int set = e72_clock_offer("network", (double)timegm(&tm), &off, &why, 0);
		logf_("network time (NITZ) 20%02u-%02u-%02u %02u:%02u:%02u UTC, zone UTC%c%d:%02d, DST %u: clock %+.1f s off%s%s",
		      t[0], t[1], t[2], t[3], t[4], t[5], t[6] & 0x40 ? '-' : '+', q / 4, q % 4 * 15, t[7] & 3, off,
		      set ? ", set" : why ? ", not set: " : "", set ? "" : why ? why : "");
		return;
	}
}

static void call_ind(const uint8_t *m, ssize_t n)
{
	if (n < 4)
		return;
	int id = m[2] & 7;
	int status = -1;
	char number[48] = "";
	bool incoming = m[1] == CALL_COMING_IND;
	for (ssize_t i = 4; i + 2 <= n && m[i + 1] >= 2 && i + m[i + 1] <= n; i += m[i + 1]) {
		const uint8_t *sb = m + i;
		if (sb[0] == CALL_STATUS)
			status = sb[2];
		else if (sb[0] == CALL_ORIGIN_ADDRESS) {
			call_address(sb, sb[1], number, sizeof(number));
			incoming = true;
		} else if (sb[0] == CALL_DESTINATION_ADDRESS && !number[0])
			call_address(sb, sb[1], number, sizeof(number));
		else if (sb[0] == CALL_CAUSE && sb[1] >= 4 && sb[3])
			logf_("call %d: cause type %u, cause %02x", id, sb[2], sb[3]);
	}
	if (m[1] == CALL_COMING_IND && status < 0)
		status = 0x02;
	switch (m[1]) {
	case CALL_STATUS_IND:
	case CALL_COMING_IND:
	case CALL_MO_ALERT_IND:
	case CALL_MT_ALERT_IND:
		break;
	case CALL_RELEASE_IND:
		break;
	case CALL_TERMINATED_IND:
		if (status < 0)
			status = 0x0f;
		break;
	case 0x10:	/* sent around a call's start and end, no use for it yet */
		return;
	default: {
		char hx[3 * 32 + 1] = "";
		for (ssize_t i = 0; i < n && i < 32; i++)
			snprintf(hx + 3 * i, 4, " %02x", m[i]);
		logf_("call server message %02x ignored (%zd bytes:%s)", m[1], n, hx);
		return;
	}
	}
	if (!id)
		return;
	if (call.id != id) {	/* a new call; the tail of an ended one is not */
		if (status < 0 || status == 0x00 || status == 0x09 || status == 0x0a || status == 0x0f)
			return;
		memset(&call, 0, sizeof(call));
		call.id = id;
		call.incoming = incoming;
		call.start = time(NULL);
	}
	if (incoming)
		call.incoming = true;
	if (number[0])
		snprintf(call.number, sizeof(call.number), "%s", number);
	if (status >= 0 && status != call.status) {
		call.status = status;
		if (status == 0x08 && !call.since)
			call.since = time(NULL);
		logf_("call %d %s: %s %s", id, call.incoming ? "from" : "to", call.number,
		      status < (int)(sizeof(call_states) / sizeof(call_states[0])) ? call_states[status] : "?");
	}
	if (call.status == 0x00 || call.status == 0x0f) {
		call_log_end();
		call.id = 0;
	}
	call_write();
}

/* The speech path. Under Symbian its audio policy told the firmware's audio server (resource 0x0b)
 * where a call's speech goes; without it the firmware switches the earpiece codec on and off again
 * and the call stays silent. As the E6 runtime does (upstream modem-call/modem-answer): register an
 * audio application once the call is answered, send one control message (0c = the output, 0d = 1 for
 * the microphone), unregister when the call is over. `e72-phoned route <n>` changes the output
 * during a call (development). */
#define PN_AUDIO 0x0b
#define AUDIO_REGISTER_REQ 0x00
#define AUDIO_REGISTER_RESP 0x01
#define AUDIO_UNREGISTER_REQ 0x04
#define AUDIO_UNREGISTER_RESP 0x05
#define AUDIO_CONTROL_REQ 0x14
#define AUDIO_CONTROL_RESP 0x15
static int audio_app;		/* registered application, 0 = none */
static int audio_output = 1;	/* control 0c */
/* Development: `e72-phoned ctl <id> <value>` adds one sub-block to the control message (-1 = none). The
 * firmware refuses some ids for the whole message (1e, the speech codec class: reply 16 <app> 04). */

static const char *audio_control(void)
{
	/* the values Symbian leaves in a call (RAM dump in a Symbian call, parameter table c6821a8c, function 5 =
	 * parameter 0x1d + id): 0d = 1 and 0e = 0 (E6 had 0e = 1 and 05 = 0x21: the uplink stayed silent) */
	static const uint8_t set[9][2] = {{0x00, 1}, {0x02, 1}, {0x07, 1}, {0x08, 1}, {0x0c, 0}, {0x06, 1}, {0x05, 0}, {0x0d, 1}, {0x0e, 0}};
	int n = audio_extra_id >= 0 ? 10 : 9;
	uint8_t m[8 + 10 * 8] = {0, AUDIO_CONTROL_REQ, (uint8_t)audio_app, 0x05, 0, 0, 0, (uint8_t)n}, r[64];
	for (int i = 0; i < n; i++) {
		uint8_t *sb = m + 8 + 8 * i;
		sb[0] = 0x03;
		sb[1] = 8;
		if (i == 9) {
			sb[2] = (uint8_t)audio_extra_id;
			sb[5] = (uint8_t)audio_extra_val;
			continue;
		}
		sb[2] = set[i][0];
		sb[5] = set[i][0] == 0x0c ? (uint8_t)audio_output : set[i][1];
	}
	ssize_t k = request(PN_AUDIO, m, 8 + 8 * (size_t)n, AUDIO_CONTROL_RESP, r, sizeof(r), 3000);
	if (k < 4)
		return "no response from the audio server";
	if (r[3]) {
		static char why[48];
		snprintf(why, sizeof(why), "audio server status %02x", r[3]);
		return why;
	}
	return NULL;
}

/* The call volume: control function 1, id 0 = parameter 03, levels 0..9. The firmware turns it into the
 * DSP speech gain (parameter 04): 0 = -44 dB, 1 = -40, 2 = -32, 3 = -28, then +4 dB a step up to
 * 9 = -4 dB; 10 and up are refused. Symbian had 9 in a call, the E6 set (no function 1) left 1.
 * Kept in /etc/e72-call.conf (VOLUME=n); `e72-phoned volume <0..9|+|->`, the side keys in e72shell. */
#define CALL_CONF "/etc/e72-call.conf"
#define CALL_VOLUME_MAX 9
static int call_volume = 7;

static void call_volume_load(void)
{
	FILE *f = fopen(CALL_CONF, "r");
	char l[64];
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, "VOLUME=", 7))
			call_volume = atoi(l + 7);
	if (f)
		fclose(f);
	if (call_volume < 0)
		call_volume = 0;
	if (call_volume > CALL_VOLUME_MAX)
		call_volume = CALL_VOLUME_MAX;
}

static void call_volume_save(void)
{
	FILE *f = fopen(CALL_CONF ".tmp", "w");
	if (!f)
		return;
	fprintf(f, "VOLUME=%d\n", call_volume);
	if (fclose(f) == 0)
		rename(CALL_CONF ".tmp", CALL_CONF);
}

static const char *audio_volume(void)
{
	uint8_t m[16] = {0, AUDIO_CONTROL_REQ, (uint8_t)audio_app, 0x01, 0, 0, 0, 1,
			 0x03, 8, 0x00, 0, 0, (uint8_t)call_volume, 0, 0}, r[64];
	ssize_t k = request(PN_AUDIO, m, sizeof(m), AUDIO_CONTROL_RESP, r, sizeof(r), 3000);
	if (k < 4)
		return "no response from the audio server";
	return r[3] ? "refused by the audio server" : NULL;
}

/* "volume <0..9|+|->": the new level, applied at once during a call */
static int call_volume_set(const char *arg)
{
	int v = call_volume;
	if (*arg == '+')
		v++;
	else if (*arg == '-')
		v--;
	else if (*arg >= '0' && *arg <= '9')
		v = atoi(arg);
	if (v < 0)
		v = 0;
	if (v > CALL_VOLUME_MAX)
		v = CALL_VOLUME_MAX;
	if (v != call_volume) {
		call_volume = v;
		call_volume_save();
		audio_state_write();
		if (audio_app > 0) {
			const char *err = audio_volume();
			logf_("speech: volume %d%s%s", call_volume, err ? ": " : "", err ? err : "");
		}
	}
	return call_volume;
}

/* message 6b, the handset mode: see audio_sync() */
#define AUDIO_HANDSET_REQ 0x6b
#define AUDIO_HANDSET_RESP 0x6c
static int audio_handset = -1;	/* last value sent, -1 = unknown */

/* The loudspeaker in a call (hands-free). Symbian's values (RAM dumps taken in a Symbian call, earpiece and
 * loudspeaker): handset mode 6b 0 (below), control f5 id 09 = 7 (the earpiece: 1), f6 id 01 = 0x0d (0),
 * f0 id 01 = 9 (8), f4 id 0c = 1 (3). Control 0c, the playback output, does not move the speech.
 * Every call starts on the earpiece; `e72-phoned speaker on|off|toggle`. */
static bool audio_speaker;

static const char *audio_set1(uint8_t function, uint8_t id, int value)
{
	uint8_t m[16] = {0, AUDIO_CONTROL_REQ, (uint8_t)audio_app, function, 0, 0, 0, 1,
			 0x03, 8, id, 0, (uint8_t)(value >> 8), (uint8_t)value, 0, 0}, r[64];
	ssize_t k = request(PN_AUDIO, m, sizeof(m), AUDIO_CONTROL_RESP, r, sizeof(r), 3000);
	if (k < 4)
		return "no response from the audio server";
	return r[3] ? "refused by the audio server" : NULL;
}

static const char *audio_output_set(void)
{
	static const struct { uint8_t function, id; int earpiece, speaker; } out[] = {
		{6, 0x01, 0x00, 0x0d}, {5, 0x09, 1, 7}, {0, 0x01, 8, 9}, {4, 0x0c, 3, 1},
	};
	const char *err = NULL;
	for (unsigned i = 0; i < sizeof(out) / sizeof(out[0]) && !err; i++)
		err = audio_set1(out[i].function, out[i].id, audio_speaker ? out[i].speaker : out[i].earpiece);
	return err;
}

/* "speaker on|off|toggle": "on" / "off" (the state), or the error. During a call: the handset mode, then
 * the output controls, as Symbian orders them (6b first) */
static const char *call_speaker_set(const char *arg)
{
	static char why[64];
	bool want = audio_speaker;
	if (!strncmp(arg, "on", 2))
		want = true;
	else if (!strncmp(arg, "off", 3))
		want = false;
	else if (!strncmp(arg, "toggle", 6))
		want = !audio_speaker;
	if (want == audio_speaker)
		return audio_speaker ? "on" : "off";
	if (audio_app <= 0)
		return "no call";
	audio_speaker = want;
	uint8_t m[] = {0, AUDIO_HANDSET_REQ, !want, 0x00}, r[16];
	if (request(PN_AUDIO, m, sizeof(m), AUDIO_HANDSET_RESP, r, sizeof(r), 3000) >= 3)
		audio_handset = !want;
	const char *err = audio_output_set();
	logf_("speech: %s%s%s", want ? "loudspeaker" : "earpiece", err ? ": " : "", err ? err : "");
	audio_state_write();
	if (err) {
		snprintf(why, sizeof(why), "%s", err);
		return why;
	}
	return want ? "on" : "off";
}

/* The microphone off during a call: control f5 id 0d = 0 (1 = on, Symbian's value in a call); every call
 * starts with it on. `e72-phoned mute on|off|toggle`. */
static bool audio_mute;

static const char *call_mute_set(const char *arg)
{
	static char why[64];
	bool want = audio_mute;
	if (!strncmp(arg, "on", 2))
		want = true;
	else if (!strncmp(arg, "off", 3))
		want = false;
	else if (!strncmp(arg, "toggle", 6))
		want = !audio_mute;
	if (want == audio_mute)
		return audio_mute ? "on" : "off";
	if (audio_app <= 0)
		return "no call";
	const char *err = audio_set1(5, 0x0d, want ? 0 : 1);
	logf_("speech: microphone %s%s%s", want ? "off" : "on", err ? ": " : "", err ? err : "");
	if (err) {
		snprintf(why, sizeof(why), "%s", err);
		return why;
	}
	audio_mute = want;
	audio_state_write();
	return want ? "on" : "off";
}

/* /run/e72-phoned.audio: "speaker <0|1> mute <0|1> volume <0..9>" for the shell's call screen */
#define AUDIO_F VAR_RUN "/e72-phoned.audio"
static void audio_state_write(void)
{
	char b[64];
	int l = snprintf(b, sizeof(b), "speaker %d mute %d volume %d\n", audio_speaker, audio_mute, call_volume);
	write_file(AUDIO_F, b, l);
}

/* called from the main loop (not from an indication handler: no request inside another one) */
/* Message 6b <on> -> 6c: Symbian has 1 in [c6829894] for the whole call and 0 at idle. With 1 the
 * firmware's codec driver picks the earpiece mode with the digital microphones (c6309294 -> mode 3);
 * with 0 the earpiece only (mode 2), and the far end hears silence. Set from the first sign of a
 * call (it must be there before the speech path starts), cleared when no call is left. */

static void audio_sync(void)
{
	bool want = call.id && (call.status == 0x07 || call.status == 0x08);
	if ((!call.id || call.status == 0x00 || call.status == 0x0f) && (audio_speaker || audio_mute)) {
		audio_speaker = audio_mute = false;	/* the next call: earpiece, microphone on */
		audio_state_write();
	}
	bool handset = call.id && call.status != 0x00 && call.status != 0x0f && !audio_speaker;
	uint8_t r[64];
	if (handset != (audio_handset == 1)) {
		uint8_t m[] = {0, AUDIO_HANDSET_REQ, handset, 0x00};
		ssize_t k = request(PN_AUDIO, m, sizeof(m), AUDIO_HANDSET_RESP, r, sizeof(r), 3000);
		audio_handset = k >= 3 ? handset : -1;
		if (k < 3)
			logf_("speech: handset mode %d: no response", handset);
	}
	if (want && !audio_app) {
		uint8_t m[] = {0, AUDIO_REGISTER_REQ, 0x01, 0x00};
		ssize_t k = request(PN_AUDIO, m, sizeof(m), AUDIO_REGISTER_RESP, r, sizeof(r), 3000);
		if (k < 4 || !r[2] || r[3]) {
			logf_("speech: audio server registration failed (%s)", k < 4 ? "no response" : "refused");
			audio_app = -1;	/* not again for this call */
			return;
		}
		audio_app = r[2];
		const char *err = audio_control();
		logf_("speech: app %02x, output %d %s%s", audio_app, audio_output, err ? "not set: " : "set", err ? err : "");
		const char *verr = audio_volume();
		logf_("speech: volume %d%s%s", call_volume, verr ? ": " : "", verr ? verr : "");
		const char *oerr = audio_output_set();
		logf_("speech: %s%s%s", audio_speaker ? "loudspeaker" : "earpiece", oerr ? ": " : "", oerr ? oerr : "");
	} else if (!want && audio_app) {
		if (audio_app > 0) {
			uint8_t m[] = {0, AUDIO_UNREGISTER_REQ, (uint8_t)audio_app, 0x00, 0x00};
			request(PN_AUDIO, m, sizeof(m), AUDIO_UNREGISTER_RESP, r, sizeof(r), 3000);
			logf_("speech: released");
		}
		audio_app = 0;
	}
}

static const char *audio_route(const char *arg)
{
	char *e;
	long v = strtol(arg, &e, 0);
	if (e == arg || v < 0 || v > 255)
		return "bad output";
	audio_output = (int)v;
	if (audio_app <= 0)
		return NULL;	/* used by the next call */
	const char *err = audio_control();
	logf_("speech: output %d %s%s", audio_output, err ? "not set: " : "set", err ? err : "");
	return err;
}

/* a call request; NULL or the reason */
static const char *call_request(uint8_t *m, size_t n, uint8_t resp)
{
	uint8_t r[128];
	ssize_t k = request(PN_CALL, m, n, resp, r, sizeof(r), 10000);
	if (k < 0)
		return "no response from the modem";
	for (ssize_t i = 4; i + 4 <= k && r[i + 1] >= 2; i += r[i + 1])
		if (r[i] == CALL_CAUSE && r[i + 3]) {
			static char why[48];
			snprintf(why, sizeof(why), "cause type %u, cause %02x", r[i + 2], r[i + 3]);
			/* a release answers with the cause it was given */
			if (!(resp == CALL_RELEASE_RESP && (r[i + 3] == CALL_CAUSE_RELEASE_BY_USER ||
							    r[i + 3] == CALL_CAUSE_BUSY_USER_REQUEST)))
				return why;
		}
	if (resp == CALL_CREATE_RESP && k >= 3 && (r[2] & 7)) {
		memset(&call, 0, sizeof(call));
		call.id = r[2] & 7;
		call.status = 0x01;
		call.start = time(NULL);
		call_write();
	}
	return NULL;
}

static const char *call_dial(const char *number)
{
	size_t len = strlen(number);
	if (!len || len > 20)
		return "bad number";
	for (size_t i = 0; i < len; i++)
		if (!strchr("+0123456789*#", number[i]))
			return "bad number";
	if (call.id)
		return "a call is in progress";
	/* "+<digits>": type international (0x11) and the digits without the '+' (with it the server refuses
	 * the address, cause 0x0c), as oFono's isimodem does */
	bool intl = number[0] == '+';
	const char *digits = number + intl;
	size_t dlen = len - intl;
	if (!dlen)
		return "bad number";
	size_t sub = (6 + 2 * dlen + 3) & ~(size_t)3;
	uint8_t m[64] = {0, CALL_CREATE_REQ, 0 /* no id */, 3,
			 CALL_MODE, 4, CALL_MODE_SPEECH, 0,
			 CALL_ORIGIN_INFO, 8, CALL_GSM_PRESENTATION_DEFAULT, 0, 0, 0, 0, 0,
			 CALL_DESTINATION_ADDRESS, (uint8_t)sub, intl ? 0x11 : 0x01, 0, 0, (uint8_t)dlen};
	for (size_t i = 0; i < dlen; i++)
		m[22 + 2 * i + 1] = (uint8_t)digits[i];
	const char *err = call_request(m, 16 + sub, CALL_CREATE_RESP);
	if (!err) {
		call.incoming = false;
		snprintf(call.number, sizeof(call.number), "%s", number);
		call_write();
	}
	return err;
}

static const char *call_answer(void)
{
	if (!call.id || !call.incoming)
		return "no incoming call";
	uint8_t m[] = {0, CALL_ANSWER_REQ, (uint8_t)call.id, 0};
	return call_request(m, sizeof(m), CALL_ANSWER_RESP);
}

/* an incoming call not answered yet is rejected (busy), any other one released */
static const char *call_hangup(void)
{
	if (!call.id)
		return "no call";
	bool reject = call.incoming && (call.status == 0x02 || call.status == 0x05 || call.status == 0x06);
	uint8_t m[] = {0, CALL_RELEASE_REQ, (uint8_t)call.id, 1, CALL_CAUSE, 4, CALL_CAUSE_TYPE_CLIENT,
		       reject ? CALL_CAUSE_BUSY_USER_REQUEST : CALL_CAUSE_RELEASE_BY_USER};
	return call_request(m, sizeof(m), CALL_RELEASE_RESP);
}

/* ---------------------------------------------------------------- client, main */

static int client_send(int argc, char **argv)
{
	static char req[TEXT_MAX + 64];
	size_t n = snprintf(req, sizeof(req), "send %s\n", argv[2]);
	if (argc > 3)
		for (int i = 3; i < argc && n + 1 < sizeof(req); i++)
			n += snprintf(req + n, sizeof(req) - n, "%s%s", i > 3 ? " " : "", argv[i]);
	else {
		ssize_t k;
		while (n + 1 < sizeof(req) && (k = read(0, req + n, sizeof(req) - 1 - n)) > 0)
			n += k;
		while (n && req[n - 1] == '\n')
			n--;
	}
	if (n >= sizeof(req))
		n = sizeof(req) - 1;
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = SOCK_F};
	if (c < 0 || connect(c, (void *)&a, sizeof(a)) < 0) {
		fprintf(stderr, "e72-phoned is not running (%s)\n", strerror(errno));
		return 1;
	}
	if (write(c, req, n) != (ssize_t)n)
		return 1;
	shutdown(c, SHUT_WR);
	char reply[128];
	ssize_t k = read(c, reply, sizeof(reply) - 1);
	reply[k > 0 ? k : 0] = 0;
	fputs(k > 0 ? reply : "error no reply\n", stdout);
	return strncmp(reply, "ok", 2) != 0;
}

static void on_signal(int s)
{
	(void)s;
	quit = 1;
}

static int client_call(const char *req)
{
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = SOCK_F};
	if (c < 0 || connect(c, (void *)&a, sizeof(a)) < 0) {
		fprintf(stderr, "e72-phoned is not running (%s)\n", strerror(errno));
		return 1;
	}
	if (write(c, req, strlen(req)) < 0)
		return 1;
	shutdown(c, SHUT_WR);
	char reply[128];
	ssize_t k = read(c, reply, sizeof(reply) - 1);
	reply[k > 0 ? k : 0] = 0;
	fputs(k > 0 ? reply : "error no reply\n", stdout);
	return strncmp(reply, "ok", 2) != 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "send"))
		return client_send(argc, argv);
	if (argc == 3 && !strcmp(argv[1], "dial")) {
		char req[64];
		snprintf(req, sizeof(req), "dial %s\n", argv[2]);
		return client_call(req);
	}
	if (argc == 2 && (!strcmp(argv[1], "answer") || !strcmp(argv[1], "hangup")))
		return client_call(argv[1]);
	if ((argc == 2 || argc == 3) && !strcmp(argv[1], "mute")) {
		char req[32];
		snprintf(req, sizeof(req), "mute %s\n", argc == 3 ? argv[2] : "");
		return client_call(req);
	}
	if ((argc == 2 || argc == 3) && !strcmp(argv[1], "speaker")) {
		char req[32];
		snprintf(req, sizeof(req), "speaker %s\n", argc == 3 ? argv[2] : "");
		return client_call(req);
	}
	if ((argc == 2 || argc == 3) && !strcmp(argv[1], "volume")) {
		char req[32];
		snprintf(req, sizeof(req), "volume %s\n", argc == 3 ? argv[2] : "");
		return client_call(req);
	}
	if ((argc == 3 || argc == 4) && !strcmp(argv[1], "vibra")) {
		char req[48];
		snprintf(req, sizeof(req), "vibra %s %s\n", argv[2], argc == 4 ? argv[3] : "");
		return client_call(req);
	}
	if (argc == 4 && !strcmp(argv[1], "ctl")) {
		char req[48];
		snprintf(req, sizeof(req), "ctl %s %s\n", argv[2], argv[3]);
		return client_call(req);
	}
	if (argc == 3 && !strcmp(argv[1], "route")) {
		char req[32];
		snprintf(req, sizeof(req), "route %s\n", argv[2]);
		return client_call(req);
	}
	if (argc >= 4 && !strcmp(argv[1], "isi")) {
		char req[256];
		size_t l = 0;
		for (int i = 1; i < argc && l + 8 < sizeof(req); i++)
			l += snprintf(req + l, sizeof(req) - l, "%s%s", i > 1 ? " " : "", argv[i]);
		return client_call(req);
	}
	foreground = argc > 1 && !strcmp(argv[1], "-f");
	call_volume_load();
	if (argc > 1 && !foreground) {
		fprintf(stderr, "usage: e72-phoned [-f] | send <number> [text...] | dial <number> | answer | hangup | route <output> | volume [0..9|+|-] | speaker|mute [on|off|toggle] | vibra <ms> [1..100]\n");
		return 2;
	}

	pn = socket(AF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	struct sockaddr_pn me = {.spn_family = AF_PHONET, .spn_obj = SMS_OBJ};
	if (pn < 0 || bind(pn, (void *)&me, sizeof(me)) < 0) {
		fprintf(stderr, "e72-phoned: Phonet object %02x: %s\n", SMS_OBJ, strerror(errno));
		return 1;
	}
	unlink(SOCK_F);
	int ctl = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = SOCK_F};
	if (ctl < 0 || bind(ctl, (void *)&a, sizeof(a)) < 0 || listen(ctl, 4) < 0) {
		fprintf(stderr, "e72-phoned: %s: %s\n", SOCK_F, strerror(errno));
		return 1;
	}
	chmod(SOCK_F, 0600);

	if (!foreground) {
		if (fork() > 0)
			return 0;
		setsid();
		int fd = open(LOG_F, O_WRONLY | O_CREAT | O_APPEND, 0600);
		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
			close(fd);
		}
		fd = open("/dev/null", O_RDONLY);
		if (fd >= 0)
			dup2(fd, 0);
	}
	FILE *pf = fopen(PID_F, "w");
	if (pf) {
		fprintf(pf, "%d\n", getpid());
		fclose(pf);
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGPIPE, SIG_IGN);
	mkdirs(SMS_DIR "/inbox");
	mkdirs(SMS_DIR "/sent");
	mkdirs(SMS_DIR "/parts");
	audio_state_write();
	drop_old_parts();
	update_state();
	logf_("e72-phoned started, Phonet object %02x", SMS_OBJ);

	/* the route normally already points at this object (kept from Symbian); a SET from here makes
	 * sure of it where it does not: SMS_ERR_PP_RESERVED (04) is the expected answer otherwise */
	uint8_t rq[] = {0, SMS_PP_ROUTING_REQ, 0x01, 1, SMS_GSM_ROUTING, 8, 0x06, 0x06, 0, 0, 0, 0}, r[64];
	ssize_t k = request(PN_SMS, rq, sizeof(rq), SMS_PP_ROUTING_RESP, r, sizeof(r), 3000);
	logf_("routing: %s %02x", k >= 3 ? "response" : "no response", k >= 3 ? r[2] : 0);
	bool routed = k >= 3;	/* at boot phonet0 may not be up yet: asked again every minute */
	call_write();
	if (routed)
		call_subscribe();

	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (in >= 0 && inotify_add_watch(in, SMS_DIR "/inbox", IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE) < 0) {
		close(in);
		in = -1;
	}
	while (!quit) {
		struct pollfd p[3] = {{.fd = pn, .events = POLLIN}, {.fd = ctl, .events = POLLIN},
				      {.fd = in, .events = POLLIN}};
		int pr = poll(p, 3, vibra_tick(60000));
		vibra_tick(0);
		if (pr < 0)
			continue;
		if (!pr && !routed) {
			k = request(PN_SMS, rq, sizeof(rq), SMS_PP_ROUTING_RESP, r, sizeof(r), 3000);
			routed = k >= 3;
			if (routed) {
				logf_("routing: response %02x", r[2]);
				call_subscribe();
			}
			continue;
		}
		if (p[2].revents & POLLIN) {
			char ev[1024];
			while (read(in, ev, sizeof(ev)) > 0)
				;
			update_state();
		}
		if (p[0].revents & POLLIN) {
			uint8_t m[1024];
			struct sockaddr_pn from;
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(pn, m, sizeof(m), 0, (void *)&from, &fl);
			if (n > 0)
				handle_isi(m, n, &from);
		}
		if (p[1].revents & POLLIN) {
			int c = accept(ctl, NULL, NULL);
			if (c >= 0) {
				control(c);
				close(c);
			}
		}
		audio_sync();
	}
	if (vibra_off_at)
		vibra_send(0);
	logf_("e72-phoned stopped");
	unlink(SOCK_F);
	unlink(PID_F);
	return 0;
}
