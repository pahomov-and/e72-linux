/* SPDX-License-Identifier: MIT */
/* e72-gprsd: automatic mobile data (GPRS) on the Nokia E72.
 *
 * Waits until the modem runtime (e72rt, started by e72-mobile-boot.sh) is registered, then runs
 * e5gprs <APN> (the PDP context over Phonet; cell patch 0019 makes it exit 3 when the context is lost)
 * and configures the interface it reports: address /32, link up, default route with metric 600, so a
 * Wi-Fi default route (udhcpc, metric 0) wins while Wi-Fi is up and mobile data carries the traffic
 * otherwise. The operator's DNS goes into /etc/resolv.conf only while no other interface has a default
 * route; the file it replaced comes back when data goes down (unless Wi-Fi's dhcp wrote a new one).
 * The same policy as upstream E5's `mobile` shell script, here in C (project rule: no shell loops on
 * the phone).
 *
 * A lost or failed connection is retried: 10 s, doubling up to 5 min; 5 s after a connection that was up
 * for a minute or more.
 *
 *   /etc/e72-mobile.conf  DATA=on|off (default on), APN=<name> (default internet), RADIO=on|off (default
 *                         on); written by e72shell Settings, re-read on SIGHUP (an APN change, DATA=off or
 *                         RADIO=off drops the connection)
 *   /run/e72-gprsd.state  one line: off | no-modem | no-network | connecting | on <ifname> | retry <s> |
 *                         sim-lost (retry: the wait before the next attempt; sim-lost: the runtime created
 *                         /run/e72-mobile/sim-stalled, cell/0021: the firmware's SIM link is dead until
 *                         reboot, a new attach would hang, so no new attempts; a connection that is up stays)
 *                         | radio-off
 *   /run/e72-gprsd.log    e5gprs output and ours (private: holds the address the network gave)
 *   /run/e72-gprsd.pid
 *
 *   e72-gprsd [-f]        -f: stay in the foreground
 * Radio (flight mode): RADIO=off sends MTC_STATE_REQ RF_INACTIVE (0x0a) to the modem, RADIO=on MTC_NORMAL
 * (0x01): the request e72-mobile-boot.sh uses to switch the radio on after the Symbian "Offline" handoff;
 * it does not persist in the modem. Only once the boot step is done (state registered / not-registered),
 * so it never races the boot's own radio-on; the boot leaves the radio on, so RADIO=off is applied then.
 * Never written: the network mode (GSS), it persists into Symbian. */
#define _GNU_SOURCE	/* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/phonet.h>
#include <linux/rtnetlink.h>

#ifndef AF_PHONET
#define AF_PHONET 35
#endif
#define PN_MTC 0x15
#define MTC_STATE_REQ 0x01
#define MTC_STATE_RESP 0x64
#define MTC_NORMAL 0x01
#define MTC_RF_INACTIVE 0x0a
#define RADIO_ON_WAIT 20	/* s after radio on before the first attach: registration */

/* paths: -D overrides are for the host test only */
#ifndef ETC
#define ETC "/etc"
#endif
#ifndef VAR_RUN
#define VAR_RUN "/run"
#endif
#ifndef E5GPRS_CARD
#define E5GPRS_CARD "/card/linux/cell/e5gprs"
#endif
#define CONF ETC "/e72-mobile.conf"
#define RESOLV ETC "/resolv.conf"
#define STATE_F VAR_RUN "/e72-gprsd.state"
#define LOG_F VAR_RUN "/e72-gprsd.log"
#define PID_F VAR_RUN "/e72-gprsd.pid"
#define RUN VAR_RUN "/e72-mobile"
#define MODEM_STATE RUN "/state"
#define SIM_STALLED RUN "/sim-stalled"
#define E5GPRS RUN "/e5gprs"	/* run from tmpfs: vfat exec bits depend on the mount options */
#define RESOLV_SAVED RUN "/resolv.conf.saved"
#define METRIC 600
#define LOG_MAX (256 * 1024)
#define CONNECT_TIMEOUT 180	/* e5gprs itself gives up after about 30 s + 90 s */
#define RETRY_FIRST 10
#define RETRY_MAX 300
#define RETRY_AFTER_UP 5
#define UP_LONG 60

static volatile sig_atomic_t hup, term;
static void on_hup(int s) { (void)s; hup = 1; }
static void on_term(int s) { (void)s; term = 1; }

static int data_on = 1, radio_on = 1, radio_applied = 1;	/* the boot step leaves the radio on */
static time_t radio_next;
static char apn[64] = "internet";

static pid_t child;
static int child_fd = -1, logfd = -1;
static char child_apn[64], linebuf[512];
static size_t linelen;
static long log_bytes;
static time_t started, up_since, next_try;
static int backoff, active, stopping;
static char ifname[IF_NAMESIZE], ip[16], dns[2][16], our_resolv[160];

static time_t now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

static void log_open(void)
{
	if (logfd >= 0)
		close(logfd);
	logfd = open(LOG_F, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	log_bytes = 0;
}

static void log_write(const char *s, size_t n)
{
	if (log_bytes + (long)n > LOG_MAX)
		log_open();
	if (logfd >= 0 && write(logfd, s, n) == (ssize_t)n)
		log_bytes += (long)n;
}

static void say(const char *fmt, ...)
{
	char b[300];
	va_list a;
	va_start(a, fmt);
	int n = vsnprintf(b, sizeof(b) - 1, fmt, a);
	va_end(a);
	if (n < 0)
		return;
	if (n > (int)sizeof(b) - 2)
		n = sizeof(b) - 2;
	char t[360];
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);	/* seconds since boot: the time base of e72rt's log and recordings (vt) */
	int m = snprintf(t, sizeof(t), "%5ld.%01ld e72-gprsd: %.*s\n", (long)ts.tv_sec, ts.tv_nsec / 100000000, n, b);
	log_write(t, (size_t)m);
}

/* small whole-file helpers */
static int read_file(const char *p, char *b, size_t n)
{
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	b[r] = 0;
	return (int)r;
}

static int write_file(const char *p, const char *s, mode_t mode)
{
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", p);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return -1;
	size_t n = strlen(s);
	int ok = write(fd, s, n) == (ssize_t)n;
	close(fd);
	if (!ok || rename(tmp, p)) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static void set_state(const char *fmt, ...)
{
	static char last[64];
	char b[64];
	va_list a;
	va_start(a, fmt);
	vsnprintf(b, sizeof(b) - 2, fmt, a);
	va_end(a);
	strcat(b, "\n");
	if (!strcmp(b, last))
		return;
	snprintf(last, sizeof(last), "%s", b);
	write_file(STATE_F, b, 0644);
	say("state %.*s", (int)strlen(b) - 1, b);
}

/* ---------- configuration ---------- */
static void load_conf(void)
{
	char b[512];
	data_on = 1;
	radio_on = 1;
	snprintf(apn, sizeof(apn), "internet");
	if (read_file(CONF, b, sizeof(b)) < 0)
		return;
	for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) {
		l[strcspn(l, "\r")] = 0;
		if (!strncmp(l, "DATA=", 5))
			data_on = strcmp(l + 5, "off") != 0;
		else if (!strncmp(l, "RADIO=", 6))
			radio_on = strcmp(l + 6, "off") != 0;
		else if (!strncmp(l, "APN=", 4)) {
			char a[64];
			size_t k = 0;
			for (const char *c = l + 4; *c && k < sizeof(a) - 1; c++)	/* APN: letters, digits, . - _ */
				if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
				    *c == '.' || *c == '-' || *c == '_')
					a[k++] = *c;
			a[k] = 0;
			if (k)
				snprintf(apn, sizeof(apn), "%s", a);
		}
	}
}

/* ---------- radio: MTC state request over Phonet ---------- */
static int mtc_set(int on)
{
	int fd = socket(AF_PHONET, SOCK_DGRAM | SOCK_CLOEXEC, PN_PROTO_PHONET);
	if (fd < 0)
		return -1;
	struct sockaddr_pn local = {.spn_family = AF_PHONET, .spn_dev = 0x6c};	/* object 0: any free one */
	struct sockaddr_pn to = {.spn_family = AF_PHONET, .spn_dev = 0, .spn_resource = PN_MTC};
	static uint8_t tid = 0x20;
	uint8_t m[4] = {++tid, MTC_STATE_REQ, on ? MTC_NORMAL : MTC_RF_INACTIVE, 0x00}, r[64];
	int ok = -1;
	if (!bind(fd, (struct sockaddr *)&local, sizeof(local)) &&
	    sendto(fd, m, sizeof(m), 0, (struct sockaddr *)&to, sizeof(to)) == sizeof(m)) {
		time_t end = now() + 3;
		while (now() < end) {
			struct pollfd p = {.fd = fd, .events = POLLIN};
			if (poll(&p, 1, 1000) <= 0)
				continue;
			ssize_t n = recv(fd, r, sizeof(r), 0);
			if (n >= 3 && r[0] == tid && r[1] == MTC_STATE_RESP) {
				say("radio %s: MTC state response status %02x", on ? "on" : "off", r[2]);
				ok = r[2] == 0 ? 0 : -1;
				break;
			}
		}
		if (ok && now() >= end)
			say("radio %s: no MTC state response", on ? "on" : "off");
	} else
		say("radio %s: phonet: %s", on ? "on" : "off", strerror(errno));
	close(fd);
	return ok;
}

/* ---------- the modem runtime ---------- */
enum { M_NONE, M_WAIT, M_UP };
static int modem(void)
{
	char s[32], p[16];
	if (read_file(MODEM_STATE, s, sizeof(s)) <= 0)
		return M_NONE;
	if (read_file(RUN "/e72rt.pid", p, sizeof(p)) > 0 && kill(atoi(p), 0) && errno == ESRCH)
		return M_NONE;
	if (!strncmp(s, "registered", 10))
		return M_UP;
	/* the boot step stops asking after 20 tries; the network may still come: the attach decides */
	if (!strncmp(s, "not-registered", 14))
		return M_UP;
	if (!strncmp(s, "starting", 8))
		return M_WAIT;
	return M_NONE;	/* stopped, unavailable, no-imei, bad-imei, too-late */
}

/* ---------- netlink ---------- */
static int nl_talk(struct nlmsghdr *nh)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -errno;
	struct sockaddr_nl k = {.nl_family = AF_NETLINK};
	int err = -EIO;
	if (sendto(fd, nh, nh->nlmsg_len, 0, (struct sockaddr *)&k, sizeof(k)) == (ssize_t)nh->nlmsg_len) {
		char buf[512];
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		struct nlmsghdr *r = (void *)buf;
		if (n >= (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr)) && r->nlmsg_type == NLMSG_ERROR)
			err = ((struct nlmsgerr *)NLMSG_DATA(r))->error;
	}
	close(fd);
	return err;
}

static void add_attr(struct nlmsghdr *nh, int type, const void *data, int len)
{
	struct rtattr *a = (void *)((char *)nh + NLMSG_ALIGN(nh->nlmsg_len));
	a->rta_type = (unsigned short)type;
	a->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(a), data, (size_t)len);
	nh->nlmsg_len = NLMSG_ALIGN(nh->nlmsg_len) + RTA_ALIGN(a->rta_len);
}

static int addr_add(unsigned idx, struct in_addr a)
{
	struct {
		struct nlmsghdr nh;
		struct ifaddrmsg ifa;
		char attrs[64];
	} m;
	memset(&m, 0, sizeof(m));
	m.nh.nlmsg_len = NLMSG_LENGTH(sizeof(m.ifa));
	m.nh.nlmsg_type = RTM_NEWADDR;
	m.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_REPLACE | NLM_F_ACK;
	m.ifa.ifa_family = AF_INET;
	m.ifa.ifa_prefixlen = 32;
	m.ifa.ifa_scope = RT_SCOPE_UNIVERSE;
	m.ifa.ifa_index = idx;
	add_attr(&m.nh, IFA_LOCAL, &a, 4);
	add_attr(&m.nh, IFA_ADDRESS, &a, 4);
	return nl_talk(&m.nh);
}

static int route_default(unsigned idx)
{
	struct {
		struct nlmsghdr nh;
		struct rtmsg rt;
		char attrs[64];
	} m;
	memset(&m, 0, sizeof(m));
	m.nh.nlmsg_len = NLMSG_LENGTH(sizeof(m.rt));
	m.nh.nlmsg_type = RTM_NEWROUTE;
	m.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
	m.rt.rtm_family = AF_INET;
	m.rt.rtm_table = RT_TABLE_MAIN;
	m.rt.rtm_protocol = RTPROT_STATIC;
	m.rt.rtm_scope = RT_SCOPE_LINK;	/* point-to-point: no gateway */
	m.rt.rtm_type = RTN_UNICAST;
	uint32_t oif = idx, prio = METRIC;
	add_attr(&m.nh, RTA_OIF, &oif, 4);
	add_attr(&m.nh, RTA_PRIORITY, &prio, 4);
	int e = nl_talk(&m.nh);
	return e == -EEXIST ? 0 : e;
}

static int link_up(const char *name)
{
	struct ifreq r;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, IFNAMSIZ, "%s", name);
	int e = ioctl(fd, SIOCGIFFLAGS, &r);
	if (!e) {
		r.ifr_flags |= IFF_UP;
		e = ioctl(fd, SIOCSIFFLAGS, &r);
	}
	close(fd);
	return e;
}

/* a default route on another interface (Wi-Fi, USB): /proc/net/route, destination and mask 0, up */
static int other_default(void)
{
	char b[4096];
	if (read_file("/proc/net/route", b, sizeof(b)) < 0)
		return 0;
	char *save = NULL;
	for (char *l = strtok_r(b, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
		char dev[IF_NAMESIZE + 1];
		unsigned long dst, gw, mask;
		unsigned flags;
		if (sscanf(l, "%16s %lx %lx %x %*d %*d %*d %lx", dev, &dst, &gw, &flags, &mask) != 5)
			continue;
		if (!dst && !mask && (flags & 1 /* RTF_UP */) && strcmp(dev, ifname))
			return 1;
	}
	return 0;
}

/* ---------- DNS ---------- */
static void dns_restore(void);
static void dns_apply(void)
{
	if (!dns[0][0])
		return;
	if (other_default()) {	/* Wi-Fi's dhcp owns resolv.conf while it has the default route */
		dns_restore();	/* back (Wi-Fi returned without a new dhcp "bound") */
		return;
	}
	char cur[1024];
	int n = read_file(RESOLV, cur, sizeof(cur));
	if (n >= 0 && !strcmp(cur, our_resolv))
		return;
	struct stat st;
	if (stat(RESOLV_SAVED, &st))
		write_file(RESOLV_SAVED, n >= 0 ? cur : "", 0644);
	if (write_file(RESOLV, our_resolv, 0644))
		say("%s: %s", RESOLV, strerror(errno));
	else
		say("DNS of the mobile network in %s (no other default route)", RESOLV);
}

static void dns_restore(void)
{
	char cur[1024], saved[1024];
	if (read_file(RESOLV_SAVED, saved, sizeof(saved)) < 0)
		return;
	/* only over our own file: Wi-Fi's dhcp may have written its own since */
	if (read_file(RESOLV, cur, sizeof(cur)) >= 0 && !strcmp(cur, our_resolv)) {
		write_file(RESOLV, saved, 0644);
		say("%s restored", RESOLV);
	}
	unlink(RESOLV_SAVED);
}

/* ---------- e5gprs ---------- */
static int copy_e5gprs(void)
{
	struct stat a, b;
	if (stat(E5GPRS_CARD, &a))
		return -1;
	if (!stat(E5GPRS, &b) && a.st_size == b.st_size && a.st_mtime <= b.st_mtime)
		return 0;
	int in = open(E5GPRS_CARD, O_RDONLY | O_CLOEXEC), out = open(E5GPRS ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0700);
	char buf[8192];
	ssize_t n = 0;
	int ok = in >= 0 && out >= 0;
	while (ok && (n = read(in, buf, sizeof(buf))) > 0)
		ok = write(out, buf, (size_t)n) == n;
	ok = ok && n == 0;
	if (in >= 0)
		close(in);
	if (out >= 0)
		close(out);
	if (!ok || rename(E5GPRS ".tmp", E5GPRS)) {
		unlink(E5GPRS ".tmp");
		return -1;
	}
	return 0;
}

static void start_child(void)
{
	if (copy_e5gprs()) {
		say("no %s", E5GPRS_CARD);
		backoff = RETRY_MAX;
		next_try = now() + backoff;
		return;
	}
	int p[2];
	if (pipe2(p, O_CLOEXEC))
		return;
	pid_t pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		return;
	}
	if (pid == 0) {
		dup2(p[1], 1);
		dup2(p[1], 2);
		int nul = open("/dev/null", O_RDONLY);
		if (nul >= 0)
			dup2(nul, 0);
		signal(SIGHUP, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		execl(E5GPRS, "e5gprs", apn, (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	child = pid;
	child_fd = p[0];
	fcntl(child_fd, F_SETFL, O_NONBLOCK);
	snprintf(child_apn, sizeof(child_apn), "%s", apn);
	linelen = 0;
	ifname[0] = ip[0] = dns[0][0] = dns[1][0] = 0;
	active = stopping = 0;
	started = now();
	say("connecting, APN %s", apn);
	set_state("connecting");
}

static void configured(void)
{
	unsigned idx = if_nametoindex(ifname);
	struct in_addr a;
	if (!idx || inet_pton(AF_INET, ip, &a) != 1) {
		say("CONTEXT ACTIVE without a usable interface/address (%s)", ifname);
		kill(child, SIGTERM);
		stopping = 1;
		return;
	}
	int e1 = addr_add(idx, a), e2 = link_up(ifname), e3 = route_default(idx);
	if (e1 || e2 || e3)
		say("%s setup: address %d, link %d, route %d", ifname, e1, e2, e3);
	int k = snprintf(our_resolv, sizeof(our_resolv), "# e72-gprsd: mobile data\n");
	for (int i = 0; i < 2; i++)
		if (dns[i][0])
			k += snprintf(our_resolv + k, sizeof(our_resolv) - (size_t)k, "nameserver %s\n", dns[i]);
	active = 1;
	up_since = now();
	set_state("on %s", ifname);
	dns_apply();
}

static void child_line(char *l)
{
	if (!strncmp(l, "IFNAME ", 7))
		snprintf(ifname, sizeof(ifname), "%.15s", l + 7);
	else if (!strncmp(l, "IP ", 3))
		snprintf(ip, sizeof(ip), "%.15s", l + 3);
	else if (!strncmp(l, "DNS1 ", 5))
		snprintf(dns[0], sizeof(dns[0]), "%.15s", l + 5);
	else if (!strncmp(l, "DNS2 ", 5))
		snprintf(dns[1], sizeof(dns[1]), "%.15s", l + 5);
	else if (!strncmp(l, "CONTEXT ACTIVE on ", 18) && !active) {
		snprintf(ifname, sizeof(ifname), "%.15s", l + 18);
		configured();
	}
}

static void child_read(void)
{
	char b[1024];
	ssize_t n;
	while (child_fd >= 0 && (n = read(child_fd, b, sizeof(b))) > 0) {
		log_write(b, (size_t)n);
		for (ssize_t i = 0; i < n; i++) {
			if (b[i] != '\n')
				linebuf[linelen++] = b[i];
			if (b[i] == '\n' || linelen == sizeof(linebuf) - 1) {
				linebuf[linelen] = 0;
				child_line(linebuf);
				linelen = 0;
			}
		}
	}
	if (n == 0 && child_fd >= 0) {
		close(child_fd);
		child_fd = -1;
	}
}

static void child_gone(int st)
{
	child_read();
	if (child_fd >= 0) {
		close(child_fd);
		child_fd = -1;
	}
	child = 0;
	int was_up = active, up_for = active ? (int)(now() - up_since) : 0;
	active = 0;
	dns_restore();
	if (WIFEXITED(st))
		say("e5gprs exited %d%s", WEXITSTATUS(st), was_up ? "" : " before the context was active");
	else
		say("e5gprs killed by signal %d", WTERMSIG(st));
	if (stopping)
		backoff = RETRY_AFTER_UP;	/* stopped on purpose: let GPDS finish the deactivation */
	else if (was_up && up_for >= UP_LONG)
		backoff = RETRY_AFTER_UP;
	else
		backoff = backoff < RETRY_FIRST ? RETRY_FIRST : backoff * 2 > RETRY_MAX ? RETRY_MAX : backoff * 2;
	next_try = now() + backoff;
	stopping = 0;
}

static void stop_child(const char *why)
{
	if (!child)
		return;
	say("stopping the connection: %s", why);
	stopping = 1;
	kill(child, SIGTERM);
	/* e5gprs asks GPDS to deactivate (up to 5 s) */
	for (int i = 0; i < 80; i++) {
		int st;
		if (waitpid(child, &st, WNOHANG) == child) {
			child_gone(st);
			return;
		}
		child_read();
		usleep(100000);
	}
	kill(child, SIGKILL);
	int st;
	if (waitpid(child, &st, 0) == child)
		child_gone(st);
}

/* ---------- main ---------- */
static int already_running(void)
{
	char b[16], c[64];
	if (read_file(PID_F, b, sizeof(b)) <= 0)
		return 0;
	int pid = atoi(b);
	if (pid <= 0 || pid == getpid() || kill(pid, 0))
		return 0;
	snprintf(c, sizeof(c), "/proc/%d/comm", pid);
	return read_file(c, b, sizeof(b)) > 0 && !strncmp(b, "e72-gprsd", 9);
}

int main(int argc, char **argv)
{
	int fg = argc > 1 && !strcmp(argv[1], "-f");
	if (argc > 1 && !fg) {
		fprintf(stderr, "usage: e72-gprsd [-f]\n");
		return 2;
	}
	if (already_running())
		return 0;
	if (!fg) {
		pid_t p = fork();
		if (p < 0)
			return 1;
		if (p > 0)
			return 0;
		setsid();
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(nul, 2);
			if (nul > 2)
				close(nul);
		}
		if (chdir("/")) {}
	}
	char pb[16];
	snprintf(pb, sizeof(pb), "%d\n", getpid());
	write_file(PID_F, pb, 0644);
	struct sigaction sa = {0};
	sa.sa_handler = on_hup;
	sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = on_term;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	log_open();
	load_conf();
	say("started: data %s, APN %s, radio %s", data_on ? "on" : "off", apn, radio_on ? "on" : "off");

	while (!term) {
		if (hup) {
			hup = 0;
			load_conf();
			say("configuration: data %s, APN %s, radio %s", data_on ? "on" : "off", apn, radio_on ? "on" : "off");
			radio_next = 0;
			if (child && !radio_on)
				stop_child("radio switched off");
			else if (child && !data_on)
				stop_child("mobile data switched off");
			else if (child && strcmp(apn, child_apn))
				stop_child("APN changed");
			backoff = 0;
			next_try = now();
		}
		int m = modem();
		if (m == M_UP && radio_on != radio_applied && now() >= radio_next) {
			if (!radio_on && child)
				stop_child("radio switched off");
			if (!mtc_set(radio_on)) {
				radio_applied = radio_on;
				backoff = 0;
				next_try = now() + (radio_on ? RADIO_ON_WAIT : 0);
			} else
				radio_next = now() + 10;
		}
		if (!radio_on)
			set_state("radio-off");
		else if (!data_on)
			set_state("off");
		else if (!child) {
			struct stat st;
			if (m == M_NONE)
				set_state("no-modem");
			else if (radio_on != radio_applied)
				set_state("no-network");	/* radio on, not applied yet */
			else if (!stat(SIM_STALLED, &st))
				set_state("sim-lost");
			else if (m == M_WAIT)
				set_state("no-network");
			else if (now() >= next_try)
				start_child();
			else
				set_state("retry %d", backoff);	/* the wait, not a countdown: the file changes once */
		} else if (!active && now() - started > CONNECT_TIMEOUT) {
			stop_child("no context within the time limit");
			backoff = RETRY_FIRST;
			next_try = now() + backoff;
		}
		if (active)
			dns_apply();

		struct pollfd p = {.fd = child_fd, .events = POLLIN};
		poll(&p, 1, child_fd >= 0 ? 1000 : 2000);
		child_read();
		int st;
		if (child && waitpid(child, &st, WNOHANG) == child)
			child_gone(st);
	}
	stop_child("e72-gprsd stopped");
	set_state("off");
	unlink(PID_F);
	return 0;
}
