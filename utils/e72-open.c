/* SPDX-License-Identifier: MIT */
/* e72-open: open a web link in the E72's browser from a terminal program.
 *
 * The browser (NetSurf, e72-browser) is a full-screen program the desktop runs; a program in a terminal tab
 * cannot start it itself. So e72-open hands the link to e72shell: an "open <url>" line on the FIFO
 * /run/e72shell.open (root only). The shell runs the browser as a shortcut would and comes back to the tab when
 * it ends.
 *
 *   e72-open <http(s) url>   open it
 *   e72-open -p              pick: the links in a message read on stdin (the mail client pipes it: neomutt's
 *                            Ctrl-B, /usr/share/e72/neomuttrc), a numbered list on the terminal, the number
 *                            opens one
 * Without the desktop (a console, ssh) the link is printed instead. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define FIFO "/run/e72shell.open"
#define MAXLINKS 60

static int open_url(const char *u)
{
	if (strncmp(u, "http://", 7) && strncmp(u, "https://", 8)) {
		fprintf(stderr, "e72-open: only http and https links\n");
		return 2;
	}
	if (strchr(u, '\n') || strlen(u) > 1900) {
		fprintf(stderr, "e72-open: not a link\n");
		return 2;
	}
	int fd = open(FIFO, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		printf("no desktop (e72shell) to open it in; the link:\n%s\n", u);
		return 1;
	}
	char line[2048];
	int n = snprintf(line, sizeof(line), "open %s\n", u);
	ssize_t w = write(fd, line, (size_t)n);
	close(fd);
	if (w != n) {
		fprintf(stderr, "e72-open: %s: %s\n", FIFO, w < 0 ? strerror(errno) : "short write");
		return 1;
	}
	return 0;
}

/* a link ends at a space, a quote, angle brackets; trailing punctuation is not part of it */
static int link_char(int c) { return c > ' ' && c < 127 && c != '"' && c != '\'' && c != '<' && c != '>' && c != '`'; }

static int pick(void)
{
	static char text[512 * 1024];
	size_t n = fread(text, 1, sizeof(text) - 1, stdin);
	text[n] = 0;
	char *links[MAXLINKS];
	int k = 0;
	for (char *p = text; k < MAXLINKS && (p = strstr(p, "http")); ) {
		if (strncmp(p, "http://", 7) && strncmp(p, "https://", 8)) {
			p += 4;
			continue;
		}
		char *e = p;
		while (*e && link_char((unsigned char)*e))
			e++;
		while (e > p && strchr(".,;:)]}!?", e[-1]))
			e--;
		size_t len = (size_t)(e - p);
		char *l = len > 10 ? strndup(p, len) : NULL;
		int dup = 0;
		for (int i = 0; l && i < k; i++)
			dup |= !strcmp(links[i], l);
		if (l && !dup)
			links[k++] = l;
		else
			free(l);
		p = e;
	}
	FILE *tty = fopen("/dev/tty", "r+");
	if (!tty) {
		for (int i = 0; i < k; i++)
			printf("%d %s\n", i + 1, links[i]);
		return k ? 0 : 1;
	}
	if (!k) {
		fprintf(tty, "\nno links in this message. Enter: back ");
		fflush(tty);
		fgetc(tty);
		return 1;
	}
	struct winsize ws = {0};
	int cols = ioctl(fileno(tty), TIOCGWINSZ, &ws) == 0 && ws.ws_col > 20 ? ws.ws_col : 53;
	fprintf(tty, "\n");
	for (int i = 0; i < k; i++) {
		int w = cols - 4;
		fprintf(tty, "%2d %.*s%s\n", i + 1, (int)strlen(links[i]) > w ? w - 1 : w, links[i], (int)strlen(links[i]) > w ? "~" : "");
	}
	fprintf(tty, "link number (Enter: none): ");
	fflush(tty);
	char a[16];
	if (!fgets(a, sizeof(a), tty))
		return 1;
	int c = atoi(a);
	if (c < 1 || c > k)
		return 1;
	return open_url(links[c - 1]);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "-p"))
		return pick();
	if (argc == 2 && argv[1][0] != '-')
		return open_url(argv[1]);
	fprintf(stderr, "usage: e72-open <http(s) url> | -p (the links of a message on stdin)\n");
	return 2;
}
