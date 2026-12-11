/* SPDX-License-Identifier: MIT */
/* e72-loc.h: where the phone is without (or besides) the GPS: the serving cell, the Wi-Fi access points in
 * view, an OpenCellID database, what the phone has learned itself, and BeaconDB online. Header-only: shared by
 * e72-gps (the location service, -d) and e72-cellpos (the tool); each program is one C file. Needs -lm.
 *
 * Files (the rootfs, ext4: kept across boots; 0600/0700, they tell where the owner has been):
 *   /etc/e72-location.conf            LOCATION, GPS, INTERVAL, CELL, WIFI, ONLINE (on|off / seconds), TOKEN
 *                                     (OpenCellID); written by e72shell Settings. Before it: /etc/e72-gps.conf,
 *                                     /etc/e72-cellpos.conf (read when it is missing)
 *   /var/lib/e72-location/cells.bin   OpenCellID's cells of a country (e72-cellpos fetch | import)
 *   /var/lib/e72-location/learned.txt every cell and access point met: "C <radio-mcc-mnc-lac-cid>" or
 *                                     "W <bssid>", then lat lon wsum spread best n last; a "-" position = seen,
 *                                     not located yet. A position is the weighted mean of where the phone was
 *                                     when it saw the cell / access point: from a GPS fix (weight 1/acc^2) or,
 *                                     weaker, an online answer. Never sent anywhere.
 * BeaconDB (api.beacondb.net, the Mozilla Location Service protocol) only with ONLINE=on: the cell and the
 * access points in view ("..._nomap" ones left out), "considerIp": false, through curl with the body on stdin. */
#ifndef E72_LOC_H
#define E72_LOC_H
#include <errno.h>
#include <fcntl.h>
#include <math.h>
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
#ifndef LOC_DIR
#define LOC_DIR "/var/lib/e72-location"
#endif
#define LOC_LEARNED LOC_DIR "/learned.txt"
#define LOC_CELLDB LOC_DIR "/cells.bin"
#define LOC_CONF "/etc/e72-location.conf"
#define LOC_ONLINE_URL "https://api.beacondb.net/v1/geolocate"
#define LOC_DB_MAGIC "E72CELL1"
#define LOC_MAXAP 48
#define LOC_FN static __attribute__((unused))

/* ---------- configuration ---------- */
struct loc_conf {
	int location, gps, cell, wifi, online, interval;
	char token[80];
};
LOC_FN int loc_onoff(const char *v) { return !strncmp(v, "on", 2); }
LOC_FN void loc_conf_load(struct loc_conf *c)
{
	char l[160];
	*c = (struct loc_conf){.cell = 1, .wifi = 1, .interval = 1};
	FILE *f = fopen(LOC_CONF, "r");
	if (!f) {	/* before e72-location.conf: the GPS switch and the network lookup's own files */
		FILE *g = fopen("/etc/e72-gps.conf", "r"), *p = fopen("/etc/e72-cellpos.conf", "r");
		while (g && fgets(l, sizeof(l), g)) {
			if (!strncmp(l, "GPS=", 4))
				c->gps = c->location = loc_onoff(l + 4);
			else if (!strncmp(l, "INTERVAL=", 9))
				c->interval = atoi(l + 9);
		}
		while (p && fgets(l, sizeof(l), p)) {
			if (!strncmp(l, "CELLPOS=", 8))
				c->cell = loc_onoff(l + 8);
			else if (!strncmp(l, "ONLINE=", 7))
				c->online = loc_onoff(l + 7);
		}
		if (g)
			fclose(g);
		if (p)
			fclose(p);
	}
	while (f && fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if (!strncmp(l, "LOCATION=", 9)) c->location = loc_onoff(l + 9);
		else if (!strncmp(l, "GPS=", 4)) c->gps = loc_onoff(l + 4);
		else if (!strncmp(l, "INTERVAL=", 9)) c->interval = atoi(l + 9);
		else if (!strncmp(l, "CELL=", 5)) c->cell = loc_onoff(l + 5);
		else if (!strncmp(l, "WIFI=", 5)) c->wifi = loc_onoff(l + 5);
		else if (!strncmp(l, "ONLINE=", 7)) c->online = loc_onoff(l + 7);
		else if (!strncmp(l, "TOKEN=", 6)) snprintf(c->token, sizeof(c->token), "%.79s", l + 6);
	}
	if (f)
		fclose(f);
	if (c->gps)
		c->location = 1;
	if (c->interval < 1)
		c->interval = 1;
	if (c->interval > 60)
		c->interval = 60;
}

/* ---------- geometry ---------- */
LOC_FN double loc_dist(double la1, double lo1, double la2, double lo2)	/* metres, short distances */
{
	double y = (la2 - la1) * 111320.0, x = (lo2 - lo1) * 111320.0 * cos((la1 + la2) * M_PI / 360.0);
	return sqrt(x * x + y * y);
}

/* ---------- the serving cell (the network server, ISI resource 0x0a) ---------- */
struct loc_cell {
	int radio;		/* 1 GSM */
	unsigned mcc, mnc, lac, cid;
	int mnc3;
};
LOC_FN void loc_cell_key(const struct loc_cell *c, char *k, size_t n)
{
	snprintf(k, n, "%d-%u-%0*u-%u-%u", c->radio, c->mcc, c->mnc3 ? 3 : 2, c->mnc, c->lac, c->cid);
}
LOC_FN int loc_bcd(unsigned d) { return d <= 9 ? (int)d : -1; }
/* NET_CELL_INFO_GET_REQ 0x40 -> RESP 0x41: [2] status, [3] sub-blocks from [4]: NET_GSM_CELL_INFO 0x46 =
 * [id][len] LAC(2) cell id(4) bands(4) PLMN(3, 3GPP 24.008 BCD) ...; 0 ok, <0 none */
LOC_FN int loc_serving_cell(struct loc_cell *c)
{
	int pn = socket(AF_PHONET, SOCK_DGRAM, PN_PROTO_PHONET);
	struct sockaddr_pn me = {.spn_family = AF_PHONET}, to = {.spn_family = AF_PHONET, .spn_resource = 0x0a};
	if (pn < 0 || bind(pn, (struct sockaddr *)&me, sizeof(me))) {
		if (pn >= 0)
			close(pn);
		return -1;
	}
	uint8_t q[] = {0x5c, 0x40}, m[256];
	ssize_t n = -1;
	if (sendto(pn, q, sizeof(q), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(q))
		for (int left = 2000; left > 0; left -= 100) {
			struct pollfd p = {.fd = pn, .events = POLLIN};
			if (poll(&p, 1, 100) <= 0)
				continue;
			n = recv(pn, m, sizeof(m), 0);
			if (n >= 4 && m[0] == q[0] && m[1] == 0x41)
				break;
			n = -1;
		}
	close(pn);
	if (n < 4 || m[2] != 0)
		return -2;
	for (ssize_t i = 4; i + 2 <= n && m[i + 1] >= 2; i += m[i + 1]) {
		const uint8_t *s = m + i;
		if (s[0] != 0x46 || s[1] < 15 || i + 15 > n)
			continue;
		const uint8_t *o = s + 12;	/* MCC2 MCC1 | MNC3 MCC3 | MNC2 MNC1 */
		int d[6] = {loc_bcd(o[0] & 15), loc_bcd(o[0] >> 4), loc_bcd(o[1] & 15), loc_bcd(o[2] & 15), loc_bcd(o[2] >> 4),
			    loc_bcd(o[1] >> 4)};
		if (d[0] < 0 || d[1] < 0 || d[2] < 0 || d[3] < 0 || d[4] < 0)
			return -3;
		c->radio = 1;
		c->mcc = (unsigned)(d[0] * 100 + d[1] * 10 + d[2]);
		c->mnc3 = d[5] >= 0;
		c->mnc = (unsigned)(c->mnc3 ? d[3] * 100 + d[4] * 10 + d[5] : d[3] * 10 + d[4]);
		c->lac = (unsigned)(s[2] << 8 | s[3]);
		c->cid = (uint32_t)s[4] << 24 | (uint32_t)s[5] << 16 | (uint32_t)s[6] << 8 | s[7];
		return 0;
	}
	return -4;	/* no GSM cell info: WCDMA's layout is not known yet */
}

/* ---------- Wi-Fi: wpa_supplicant's scan results ---------- */
struct loc_ap {
	char bssid[18];
	int signal, freq;
};
LOC_FN void loc_wifi_scan_start(void)	/* a new scan; results a few seconds later */
{
	if (system("wpa_cli -i wlan0 scan >/dev/null 2>&1")) {}
}
LOC_FN int loc_wifi_scan(struct loc_ap *ap, int max)
{
	FILE *p = popen("wpa_cli -i wlan0 scan_results 2>/dev/null", "r");
	char l[256];
	int n = 0;
	while (p && fgets(l, sizeof(l), p)) {
		char bssid[18], ssid[128] = "";
		int freq, sig;
		if (sscanf(l, "%17[0-9a-fA-F:]\t%d\t%d\t%*s\t%127[^\n]", bssid, &freq, &sig, ssid) < 3 || strlen(bssid) != 17)
			continue;
		if (strstr(ssid, "_nomap") || n >= max)
			continue;	/* the owner asked not to be mapped */
		for (char *b = bssid; *b; b++)
			if (*b >= 'A' && *b <= 'F')
				*b = (char)(*b - 'A' + 'a');
		snprintf(ap[n].bssid, sizeof(ap[n].bssid), "%s", bssid);
		ap[n].signal = sig;
		ap[n].freq = freq;
		n++;
	}
	if (p)
		pclose(p);
	return n;
}

/* ---------- OpenCellID database (24-byte records sorted by mcc, mnc, lac, cid, radio) ---------- */
struct loc_rec {
	uint16_t mcc, mnc;
	uint32_t lac, cid;
	int32_t lat, lon;	/* 1e-7 degrees */
	uint16_t range;
	uint8_t radio, pad;
};
LOC_FN int loc_rec_cmp(const void *a, const void *b)
{
	const struct loc_rec *x = a, *y = b;
	if (x->mcc != y->mcc) return x->mcc < y->mcc ? -1 : 1;
	if (x->mnc != y->mnc) return x->mnc < y->mnc ? -1 : 1;
	if (x->lac != y->lac) return x->lac < y->lac ? -1 : 1;
	if (x->cid != y->cid) return x->cid < y->cid ? -1 : 1;
	return (int)x->radio - (int)y->radio;
}
LOC_FN int loc_db_count(void)
{
	FILE *f = fopen(LOC_CELLDB, "rb");
	char m[8];
	uint32_t n = 0;
	int r = -1;
	if (f) {
		if (fread(m, 8, 1, f) == 1 && !memcmp(m, LOC_DB_MAGIC, 8) && fread(&n, 4, 1, f) == 1)
			r = (int)n;
		fclose(f);
	}
	return r;
}
LOC_FN int loc_db_find(const struct loc_cell *c, struct loc_rec *out)
{
	FILE *f = fopen(LOC_CELLDB, "rb");
	char magic[8];
	uint32_t n = 0;
	if (!f)
		return -1;
	if (fread(magic, 8, 1, f) != 1 || memcmp(magic, LOC_DB_MAGIC, 8) || fread(&n, 4, 1, f) != 1) {
		fclose(f);
		return -1;
	}
	struct loc_rec key = {.mcc = (uint16_t)c->mcc, .mnc = (uint16_t)c->mnc, .lac = c->lac, .cid = c->cid};
	long lo = 0, hi = (long)n;
	while (lo < hi) {
		long mid = (lo + hi) / 2;
		struct loc_rec r;
		if (fseek(f, 12 + mid * (long)sizeof(r), SEEK_SET) || fread(&r, sizeof(r), 1, f) != 1)
			break;
		if (loc_rec_cmp(&r, &key) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	int found = 0;
	for (long i = lo; i < (long)n && i < lo + 5; i++) {
		struct loc_rec r;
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

/* ---------- what the phone learned ---------- */
struct loc_item {
	char kind;		/* 'C' cell, 'W' access point */
	char key[40];
	double lat, lon, wsum, spread, best;	/* wsum 0: seen, not located */
	int n;
	long last;
};
struct loc_learned {
	struct loc_item *v;
	int n, cap, dirty;
};
LOC_FN void loc_learned_load(struct loc_learned *L)
{
	FILE *f = fopen(LOC_LEARNED, "r");
	char l[200];
	L->n = L->dirty = 0;
	while (f && fgets(l, sizeof(l), f)) {
		struct loc_item it = {0};
		char la[32], lo[32];
		if (l[0] == '#' || sscanf(l, "%c %39s %31s %31s %lf %lf %lf %d %ld", &it.kind, it.key, la, lo, &it.wsum, &it.spread,
					  &it.best, &it.n, &it.last) != 9 || (it.kind != 'C' && it.kind != 'W'))
			continue;
		if (la[0] != '-' || la[1]) {
			it.lat = atof(la);
			it.lon = atof(lo);
		} else
			it.wsum = 0;
		if (L->n == L->cap) {
			int c = L->cap ? 2 * L->cap : 256;
			struct loc_item *t = realloc(L->v, (size_t)c * sizeof(*t));
			if (!t)
				break;
			L->v = t;
			L->cap = c;
		}
		L->v[L->n++] = it;
	}
	if (f)
		fclose(f);
}
LOC_FN int loc_learned_save(struct loc_learned *L)
{
	mkdir(LOC_DIR, 0700);
	int fd = open(LOC_LEARNED ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) {
		if (fd >= 0)
			close(fd);
		return -1;
	}
	fprintf(f, "# e72 location: cells and Wi-Fi access points met (e72-loc.h). Private: where the owner has been.\n");
	for (int i = 0; i < L->n; i++) {
		const struct loc_item *it = &L->v[i];
		if (it->wsum > 0)
			fprintf(f, "%c %s %.6f %.6f %.6g %.0f %.0f %d %ld\n", it->kind, it->key, it->lat, it->lon, it->wsum, it->spread,
				it->best, it->n, it->last);
		else
			fprintf(f, "%c %s - - 0 0 0 %d %ld\n", it->kind, it->key, it->n, it->last);
	}
	if (fclose(f))
		return -1;
	L->dirty = 0;
	return rename(LOC_LEARNED ".tmp", LOC_LEARNED);
}
LOC_FN struct loc_item *loc_learned_get(struct loc_learned *L, char kind, const char *key, int create)
{
	for (int i = 0; i < L->n; i++)
		if (L->v[i].kind == kind && !strcmp(L->v[i].key, key))
			return &L->v[i];
	if (!create)
		return NULL;
	if (L->n == L->cap) {
		int c = L->cap ? 2 * L->cap : 256;
		struct loc_item *t = realloc(L->v, (size_t)c * sizeof(*t));
		if (!t)
			return NULL;
		L->v = t;
		L->cap = c;
	}
	struct loc_item *it = &L->v[L->n++];
	*it = (struct loc_item){.kind = kind};
	snprintf(it->key, sizeof(it->key), "%s", key);
	L->dirty = 1;
	return it;
}
/* the phone was at (lat, lon) +- acc metres while it saw `it` */
LOC_FN void loc_observe(struct loc_learned *L, struct loc_item *it, double lat, double lon, double acc, long now)
{
	if (acc < 5)
		acc = 5;
	double w = 1.0 / (acc * acc);
	if (it->wsum <= 0) {
		it->lat = lat;
		it->lon = lon;
		it->wsum = w;
		it->spread = 0;
		it->best = acc;
	} else {
		double d = loc_dist(it->lat, it->lon, lat, lon);
		it->lat = (it->lat * it->wsum + lat * w) / (it->wsum + w);
		it->lon = (it->lon * it->wsum + lon * w) / (it->wsum + w);
		it->wsum += w;
		if (d > it->spread)
			it->spread = d;	/* how far from the mean it is still seen */
		if (acc < it->best)
			it->best = acc;
	}
	it->n++;
	it->last = now;
	L->dirty = 1;
}
LOC_FN void loc_seen(struct loc_learned *L, char kind, const char *key, long now)
{
	struct loc_item *it = loc_learned_get(L, kind, key, 1);
	if (it && it->wsum <= 0 && now - it->last > 3600) {
		it->last = now;
		L->dirty = 1;
	}
}
/* an item's accuracy: where it was seen, how far apart, plus what a cell / an access point covers */
LOC_FN double loc_item_acc(const struct loc_item *it)
{
	double a = (it->spread > it->best ? it->spread : it->best);
	if (it->kind == 'C')
		a = a + 300 < 20000 ? a + 300 : 20000;
	else
		a = a + 30 < 500 ? a + 30 : 500;
	return a;
}

/* ---------- positions ---------- */
struct loc_pos {
	int ok;
	double lat, lon, acc;
	char src[16];		/* gps, dr (estimated from the last fix), wifi, cell, online */
	long t;
};
/* the access points in view that the phone knows: a weighted centroid (stronger and surer ones count more) */
LOC_FN int loc_wifi_position(struct loc_learned *L, const struct loc_ap *ap, int nap, struct loc_pos *p)
{
	double sw = 0, la = 0, lo = 0, worst = 0;
	int used = 0;
	const struct loc_item *u[LOC_MAXAP];
	for (int i = 0; i < nap; i++) {
		const struct loc_item *it = loc_learned_get(L, 'W', ap[i].bssid, 0);
		if (!it || it->wsum <= 0)
			continue;
		double a = loc_item_acc(it), s = ap[i].signal > -50 ? 4 : ap[i].signal > -65 ? 2 : ap[i].signal > -80 ? 1 : 0.5;
		double w = s / (a * a);
		la += it->lat * w;
		lo += it->lon * w;
		sw += w;
		u[used++] = it;
	}
	if (!used)
		return 0;
	la /= sw;
	lo /= sw;
	for (int i = 0; i < used; i++) {
		double d = loc_dist(la, lo, u[i]->lat, u[i]->lon) + loc_item_acc(u[i]) / (used > 1 ? 2 : 1);
		if (d > worst)
			worst = d;
	}
	*p = (struct loc_pos){.ok = 1, .lat = la, .lon = lo, .acc = worst < 20 ? 20 : worst, .t = time(NULL)};
	snprintf(p->src, sizeof(p->src), "wifi");
	return used;
}
LOC_FN int loc_cell_position(struct loc_learned *L, const struct loc_cell *c, struct loc_pos *p)
{
	char k[40];
	loc_cell_key(c, k, sizeof(k));
	const struct loc_item *it = loc_learned_get(L, 'C', k, 0);
	if (it && it->wsum > 0) {
		*p = (struct loc_pos){.ok = 1, .lat = it->lat, .lon = it->lon, .acc = loc_item_acc(it), .t = time(NULL)};
		snprintf(p->src, sizeof(p->src), "cell");
		return 1;
	}
	struct loc_rec r;
	if (loc_db_find(c, &r) == 1) {
		*p = (struct loc_pos){.ok = 1, .lat = r.lat / 1e7, .lon = r.lon / 1e7, .acc = r.range > 300 ? r.range : 300,
				      .t = time(NULL)};
		snprintf(p->src, sizeof(p->src), "cell");
		return 1;
	}
	return 0;
}

/* ---------- BeaconDB ---------- */
LOC_FN double loc_json_num(const char *s, const char *key, int *ok)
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
/* the cell (c may be NULL) and the access points (nap may be 0); 1 = located, 0 = not known, -1 = no answer */
LOC_FN int loc_online(const struct loc_cell *c, const struct loc_ap *ap, int nap, struct loc_pos *p, char *err, size_t en)
{
	char body[8192];
	int k = snprintf(body, sizeof(body), "{\"considerIp\":false");
	if (c)
		k += snprintf(body + k, sizeof(body) - (size_t)k,
			      ",\"cellTowers\":[{\"radioType\":\"gsm\",\"mobileCountryCode\":%u,\"mobileNetworkCode\":%u,"
			      "\"locationAreaCode\":%u,\"cellId\":%u}]",
			      c->mcc, c->mnc, c->lac, c->cid);
	if (nap >= 2) {	/* one access point alone is not used by the service */
		k += snprintf(body + k, sizeof(body) - (size_t)k, ",\"wifiAccessPoints\":[");
		for (int i = 0; i < nap && k < (int)sizeof(body) - 100; i++)
			k += snprintf(body + k, sizeof(body) - (size_t)k, "%s{\"macAddress\":\"%s\",\"signalStrength\":%d,\"frequency\":%d}",
				      i ? "," : "", ap[i].bssid, ap[i].signal, ap[i].freq);
		k += snprintf(body + k, sizeof(body) - (size_t)k, "]");
	}
	snprintf(body + k, sizeof(body) - (size_t)k, "}");
	int in[2], out[2];
	if (pipe(in))
		return -1;
	if (pipe(out)) {
		close(in[0]);
		close(in[1]);
		return -1;
	}
	pid_t pid = fork();
	if (pid == 0) {
		dup2(in[0], 0);
		dup2(out[1], 1);
		int nul = open("/dev/null", O_WRONLY);
		if (nul >= 0)
			dup2(nul, 2);
		close(in[1]);
		close(out[0]);
		execlp("curl", "curl", "-s", "-m", "20", "-A", "e72-location/1", "-H", "Content-Type: application/json",
		       "--data-binary", "@-", LOC_ONLINE_URL, (char *)NULL);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	if (pid < 0) {
		close(in[1]);
		close(out[0]);
		snprintf(err, en, "fork");
		return -1;
	}
	if (write(in[1], body, strlen(body)) < 0) {}
	close(in[1]);
	char r[2048];
	size_t got = 0;
	ssize_t g;
	while (got + 1 < sizeof(r) && (g = read(out[0], r + got, sizeof(r) - 1 - got)) > 0)
		got += (size_t)g;
	r[got] = 0;
	close(out[0]);
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) {
		snprintf(err, en, "no curl");
		return -1;
	}
	int a, b, d;
	double lat = loc_json_num(r, "\"lat\"", &a), lon = loc_json_num(r, "\"lng\"", &b), acc = loc_json_num(r, "\"accuracy\"", &d);
	if (a && b && d) {
		*p = (struct loc_pos){.ok = 1, .lat = lat, .lon = lon, .acc = acc, .t = time(NULL)};
		snprintf(p->src, sizeof(p->src), "online");
		return 1;
	}
	if (strstr(r, "notFound")) {
		snprintf(err, en, "not known online");
		return 0;
	}
	snprintf(err, en, got ? "online: unexpected answer" : "online: no answer (network?)");
	return -1;
}
LOC_FN int loc_network_up(void)	/* a default route: Wi-Fi with an address, or mobile data */
{
	FILE *f = fopen("/proc/net/route", "r");
	char l[160], ifn[16];
	unsigned long dst, gw, flags;
	int up = 0;
	while (f && fgets(l, sizeof(l), f))
		if (sscanf(l, "%15s %lx %lx %lx", ifn, &dst, &gw, &flags) == 4 && dst == 0 && (flags & 1))
			up = 1;
	if (f)
		fclose(f);
	return up;
}
#endif
