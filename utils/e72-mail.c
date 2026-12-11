/* SPDX-License-Identifier: MIT */
/* e72-mail: e-mail on the E72 - neomutt (Alpine's package) in a terminal tab, set up once.
 *
 * The first time (no ~/.config/neomutt/neomuttrc) it asks for the address, the IMAP and SMTP servers (guessed
 * from the address: imap.<domain>, smtp.<domain>), the login and the password (not echoed; many providers want an
 * app password), and writes that file (0600: it holds the password). It sources /usr/share/e72/neomuttrc, the
 * E72's defaults: a narrow index, HTML through elinks (/usr/share/e72/mailcap), and Ctrl-B, which lists the
 * message's links and opens one in the browser (e72-open -p). Then, and every other time, it runs neomutt.
 *
 *   e72-mail [neomutt arguments]   the mail client (the Mail shortcut)
 *   e72-mail --setup               ask again (the old file is replaced) */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

static void ask(const char *q, const char *def, char *out, size_t n, int secret)
{
	struct termios t0, t1;
	int hidden = secret && !tcgetattr(0, &t0);
	if (hidden) {
		t1 = t0;
		t1.c_lflag &= (tcflag_t)~ECHO;
		tcsetattr(0, TCSANOW, &t1);
	}
	if (def && def[0])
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

/* a value inside neomuttrc's double quotes: \ " $ ` escaped */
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

static int setup(const char *dir, const char *rc)
{
	char addr[128], imap[128], smtp[128], user[128], pass[256], d1[140], d2[140];
	printf("Mail setup (once; e72-mail --setup to change it). Ctrl-C stops.\n\n");
	do
		ask("E-mail address", NULL, addr, sizeof(addr), 0);
	while (!strchr(addr, '@'));
	const char *dom = strchr(addr, '@') + 1;
	snprintf(d1, sizeof(d1), "imap.%s", dom);
	snprintf(d2, sizeof(d2), "smtp.%s", dom);
	ask("IMAP server (incoming, TLS port 993)", d1, imap, sizeof(imap), 0);
	ask("SMTP server (outgoing, TLS port 465)", d2, smtp, sizeof(smtp), 0);
	ask("Login", addr, user, sizeof(user), 0);
	ask("Password (an app password if your provider has them)", NULL, pass, sizeof(pass), 1);
	mkdir(dir, 0700);
	char tmp[300];
	snprintf(tmp, sizeof(tmp), "%s.tmp", rc);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) {
		fprintf(stderr, "e72-mail: %s: %s\n", tmp, strerror(errno));
		return 1;
	}
	fprintf(f, "# written by e72-mail (private: the password). e72-mail --setup writes it again.\n"
		   "source /usr/share/e72/neomuttrc\n");
	put(f, "from", addr);
	put(f, "imap_user", user);
	put(f, "imap_pass", pass);
	char url[300];
	snprintf(url, sizeof(url), "imaps://%s/", imap);
	put(f, "folder", url);
	fprintf(f, "set spoolfile = \"+INBOX\"\nset record = \"\"\nset postponed = \"+Drafts\"\n");
	put(f, "smtp_user", user);
	put(f, "smtp_pass", pass);
	snprintf(url, sizeof(url), "smtps://%s:465/", smtp);
	put(f, "smtp_url", url);
	fprintf(f, "# port 587 with STARTTLS instead: set smtp_url = \"smtp://%s:587/\" and set ssl_starttls = yes\n", smtp);
	memset(pass, 0, sizeof(pass));
	if (fclose(f) || rename(tmp, rc)) {
		fprintf(stderr, "e72-mail: %s: %s\n", rc, strerror(errno));
		return 1;
	}
	printf("\nsaved %s\n", rc);
	return 0;
}

int main(int argc, char **argv)
{
	const char *home = getenv("HOME");
	char dir[200], rc[260], cache[200];
	if (!home || !home[0])
		home = "/root";
	snprintf(dir, sizeof(dir), "%s/.config/neomutt", home);
	snprintf(rc, sizeof(rc), "%s/neomuttrc", dir);
	snprintf(cache, sizeof(cache), "%s/.config", home);
	mkdir(cache, 0755);
	snprintf(cache, sizeof(cache), "%s/.cache", home);
	mkdir(cache, 0755);
	snprintf(cache, sizeof(cache), "%s/.cache/neomutt", home);
	mkdir(cache, 0700);
	int again = argc > 1 && !strcmp(argv[1], "--setup");
	if ((again || access(rc, F_OK)) && setup(dir, rc))
		return 1;
	if (again)
		return 0;
	char *args[32] = {"neomutt"};
	int k = 1;
	for (int i = 1; i < argc && k < 31; i++)
		args[k++] = argv[i];
	args[k] = NULL;
	execvp("neomutt", args);
	fprintf(stderr, "e72-mail: neomutt: %s (apk add neomutt)\n", strerror(errno));
	return 127;
}
