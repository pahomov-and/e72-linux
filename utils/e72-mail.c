/* SPDX-License-Identifier: MIT */
/* e72-mail: e-mail on the E72 - neomutt (Alpine's package) in a terminal tab, with one or more accounts.
 *
 * Accounts are ~/.config/neomutt/accounts/<1..9>.rc (0600: they hold the password): the address, the login,
 * the password, the IMAP folder URL and the SMTP URL (TLS: 993 and 465). ~/.config/neomutt/neomuttrc is made from
 * them every time: it sources /usr/share/e72/neomuttrc (the E72's defaults: a narrow index, HTML through elinks,
 * Ctrl-B for the links of a message), then the first account, lists every account's INBOX (`mailboxes`) and
 * hooks each account's file to its URL, so moving to a mailbox brings its login, sender and SMTP along. In
 * neomutt: c, then ? and Tab, lists the accounts' mailboxes.
 *
 *   e72-mail [neomutt arguments]   neomutt (the Mail shortcut); the first time it asks for an account
 *   e72-mail --accounts            the accounts menu (the Mail accounts shortcut): open one, add, edit (a wrong
 *                                  entry), delete
 *   e72-mail --setup               edit the first account (or add one)
 * A neomuttrc from the first version (one account, no accounts/) becomes account 1. Gmail: an app password
 * (Google account -> Security -> App passwords), drafts in [Gmail]/Drafts, sent mail kept by Gmail itself. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define MAXACC 9

struct acc {
	int n;			/* 1..9, 0 = free */
	char from[128], user[128], pass[256], imap[128], smtp[128];
};

static char dir[200], adir[220], rc[240];
static struct acc acc[MAXACC + 1];

static void ask(const char *q, const char *def, char *out, size_t n, int secret)
{
	struct termios t0, t1;
	int hidden = secret && !tcgetattr(0, &t0);
	if (hidden) {
		t1 = t0;
		t1.c_lflag &= (tcflag_t)~ECHO;
		tcsetattr(0, TCSANOW, &t1);
	}
	if (def && def[0] && !secret)
		printf("%s [%s]: ", q, def);
	else
		printf("%s: ", q);
	fflush(stdout);
	if (!fgets(out, (int)n, stdin))
		out[0] = 0;
	out[strcspn(out, "\r\n")] = 0;
	if (hidden) {
		tcsetattr(0, TCSANOW, &t0);
		printf("\n");
	}
	if (!out[0] && def)
		snprintf(out, n, "%s", def);
}

/* ---- the account files: `set key = "value"` lines, \ " $ ` escaped ---- */
static void put(FILE *f, const char *key, const char *v)
{
	fprintf(f, "set %s = \"", key);
	for (const char *c = v; *c; c++) {
		if (strchr("\\\"$`", *c))
			fputc('\\', f);
		fputc(*c, f);
	}
	fprintf(f, "\"\n");
}
static int get(const char *line, const char *key, char *out, size_t n)
{
	char k[40];
	snprintf(k, sizeof(k), "set %s = \"", key);
	if (strncmp(line, k, strlen(k)))
		return 0;
	const char *c = line + strlen(k);
	size_t o = 0;
	for (; *c && *c != '"' && o + 1 < n; c++) {
		if (*c == '\\' && c[1])
			c++;
		out[o++] = *c;
	}
	out[o] = 0;
	return 1;
}
/* the host of "imaps://[user@]host[:port]/..." */
static void url_host(const char *url, char *out, size_t n)
{
	const char *p = strstr(url, "://");
	p = p ? p + 3 : url;
	const char *at = strrchr(p, '@'), *sl = strchr(p, '/'), *e;
	if (at && (!sl || at < sl))
		p = at + 1;
	for (e = p; *e && *e != '/' && *e != ':'; e++)
		;
	snprintf(out, n, "%.*s", (int)(e - p), p);
}
static int acc_load(struct acc *a, const char *path)
{
	FILE *f = fopen(path, "r");
	char l[600], v[300];
	if (!f)
		return -1;
	while (fgets(l, sizeof(l), f)) {
		if (get(l, "from", a->from, sizeof(a->from)) || get(l, "imap_user", a->user, sizeof(a->user)) ||
		    get(l, "imap_pass", a->pass, sizeof(a->pass)))
			continue;
		if (get(l, "folder", v, sizeof(v)))
			url_host(v, a->imap, sizeof(a->imap));
		else if (get(l, "smtp_url", v, sizeof(v)))
			url_host(v, a->smtp, sizeof(a->smtp));
	}
	fclose(f);
	return a->from[0] && a->imap[0] ? 0 : -1;
}
static int gmail(const struct acc *a) { return strstr(a->imap, "gmail.com") || strstr(a->imap, "googlemail.com"); }
static void acc_url(const struct acc *a, char *out, size_t n) { snprintf(out, n, "imaps://%s@%s/", a->user, a->imap); }
static int acc_save(const struct acc *a)
{
	char path[260], tmp[270], url[400];
	snprintf(path, sizeof(path), "%s/%d.rc", adir, a->n);
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) {
		fprintf(stderr, "e72-mail: %s: %s\n", tmp, strerror(errno));
		return -1;
	}
	fprintf(f, "# e72-mail account %d (private: the password). Mail accounts / e72-mail --accounts changes it.\n", a->n);
	put(f, "from", a->from);
	put(f, "imap_user", a->user);
	put(f, "imap_pass", a->pass);
	acc_url(a, url, sizeof(url));
	put(f, "folder", url);
	fprintf(f, "set spoolfile = \"+INBOX\"\n");
	if (gmail(a))	/* Gmail keeps the sent mail itself; its drafts folder */
		fprintf(f, "set record = \"\"\nset postponed = \"+[Gmail]/Drafts\"\n");
	else
		fprintf(f, "set record = \"\"\nset postponed = \"+Drafts\"\n");
	put(f, "smtp_user", a->user);
	put(f, "smtp_pass", a->pass);
	snprintf(url, sizeof(url), "smtps://%s@%s:465/", a->user, a->smtp);
	put(f, "smtp_url", url);
	fprintf(f, "# port 587 with STARTTLS instead: set smtp_url = \"smtp://...:587/\" and set ssl_starttls = yes\n");
	if (fclose(f) || rename(tmp, path)) {
		fprintf(stderr, "e72-mail: %s: %s\n", path, strerror(errno));
		return -1;
	}
	return 0;
}

static int load_all(void)
{
	int k = 0;
	for (int i = 1; i <= MAXACC; i++) {
		char p[260];
		memset(&acc[i], 0, sizeof(acc[i]));
		snprintf(p, sizeof(p), "%s/%d.rc", adir, i);
		if (!acc_load(&acc[i], p)) {
			acc[i].n = i;
			k++;
		}
	}
	return k;
}

/* neomuttrc from the accounts: the first one by default, every INBOX listed, each account's file hooked to its
 * URL (account-hook: the IMAP login; folder-hook: the sender and SMTP) */
static int write_rc(void)
{
	char tmp[260], url[400];
	snprintf(tmp, sizeof(tmp), "%s.tmp", rc);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f)
		return -1;
	fprintf(f, "# e72-mail accounts: made by e72-mail from accounts/*.rc; change the accounts with Mail accounts\n"
		   "source /usr/share/e72/neomuttrc\n");
	int first = 1;
	for (int i = 1; i <= MAXACC; i++) {
		if (!acc[i].n)
			continue;
		if (first)
			fprintf(f, "source \"%s/%d.rc\"\n", adir, i);
		first = 0;
	}
	fprintf(f, "mailboxes");
	for (int i = 1; i <= MAXACC; i++)
		if (acc[i].n) {
			acc_url(&acc[i], url, sizeof(url));
			fprintf(f, " \"%sINBOX\"", url);
		}
	fprintf(f, "\n");
	for (int i = 1; i <= MAXACC; i++)
		if (acc[i].n) {
			acc_url(&acc[i], url, sizeof(url));
			fprintf(f, "account-hook \"%s\" \"source %s/%d.rc\"\nfolder-hook \"%s\" \"source %s/%d.rc\"\n", url, adir, i, url,
				adir, i);
		}
	if (fclose(f) || rename(tmp, rc))
		return -1;
	return 0;
}

/* the neomuttrc of the first version (one account, written directly) becomes account 1 */
static void migrate(void)
{
	char l[200] = "";
	FILE *f = fopen(rc, "r");
	if (!f)
		return;
	if (!fgets(l, sizeof(l), f))
		l[0] = 0;
	fclose(f);
	if (!strncmp(l, "# e72-mail accounts", 19))
		return;
	struct acc a = {.n = 1};
	if (acc_load(&a, rc))
		return;
	mkdir(adir, 0700);
	if (!acc_save(&a))
		printf("the account %s is now account 1 (Mail accounts edits it)\n", a.from);
}

static int edit(struct acc *a, int n)
{
	struct acc o = *a;
	char d1[140], d2[140], p[256];
	printf("\nAccount %d%s. Ctrl-C stops.\n", n, o.from[0] ? " (Enter keeps a value)" : "");
	do
		ask("E-mail address", o.from[0] ? o.from : NULL, a->from, sizeof(a->from), 0);
	while (!strchr(a->from, '@'));
	const char *dom = strchr(a->from, '@') + 1;
	snprintf(d1, sizeof(d1), "%s", o.imap[0] && !strcmp(a->from, o.from) ? o.imap : "");
	if (!d1[0])
		snprintf(d1, sizeof(d1), "imap.%s", dom);
	snprintf(d2, sizeof(d2), "%s", o.smtp[0] && !strcmp(a->from, o.from) ? o.smtp : "");
	if (!d2[0])
		snprintf(d2, sizeof(d2), "smtp.%s", dom);
	ask("IMAP server (incoming, TLS 993)", d1, a->imap, sizeof(a->imap), 0);
	ask("SMTP server (outgoing, TLS 465)", d2, a->smtp, sizeof(a->smtp), 0);
	ask("Login", o.user[0] && !strcmp(a->from, o.from) ? o.user : a->from, a->user, sizeof(a->user), 0);
	if (gmail(a))
		printf("Gmail: an app password (Google account -> Security -> App passwords), IMAP on.\n");
	ask(o.pass[0] ? "Password (Enter keeps the old one)" : "Password (an app password if the provider has them)", NULL, p,
	    sizeof(p), 1);
	if (p[0] || !o.pass[0])
		snprintf(a->pass, sizeof(a->pass), "%s", p);
	memset(p, 0, sizeof(p));
	a->n = n;
	mkdir(adir, 0700);
	return acc_save(a);
}

static int first_free(void)
{
	for (int i = 1; i <= MAXACC; i++)
		if (!acc[i].n)
			return i;
	return 0;
}

static void exec_neomutt(int argc, char **argv, const char *folder)
{
	char *args[34] = {"neomutt"};
	int k = 1;
	if (folder) {
		args[k++] = "-f";
		args[k++] = (char *)folder;
	}
	for (int i = 1; i < argc && k < 33; i++)
		args[k++] = argv[i];
	args[k] = NULL;
	execvp("neomutt", args);
	fprintf(stderr, "e72-mail: neomutt: %s (apk add neomutt)\n", strerror(errno));
	exit(127);
}

static int menu(void)
{
	for (;;) {
		int n = load_all();
		write_rc();
		printf("\nMail accounts\n");
		for (int i = 1; i <= MAXACC; i++)
			if (acc[i].n)
				printf(" %d  %.40s\n", i, acc[i].from);
		if (!n)
			printf(" (none)\n");
		printf("number: open   a: add   e<n>: edit   d<n>: delete   q: quit\n> ");
		fflush(stdout);
		char l[32];
		if (!fgets(l, sizeof(l), stdin))
			return 0;
		l[strcspn(l, "\r\n")] = 0;
		int i = atoi(l[0] >= '0' && l[0] <= '9' ? l : l + 1);
		if (l[0] == 'q' || l[0] == 'Q')
			return 0;
		if (l[0] == 'a' || l[0] == 'A') {
			int f = first_free();
			if (!f) {
				printf("nine accounts already\n");
				continue;
			}
			struct acc a = {0};
			if (!edit(&a, f))
				printf("account %d saved\n", f);
		} else if ((l[0] == 'e' || l[0] == 'E') && i >= 1 && i <= MAXACC && acc[i].n) {
			if (!edit(&acc[i], i))
				printf("account %d saved\n", i);
		} else if ((l[0] == 'd' || l[0] == 'D') && i >= 1 && i <= MAXACC && acc[i].n) {
			char y[8], p[260];
			printf("delete account %d (%s)? y/N: ", i, acc[i].from);
			fflush(stdout);
			if (fgets(y, sizeof(y), stdin) && (y[0] == 'y' || y[0] == 'Y')) {
				snprintf(p, sizeof(p), "%s/%d.rc", adir, i);
				unlink(p);
				printf("deleted\n");
			}
		} else if (l[0] >= '1' && l[0] <= '9' && acc[i].n) {
			char url[400];
			acc_url(&acc[i], url, sizeof(url));
			strcat(url, "INBOX");
			exec_neomutt(1, NULL, url);
		}
	}
}

int main(int argc, char **argv)
{
	const char *home = getenv("HOME");
	char p[220];
	if (!home || !home[0])
		home = "/root";
	snprintf(p, sizeof(p), "%s/.config", home);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/.cache", home);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/.cache/neomutt", home);
	mkdir(p, 0700);
	snprintf(dir, sizeof(dir), "%s/.config/neomutt", home);
	mkdir(dir, 0700);
	snprintf(adir, sizeof(adir), "%s/accounts", dir);
	snprintf(rc, sizeof(rc), "%s/neomuttrc", dir);
	migrate();
	int n = load_all();
	if (argc > 1 && !strcmp(argv[1], "--accounts"))
		return menu();
	if (argc > 1 && !strcmp(argv[1], "--setup")) {
		int i = 1;
		while (i <= MAXACC && !acc[i].n)
			i++;
		if (i > MAXACC)
			i = 1;
		int r = edit(&acc[i], i);
		load_all();
		write_rc();
		return r ? 1 : 0;
	}
	if (!n) {
		printf("Mail: no account yet (Mail accounts adds more later).\n");
		struct acc a = {0};
		if (edit(&a, 1))
			return 1;
		load_all();
	}
	if (write_rc()) {
		fprintf(stderr, "e72-mail: %s: %s\n", rc, strerror(errno));
		return 1;
	}
	exec_neomutt(argc, argv, NULL);
	return 127;
}
