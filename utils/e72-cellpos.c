/* SPDX-License-Identifier: MIT */
/* e72-cellpos: an approximate position from the cell network (and Wi-Fi), for the GPS screen while the GPS
 * has no fix of its own.
 *
 * The modem firmware does not locate the phone from its cell (its network-assisted modes need the operator's
 * positioning centre; tried 2026-12-11: a plain GPS session). So the serving cell (the network server, ISI
 * resource 0x0a: NET_CELL_INFO_GET_REQ 0x40 -> NET_CELL_INFO_GET_RESP 0x41, sub-block NET_GSM_CELL_INFO
 * 0x46: LAC, cell id, bands, PLMN as 3GPP 24.008 BCD) is looked up:
 *   1. in a database on the card, /card/linux/cellpos/cells.bin, made from OpenCellID's CSV (`import`, or
 *      `fetch` with the user's own OpenCellID token, which is not kept): nothing leaves the phone;
 *   2. if it is not there and /etc/e72-cellpos.conf has ONLINE=on, at BeaconDB (api.beacondb.net, the
 *      Mozilla Location Service protocol): the cell and the Wi-Fi access points in view (wpa_supplicant's
 *      scan; networks named "..._nomap" are left out), "considerIp": false, through curl (stdin, not argv).
 *      At most once per 5 minutes for the same cell.
 * The result: /run/e72-cellpos.state, 0600 (it holds the position): "source opencellid|beacondb|none",
 * "time <unix>", "lat", "lon", "accuracy <m>", "radio gsm", or "error <why>". Cell identities are private:
 * printed only with -v, never written.
 *
 *   e72-cellpos [-v]                 look up now, print the state (stdout) and write the state file
 *   e72-cellpos import <csv[.gz]>    build the database (OpenCellID columns: radio,mcc,net,area,cell,unit,
 *                                    lon,lat,range,...), replacing the old one
 *   e72-cellpos fetch <token> [mcc]  download OpenCellID's file for a country (default: the serving cell's)
 *                                    and import it
 * Config /etc/e72-cellpos.conf (e72shell Settings -> GPS): CELLPOS=on|off (default on), ONLINE=on|off
 * (default off). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/phonet.h>

#ifndef AF_PHONET
#define AF_PHONET 35
#endif
#define PN_NETWORK 0x0a
#define NET_CELL_INFO_GET_REQ 0x40
#define NET_CELL_INFO_GET_RESP 0x41
#define NET_GSM_CELL_INFO 0x46
#ifndef DB_DIR
#define DB_DIR "/card/linux/cellpos"
#endif
#define DB_FILE DB_DIR "/cells.bin"
#define CONF "/etc/e72-cellpos.conf"
#define STATE_F "/run/e72-cellpos.state"
#define ONLINE_URL "https://api.beacondb.net/v1/geolocate"
#define ONLINE_EVERY 300
#define DB_MAGIC "E72CELL1"

enum { R_GSM = 1, R_UMTS = 2, R_LTE = 3, R_CDMA = 4 };

/* 24 bytes, sorted by (mcc, mnc, lac, cid, radio) */
struct rec {
	uint16_t mcc, mnc;
	uint32_t lac, cid;
	int32_t lat, lon;	/* 1e-7 degrees */
	uint16_t range;		/* metres, capped */
	uint8_t radio, pad;
};

struct cell {
	int radio;
	unsigned mcc, mnc, lac, cid;
	int mnc3;		/* three-digit MNC */
};

static int verbose;

static void die(const char *f, const char *a)
{
	fprintf(stderr, "e72-cellpos: ");
	fprintf(stderr, f, a);
	fputc('\n', stderr);
	exit(1);
}

static int conf_bool(const char *key, int def)
{
	FILE *f = fopen(CONF, "r");
	char l[64];
	size_t k = strlen(key);
	int v = def;
	while (f && fgets(l, sizeof(l), f))
		if (!strncmp(l, key, k) && l[k] == '=')
			v = !strncmp(l + k + 1, "on", 2);
	if (f)
		fclose(f);
	return v;
}

/* ---- the serving cell from the modem ---- */
static int bcd(unsigned d) { return d <= 9 ? (int)d : -1; }
static int serving_cell(struct cell *c)
{
	int pn = socket(AF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	struct sockaddr_pn me = {.spn_family = AF_PHONET}, to = {.spn_family = AF_PHONET, .spn_resource = PN_NETWORK};
	if (pn < 0 || bind(pn, (struct sockaddr *)&me, sizeof(me)))
		return -1;
	uint8_t q[] = {0x5c, NET_CELL_INFO_GET_REQ}, m[256];
	if (sendto(pn, q, sizeof(q), 0, (struct sockaddr *)&to, sizeof(to)) != (ssize_t)sizeof(q)) {
		close(pn);
		return -1;
	}
	ssize_t n = -1;
	for (int left = 3000; left > 0; left -= 100) {
		struct pollfd p = {.fd = pn, .events = POLLIN};
		if (poll(&p, 1, 100) <= 0)
			continue;
		n = recv(pn, m, sizeof(m), 0);
		if (n >= 4 && m[0] == q[0] && m[1] == NET_CELL_INFO_GET_RESP)
			break;
		n = -1;
	}
	close(pn);
	if (n < 4 || m[2] != 0)
		return -2;
	for (ssize_t i = 4; i + 2 <= n && m[i + 1] >= 2; i += m[i + 1]) {
		const uint8_t *s = m + i;
		if (s[0] != NET_GSM_CELL_INFO || s[1] < 15 || i + 15 > n)
			continue;
		const uint8_t *o = s + 12;	/* 24.008: MCC2 MCC1 | MNC3 MCC3 | MNC2 MNC1 */
		int d[6] = {bcd(o[0] & 15), bcd(o[0] >> 4), bcd(o[1] & 15), bcd(o[2] & 15), bcd(o[2] >> 4), bcd(o[1] >> 4)};
		if (d[0] < 0 || d[1] < 0 || d[2] < 0 || d[3] < 0 || d[4] < 0)
			return -3;
		c->radio = R_GSM;
		c->mcc = (unsigned)(d[0] * 100 + d[1] * 10 + d[2]);
		c->mnc3 = d[5] >= 0;
		c->mnc = (unsigned)(c->mnc3 ? d[3] * 100 + d[4] * 10 + d[5] : d[3] * 10 + d[4]);
		c->lac = (unsigned)(s[2] << 8 | s[3]);
		c->cid = (uint32_t)s[4] << 24 | (uint32_t)s[5] << 16 | (uint32_t)s[6] << 8 | s[7];
		return 0;
	}
	return -4;	/* no GSM cell info: WCDMA's layout is not known yet */
}

/* ---- the database ---- */
static int rec_cmp(const void *a, const void *b)
{
	const struct rec *x = a, *y = b;
	if (x->mcc != y->mcc) return x->mcc < y->mcc ? -1 : 1;
	if (x->mnc != y->mnc) return x->mnc < y->mnc ? -1 : 1;
	if (x->lac != y->lac) return x->lac < y->lac ? -1 : 1;
	if (x->cid != y->cid) return x->cid < y->cid ? -1 : 1;
	return (int)x->radio - (int)y->radio;
}

static int radio_of(const char *s)
{
	return !strcmp(s, "GSM") ? R_GSM : !strcmp(s, "UMTS") ? R_UMTS : !strcmp(s, "LTE") ? R_LTE : !strcmp(s, "CDMA") ? R_CDMA : 0;
}

static int import(const char *path)
{
	char cmd[512];
	size_t pl = strlen(path);
	FILE *in;
	if (pl > 3 && !strcmp(path + pl - 3, ".gz")) {
		if (strchr(path, '\'') || pl > 400)
			die("%s: an awkward file name", path);
		snprintf(cmd, sizeof(cmd), "zcat '%s'", path);
		in = popen(cmd, "r");
	} else
		in = fopen(path, "r");
	if (!in)
		die("%s: cannot read", path);
	size_t cap = 65536, n = 0, bad = 0;
	struct rec *r = malloc(cap * sizeof(*r));
	char l[512];
	while (r && fgets(l, sizeof(l), in)) {
		char radio[8];
		unsigned mcc, mnc, lac;
		unsigned long cid, unit;
		double lon, lat, range;
		if (sscanf(l, "%7[^,],%u,%u,%u,%lu,%lu,%lf,%lf,%lf", radio, &mcc, &mnc, &lac, &cid, &unit, &lon, &lat, &range) != 9 ||
		    !radio_of(radio) || mcc > 999 || mnc > 999 || cid > 0xffffffffUL || lat < -90 || lat > 90 || lon < -180 || lon > 180) {
			bad++;	/* the header line, CDMA rows of another shape */
			continue;
		}
		if (n == cap) {
			cap *= 2;
			struct rec *t = realloc(r, cap * sizeof(*r));
			if (!t)
				die("%s: out of memory", path);
			r = t;
		}
		r[n++] = (struct rec){.mcc = (uint16_t)mcc, .mnc = (uint16_t)mnc, .lac = lac, .cid = (uint32_t)cid,
				      .lat = (int32_t)(lat * 1e7), .lon = (int32_t)(lon * 1e7),
				      .range = (uint16_t)(range > 65535 ? 65535 : range < 0 ? 0 : range), .radio = (uint8_t)radio_of(radio)};
	}
	if (in != stdin && pl > 3 && !strcmp(path + pl - 3, ".gz"))
		pclose(in);
	else
		fclose(in);
	if (!r || !n)
		die("%s: no cells in it", path);
	qsort(r, n, sizeof(*r), rec_cmp);
	mkdir(DB_DIR, 0755);
	FILE *o = fopen(DB_FILE ".tmp", "wb");
	uint32_t cnt = (uint32_t)n;
	if (!o || fwrite(DB_MAGIC, 8, 1, o) != 1 || fwrite(&cnt, 4, 1, o) != 1 || fwrite(r, sizeof(*r), n, o) != n || fclose(o))
		die("%s: cannot write", DB_FILE);
	rename(DB_FILE ".tmp", DB_FILE);
	printf("%zu cells in %s (%zu lines skipped)\n", n, DB_FILE, bad);
	free(r);
	return 0;
}

/* the cell's record (any radio of that id; the serving one's first): 1 found */
static int db_find(const struct cell *c, struct rec *out, unsigned *total)
{
	FILE *f = fopen(DB_FILE, "rb");
	char magic[8];
	uint32_t n = 0;
	*total = 0;
	if (!f)
		return -1;
	if (fread(magic, 8, 1, f) != 1 || memcmp(magic, DB_MAGIC, 8) || fread(&n, 4, 1, f) != 1) {
		fclose(f);
		return -1;
	}
	*total = n;
	struct rec key = {.mcc = (uint16_t)c->mcc, .mnc = (uint16_t)c->mnc, .lac = c->lac, .cid = c->cid, .radio = 0};
	long lo = 0, hi = (long)n;	/* the first record >= key (radio 0 sorts first) */
	while (lo < hi) {
		long mid = (lo + hi) / 2;
		struct rec r;
		if (fseek(f, 12 + mid * (long)sizeof(r), SEEK_SET) || fread(&r, sizeof(r), 1, f) != 1)
			break;
		if (rec_cmp(&r, &key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	int found = 0;
	for (long i = lo; i < (long)n && i < lo + 5; i++) {
		struct rec r;
		if (fseek(f, 12 + i * (long)sizeof(r), SEEK_SET) || fread(&r, sizeof(r), 1, f) != 1)
			break;
		if (r.mcc != key.mcc || r.mnc != key.mnc || r.lac != key.lac || r.cid != key.cid)
			break;
		if (!found || r.radio == c->radio)
			*out = r;
		found = 1;
	}
	fclose(f);
	return found;
}

/* ---- online: BeaconDB ---- */
/* the access points in view: "bssid\tfreq\tsignal\tflags\tssid" lines of wpa_cli scan_results */
static size_t wifi_json(char *b, size_t size)
{
	FILE *p = popen("wpa_cli -i wlan0 scan_results 2>/dev/null", "r");
	char l[256];
	size_t k = 0;
	int count = 0;
	while (p && fgets(l, sizeof(l), p)) {
		char bssid[18], ssid[128] = "";
		int freq, sig;
		if (sscanf(l, "%17[0-9a-fA-F:]\t%d\t%d\t%*s\t%127[^\n]", bssid, &freq, &sig, ssid) < 3 || strlen(bssid) != 17)
			continue;
		if (strstr(ssid, "_nomap"))
			continue;	/* the owner asked not to be mapped */
		int w = snprintf(b + k, size - k, "%s{\"macAddress\":\"%s\",\"signalStrength\":%d,\"frequency\":%d}",
				 count ? "," : "", bssid, sig, freq);
		if (w < 0 || (size_t)w >= size - k)
			break;
		k += (size_t)w;
		count++;
	}
	if (p)
		pclose(p);
	return count >= 2 ? k : 0;	/* one access point alone is not used by the service */
}

static double json_num(const char *s, const char *key, int *ok)
{
	const char *p = strstr(s, key);
	*ok = 0;
	if (!p)
		return 0;
	p += strlen(key);
	while (*p == ' ' || *p == ':' || *p == '"')
		p++;
	char *e;
	double v = strtod(p, &e);
	*ok = e != p;
	return v;
}

static int online(const struct cell *c, double *lat, double *lon, double *acc, char *err, size_t en)
{
	char body[8192], wifi[6144];
	size_t w = wifi_json(wifi, sizeof(wifi));
	snprintf(body, sizeof(body),
		 "{\"considerIp\":false,\"cellTowers\":[{\"radioType\":\"gsm\",\"mobileCountryCode\":%u,\"mobileNetworkCode\":%u,"
		 "\"locationAreaCode\":%u,\"cellId\":%u}]%s%s%s}",
		 c->mcc, c->mnc, c->lac, c->cid, w ? ",\"wifiAccessPoints\":[" : "", w ? wifi : "", w ? "]" : "");
	int in[2], out[2];
	if (pipe(in) || pipe(out)) {
		snprintf(err, en, "pipe");
		return -1;
	}
	pid_t p = fork();
	if (p == 0) {
		dup2(in[0], 0);
		dup2(out[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		if (nul >= 0)
			dup2(nul, 2);
		close(in[1]);
		close(out[0]);
		execlp("curl", "curl", "-s", "-m", "20", "-A", "e72-cellpos/1", "-H", "Content-Type: application/json",
		       "--data-binary", "@-", ONLINE_URL, (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	if (p < 0) {
		snprintf(err, en, "fork");
		return -1;
	}
	if (write(in[1], body, strlen(body)) < 0) {}
	close(in[1]);
	char r[2048];
	size_t k = 0;
	ssize_t got;
	while (k + 1 < sizeof(r) && (got = read(out[0], r + k, sizeof(r) - 1 - k)) > 0)
		k += (size_t)got;
	r[k] = 0;
	close(out[0]);
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) {
		snprintf(err, en, "no curl");
		return -1;
	}
	int a, b, d;
	*lat = json_num(r, "\"lat\"", &a);
	*lon = json_num(r, "\"lng\"", &b);
	*acc = json_num(r, "\"accuracy\"", &d);
	if (a && b && d)
		return w ? 2 : 1;	/* 2: with Wi-Fi */
	snprintf(err, en, strstr(r, "notFound") ? "not known online" : k ? "online: unexpected answer" : "online: no answer (network?)");
	return -1;
}

/* ---- the state file ---- */
static void write_state(const char *src, double lat, double lon, double acc, const char *err)
{
	char out[512];
	int k = snprintf(out, sizeof(out), "source %s\ntime %ld\n", src, (long)time(NULL));
	if (err)
		k += snprintf(out + k, sizeof(out) - (size_t)k, "error %s\n", err);
	else
		k += snprintf(out + k, sizeof(out) - (size_t)k, "lat %.6f\nlon %.6f\naccuracy %.0f\nradio gsm\n", lat, lon, acc);
	fputs(out, stdout);
	int fd = open(STATE_F ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	if (write(fd, out, (size_t)k) == k && !close(fd))
		rename(STATE_F ".tmp", STATE_F);
	else
		close(fd);
}

/* the last online answer for the same cell, if recent: no new request */
static int recent_online(void)
{
	FILE *f = fopen(STATE_F, "r");
	char l[64], src[16] = "";
	long t = 0;
	while (f && fgets(l, sizeof(l), f)) {
		sscanf(l, "source %15s", src);
		sscanf(l, "time %ld", &t);
	}
	if (f)
		fclose(f);
	return !strcmp(src, "beacondb") && time(NULL) - t < ONLINE_EVERY;
}

static int lookup(void)
{
	struct cell c;
	if (!conf_bool("CELLPOS", 1)) {
		write_state("none", 0, 0, 0, "off in Settings");
		return 1;
	}
	int e = serving_cell(&c);
	if (e) {
		write_state("none", 0, 0, 0, e == -1 ? "no modem (Phonet)" : e == -4 ? "no GSM cell (3G cell layout unknown)" : "no cell info");
		return 1;
	}
	if (verbose)
		fprintf(stderr, "serving cell: gsm %u-%0*u lac %u cid %u\n", c.mcc, c.mnc3 ? 3 : 2, c.mnc, c.lac, c.cid);
	struct rec r;
	unsigned total;
	int f = db_find(&c, &r, &total);
	if (f == 1) {
		write_state("opencellid", r.lat / 1e7, r.lon / 1e7, r.range ? r.range : 1000, NULL);
		return 0;
	}
	if (!conf_bool("ONLINE", 0)) {
		write_state("none", 0, 0, 0, f < 0 ? "no cell database (e72-cellpos fetch)" : "cell not in the database");
		return 1;
	}
	if (recent_online())	/* keep the last answer: a request at most every 5 minutes */
		return 0;
	double lat, lon, acc;
	char err[64];
	int o = online(&c, &lat, &lon, &acc, err, sizeof(err));
	if (o < 0) {
		write_state("none", 0, 0, 0, err);
		return 1;
	}
	if (verbose)
		fprintf(stderr, "online answer %s Wi-Fi\n", o == 2 ? "with" : "without");
	write_state("beacondb", lat, lon, acc, NULL);
	return 0;
}

static int fetch(const char *token, const char *mcc_arg)
{
	unsigned mcc;
	if (mcc_arg)
		mcc = (unsigned)atoi(mcc_arg);
	else {
		struct cell c;
		if (serving_cell(&c))
			die("%s", "no serving cell to take the country from: give the MCC");
		mcc = c.mcc;
	}
	for (const char *t = token; *t; t++)
		if (!((*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z') || (*t >= '0' && *t <= '9') || *t == '.' || *t == '-' || *t == '_'))
			die("%s", "the token has unexpected characters");
	mkdir(DB_DIR, 0755);
	char url[256], file[96];
	snprintf(url, sizeof(url), "https://opencellid.org/ocid/downloads?token=%s&type=mcc&file=%u.csv.gz", token, mcc);
	snprintf(file, sizeof(file), DB_DIR "/%u.csv.gz", mcc);
	printf("downloading OpenCellID's cells of MCC %u ...\n", mcc);
	fflush(stdout);
	int cfg[2];
	if (pipe(cfg))
		die("%s", "pipe");
	pid_t p = fork();
	if (p == 0) {	/* the URL (with the token) through curl's config on stdin, not in argv (ps) */
		dup2(cfg[0], 0);
		close(cfg[1]);
		execlp("curl", "curl", "-fsS", "-m", "600", "-A", "e72-cellpos/1", "-o", file, "-K", "-", (char *)NULL);
		_exit(127);
	}
	close(cfg[0]);
	dprintf(cfg[1], "url = \"%s\"\n", url);
	close(cfg[1]);
	int st;
	if (p < 0 || waitpid(p, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st))
		die("%s", "download failed (token? network? OpenCellID allows a few downloads a day)");
	return import(file);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "import"))
		return import(argv[2]);
	if ((argc == 3 || argc == 4) && !strcmp(argv[1], "fetch"))
		return fetch(argv[2], argc == 4 ? argv[3] : NULL);
	if (argc == 2 && !strcmp(argv[1], "-v"))
		verbose = 1;
	else if (argc != 1) {
		fprintf(stderr, "usage: e72-cellpos [-v] | import <csv[.gz]> | fetch <OpenCellID token> [mcc]\n");
		return 2;
	}
	return lookup();
}
