/* SPDX-License-Identifier: MIT */
/* e72-cellpos: the network side of the E72's location (e72-loc.h) from a terminal: a position from the cell
 * and the Wi-Fi in view, the OpenCellID database, the learned cells and access points. The location service
 * (e72-gps -d) does the same by itself all the time; this tool is for one look, the database and checks.
 *
 *   e72-cellpos [-v]                 one position now: Wi-Fi from what the phone learned, else the cell
 *                                    (learned, then OpenCellID), else BeaconDB when ONLINE=on. Prints the
 *                                    source and accuracy; -v also the position (private) and the serving cell
 *   e72-cellpos import <csv[.gz]>    build the OpenCellID database (columns radio,mcc,net,area,cell,unit,lon,
 *                                    lat,range,...), replacing the old one
 *   e72-cellpos fetch [token] [mcc]  download OpenCellID's file for a country (default: the serving cell's;
 *                                    token default: TOKEN= of /etc/e72-location.conf) and import it
 *   e72-cellpos resolve              cells met but not located yet: ask BeaconDB for each (ONLINE=on, at
 *                                    most 20)
 *   e72-cellpos stats                what is known: database cells, learned cells and access points
 *   e72-cellpos country              the country of the network in use: ISO 3166 code from the serving
 *                                    cell's MCC (e72-navit: the country Navit searches first); exit 1 if
 *                                    no cell or an MCC not in the table
 * Writes nothing of its own but the database and, for `resolve`, the learned file. */
#define _GNU_SOURCE
#include "e72-loc.h"

static int verbose;

static void die(const char *f, const char *a)
{
	fprintf(stderr, "e72-cellpos: ");
	fprintf(stderr, f, a);
	fputc('\n', stderr);
	exit(1);
}

static int radio_of(const char *s)
{
	return !strcmp(s, "GSM") ? 1 : !strcmp(s, "UMTS") ? 2 : !strcmp(s, "LTE") ? 3 : !strcmp(s, "CDMA") ? 4 : 0;
}

static int import(const char *path)
{
	char cmd[512];
	size_t pl = strlen(path);
	int gz = pl > 3 && !strcmp(path + pl - 3, ".gz");
	FILE *in;
	if (gz) {
		if (strchr(path, '\'') || pl > 400)
			die("%s: an awkward file name", path);
		snprintf(cmd, sizeof(cmd), "zcat '%s'", path);
		in = popen(cmd, "r");
	} else
		in = fopen(path, "r");
	if (!in)
		die("%s: cannot read", path);
	size_t cap = 65536, n = 0, bad = 0;
	struct loc_rec *r = malloc(cap * sizeof(*r));
	char l[512];
	while (r && fgets(l, sizeof(l), in)) {
		char radio[8];
		unsigned mcc, mnc, lac;
		unsigned long cid, unit;
		double lon, lat, range;
		if (sscanf(l, "%7[^,],%u,%u,%u,%lu,%lu,%lf,%lf,%lf", radio, &mcc, &mnc, &lac, &cid, &unit, &lon, &lat, &range) != 9 ||
		    !radio_of(radio) || mcc > 999 || mnc > 999 || cid > 0xffffffffUL || lat < -90 || lat > 90 || lon < -180 || lon > 180) {
			bad++;	/* the header line, rows of another shape */
			continue;
		}
		if (n == cap) {
			cap *= 2;
			struct loc_rec *t = realloc(r, cap * sizeof(*r));
			if (!t)
				die("%s: out of memory", path);
			r = t;
		}
		r[n++] = (struct loc_rec){.mcc = (uint16_t)mcc, .mnc = (uint16_t)mnc, .lac = lac, .cid = (uint32_t)cid,
					  .lat = (int32_t)(lat * 1e7), .lon = (int32_t)(lon * 1e7),
					  .range = (uint16_t)(range > 65535 ? 65535 : range < 0 ? 0 : range), .radio = (uint8_t)radio_of(radio)};
	}
	if (gz)
		pclose(in);
	else
		fclose(in);
	if (!r || !n)
		die("%s: no cells in it", path);
	qsort(r, n, sizeof(*r), loc_rec_cmp);
	mkdir(LOC_DIR, 0700);
	int fd = open(LOC_CELLDB ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *o = fd >= 0 ? fdopen(fd, "wb") : NULL;
	uint32_t cnt = (uint32_t)n;
	if (!o || fwrite(LOC_DB_MAGIC, 8, 1, o) != 1 || fwrite(&cnt, 4, 1, o) != 1 || fwrite(r, sizeof(*r), n, o) != n || fclose(o))
		die("%s: cannot write", LOC_CELLDB);
	rename(LOC_CELLDB ".tmp", LOC_CELLDB);
	printf("%zu cells in %s (%zu lines skipped)\n", n, LOC_CELLDB, bad);
	free(r);
	return 0;
}

static int fetch(const char *token_arg, const char *mcc_arg)
{
	struct loc_conf cf;
	loc_conf_load(&cf);
	const char *token = token_arg && token_arg[0] ? token_arg : cf.token;
	if (!token[0])
		die("%s", "no OpenCellID token: Settings -> GPS -> OpenCellID token, or give it here");
	for (const char *t = token; *t; t++)
		if (!((*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z') || (*t >= '0' && *t <= '9') || *t == '.' || *t == '-' || *t == '_'))
			die("%s", "the token has unexpected characters");
	unsigned mcc;
	if (mcc_arg)
		mcc = (unsigned)atoi(mcc_arg);
	else {
		struct loc_cell c;
		if (loc_serving_cell(&c))
			die("%s", "no serving cell to take the country from: give the MCC");
		mcc = c.mcc;
	}
	mkdir(LOC_DIR, 0700);
	char url[256], file[96];
	snprintf(url, sizeof(url), "https://opencellid.org/ocid/downloads?token=%s&type=mcc&file=%u.csv.gz", token, mcc);
	snprintf(file, sizeof(file), LOC_DIR "/%u.csv.gz", mcc);
	printf("downloading OpenCellID's cells of MCC %u ...\n", mcc);
	fflush(stdout);
	int cfg[2];
	if (pipe(cfg))
		die("%s", "pipe");
	pid_t p = fork();
	if (p == 0) {	/* the URL (with the token) through curl's config on stdin, not in argv (ps) */
		dup2(cfg[0], 0);
		close(cfg[1]);
		execlp("curl", "curl", "-fsS", "-m", "900", "-A", "e72-location/1", "-o", file, "-K", "-", (char *)NULL);
		_exit(127);
	}
	close(cfg[0]);
	dprintf(cfg[1], "url = \"%s\"\n", url);
	close(cfg[1]);
	int st;
	if (p < 0 || waitpid(p, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st)) {
		unlink(file);
		die("%s", "download failed (token? network? OpenCellID allows a few downloads a day)");
	}
	int r = import(file);
	unlink(file);
	return r;
}

static int resolve(void)
{
	struct loc_conf cf;
	struct loc_learned L = {0};
	loc_conf_load(&cf);
	if (!cf.online)
		die("%s", "ONLINE=off (Settings -> GPS -> Online lookup)");
	loc_learned_load(&L);
	int asked = 0, found = 0;
	long now = time(NULL);
	for (int i = 0; i < L.n && asked < 20; i++) {
		struct loc_item *it = &L.v[i];
		struct loc_cell c = {0};
		unsigned mnc_digits = 0;
		if (it->kind != 'C' || it->wsum > 0)
			continue;
		char mncs[8];
		if (sscanf(it->key, "%d-%u-%7[0-9]-%u-%u", &c.radio, &c.mcc, mncs, &c.lac, &c.cid) != 5)
			continue;
		mnc_digits = (unsigned)strlen(mncs);
		c.mnc = (unsigned)atoi(mncs);
		c.mnc3 = mnc_digits == 3;
		struct loc_pos p;
		char err[64];
		asked++;
		if (loc_online(&c, NULL, 0, &p, err, sizeof(err)) == 1) {
			loc_observe(&L, it, p.lat, p.lon, p.acc > 300 ? p.acc : 300, now);
			found++;
		}
	}
	if (L.dirty)
		loc_learned_save(&L);
	printf("%d cells asked online, %d located\n", asked, found);
	return 0;
}

static int stats(void)
{
	struct loc_learned L = {0};
	int c = 0, cl = 0, w = 0;
	loc_learned_load(&L);
	for (int i = 0; i < L.n; i++) {
		if (L.v[i].kind == 'C') {
			c++;
			cl += L.v[i].wsum > 0;
		} else
			w += L.v[i].wsum > 0;
	}
	int db = loc_db_count();
	printf("database: %d cells\nlearned: %d cells met, %d located; %d access points located\n", db < 0 ? 0 : db, c, cl, w);
	return 0;
}

static int lookup(void)
{
	struct loc_conf cf;
	struct loc_learned L = {0};
	struct loc_cell c;
	struct loc_ap ap[LOC_MAXAP];
	struct loc_pos p = {0};
	loc_conf_load(&cf);
	loc_learned_load(&L);
	int have_cell = loc_serving_cell(&c) == 0, nap = cf.wifi ? loc_wifi_scan(ap, LOC_MAXAP) : 0;
	if (verbose && have_cell)
		fprintf(stderr, "serving cell: gsm %u-%0*u lac %u cid %u\n", c.mcc, c.mnc3 ? 3 : 2, c.mnc, c.lac, c.cid);
	if (verbose)
		fprintf(stderr, "access points in view: %d\n", nap);
	int got = cf.wifi && loc_wifi_position(&L, ap, nap, &p);
	if (!got && cf.cell && have_cell)
		got = loc_cell_position(&L, &c, &p);
	if (!got && cf.online && loc_network_up()) {
		char err[64];
		got = loc_online(have_cell && cf.cell ? &c : NULL, cf.wifi ? ap : NULL, cf.wifi ? nap : 0, &p, err, sizeof(err)) == 1;
		if (!got)
			fprintf(stderr, "e72-cellpos: %s\n", err);
	}
	if (!got) {
		printf("source none\n");
		return 1;
	}
	printf("source %s\naccuracy %.0f\n", p.src, p.acc);
	if (verbose)
		printf("lat %.6f\nlon %.6f\n", p.lat, p.lon);
	return 0;
}

/* ITU-T E.212 mobile country codes -> ISO 3166-1 alpha-2: Europe in full, the larger countries elsewhere */
static const struct { unsigned short mcc; char cc[3]; } mcc_cc[] = {
	{202, "GR"}, {204, "NL"}, {206, "BE"}, {208, "FR"}, {212, "MC"}, {213, "AD"}, {214, "ES"}, {216, "HU"},
	{218, "BA"}, {219, "HR"}, {220, "RS"}, {221, "XK"}, {222, "IT"}, {225, "VA"}, {226, "RO"}, {228, "CH"},
	{230, "CZ"}, {231, "SK"}, {232, "AT"}, {234, "GB"}, {235, "GB"}, {238, "DK"}, {240, "SE"}, {242, "NO"},
	{244, "FI"}, {246, "LT"}, {247, "LV"}, {248, "EE"}, {250, "RU"}, {255, "UA"}, {257, "BY"}, {259, "MD"},
	{260, "PL"}, {262, "DE"}, {266, "GI"}, {268, "PT"}, {270, "LU"}, {272, "IE"}, {274, "IS"}, {276, "AL"},
	{278, "MT"}, {280, "CY"}, {282, "GE"}, {283, "AM"}, {284, "BG"}, {286, "TR"}, {288, "FO"}, {290, "GL"},
	{292, "SM"}, {293, "SI"}, {294, "MK"}, {295, "LI"}, {297, "ME"},
	{302, "CA"}, {310, "US"}, {311, "US"}, {312, "US"}, {313, "US"}, {314, "US"}, {315, "US"}, {316, "US"},
	{334, "MX"}, {400, "AZ"}, {401, "KZ"}, {404, "IN"}, {405, "IN"}, {410, "PK"}, {413, "LK"}, {418, "IQ"},
	{419, "KW"}, {420, "SA"}, {424, "AE"}, {425, "IL"}, {426, "BH"}, {427, "QA"}, {432, "IR"}, {434, "UZ"},
	{436, "TJ"}, {437, "KG"}, {438, "TM"}, {440, "JP"}, {441, "JP"}, {450, "KR"}, {452, "VN"}, {454, "HK"},
	{460, "CN"}, {466, "TW"}, {470, "BD"}, {502, "MY"}, {505, "AU"}, {510, "ID"}, {515, "PH"}, {520, "TH"},
	{525, "SG"}, {530, "NZ"}, {602, "EG"}, {603, "DZ"}, {604, "MA"}, {605, "TN"}, {621, "NG"}, {655, "ZA"},
	{716, "PE"}, {722, "AR"}, {724, "BR"}, {730, "CL"}, {732, "CO"},
};

static int country(void)
{
	struct loc_cell c;
	if (loc_serving_cell(&c))
		return 1;
	for (size_t i = 0; i < sizeof(mcc_cc) / sizeof(mcc_cc[0]); i++)
		if (mcc_cc[i].mcc == c.mcc) {
			puts(mcc_cc[i].cc);
			return 0;
		}
	return 1;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "import"))
		return import(argv[2]);
	if (argc >= 2 && argc <= 4 && !strcmp(argv[1], "fetch"))
		return fetch(argc >= 3 ? argv[2] : NULL, argc == 4 ? argv[3] : NULL);
	if (argc == 2 && !strcmp(argv[1], "resolve"))
		return resolve();
	if (argc == 2 && !strcmp(argv[1], "stats"))
		return stats();
	if (argc == 2 && !strcmp(argv[1], "country"))
		return country();
	if (argc == 2 && !strcmp(argv[1], "-v"))
		verbose = 1;
	else if (argc != 1) {
		fprintf(stderr, "usage: e72-cellpos [-v] | import <csv[.gz]> | fetch [token] [mcc] | resolve | stats | country\n");
		return 2;
	}
	return lookup();
}
