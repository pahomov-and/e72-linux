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

static int pn_send(const uint8_t *m, size_t n)
{
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = 0, .spn_resource = PN_SMS};
	if (sendto(pn, m, n, 0, (void *)&to, sizeof(to)) < 0) {
		logf_("send to the SMS server: %s", strerror(errno));
		return -1;
	}
	return 0;
}

static void handle_isi(const uint8_t *m, ssize_t n, const struct sockaddr_pn *from);

/* send a request and wait for the response with the same transaction id and message id `resp`;
 * everything else that arrives meanwhile is handled as usual */
static ssize_t request(uint8_t *m, size_t n, uint8_t resp, uint8_t *r, size_t rsz, int timeout_ms)
{
	m[0] = tid++;
	if (!tid)
		tid = 1;
	if (pn_send(m, n) < 0)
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
		    (from.spn_resource == PN_SMS || (from.spn_dev == 0 && from.spn_obj == sms_obj))) {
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
	pn_send(m, sizeof(m));	/* the response is logged by handle_isi */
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

static void handle_isi(const uint8_t *m, ssize_t n, const struct sockaddr_pn *from)
{
	if (from->spn_resource == PN_ATK && n >= 2 && m[1] == ATK_SMS_CONTROL_REQ) {
		atk_sms_control(m, from);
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
	ssize_t n = request(m, 12 + sb, SMS_MESSAGE_SEND_RESP, r, sizeof(r), 15000);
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
	if (strncmp(req, "send ", 5) || !nl)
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

int main(int argc, char **argv)
{
	if (argc >= 3 && !strcmp(argv[1], "send"))
		return client_send(argc, argv);
	foreground = argc > 1 && !strcmp(argv[1], "-f");
	if (argc > 1 && !foreground) {
		fprintf(stderr, "usage: e72-phoned [-f] | e72-phoned send <number> [text...]\n");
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
	drop_old_parts();
	update_state();
	logf_("e72-phoned started, Phonet object %02x", SMS_OBJ);

	/* the route normally already points at this object (kept from Symbian); a SET from here makes
	 * sure of it where it does not: SMS_ERR_PP_RESERVED (04) is the expected answer otherwise */
	uint8_t rq[] = {0, SMS_PP_ROUTING_REQ, 0x01, 1, SMS_GSM_ROUTING, 8, 0x06, 0x06, 0, 0, 0, 0}, r[64];
	ssize_t k = request(rq, sizeof(rq), SMS_PP_ROUTING_RESP, r, sizeof(r), 3000);
	logf_("routing: %s %02x", k >= 3 ? "response" : "no response", k >= 3 ? r[2] : 0);
	bool routed = k >= 3;	/* at boot phonet0 may not be up yet: asked again every minute */

	int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (in >= 0 && inotify_add_watch(in, SMS_DIR "/inbox", IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE) < 0) {
		close(in);
		in = -1;
	}
	while (!quit) {
		struct pollfd p[3] = {{.fd = pn, .events = POLLIN}, {.fd = ctl, .events = POLLIN},
				      {.fd = in, .events = POLLIN}};
		int pr = poll(p, 3, 60000);
		if (pr < 0)
			continue;
		if (!pr && !routed) {
			k = request(rq, sizeof(rq), SMS_PP_ROUTING_RESP, r, sizeof(r), 3000);
			routed = k >= 3;
			if (routed)
				logf_("routing: response %02x", r[2]);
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
	}
	logf_("e72-phoned stopped");
	unlink(SOCK_F);
	unlink(PID_F);
	return 0;
}
