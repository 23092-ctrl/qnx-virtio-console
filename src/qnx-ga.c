/*
 * qnx-ga: a QEMU guest agent for QNX 8.0. It speaks the QEMU Guest Agent protocol (JSON
 * commands and responses, as qemu-ga does) on the virtio port org.qemu.guest_agent.0 that
 * devc-virtio-console provides, so libvirt (virsh), Proxmox and other hosts can query and
 * control QNX: identity, time, network addresses, filesystems, command execution, reboot.
 *
 *   qnx-ga [-p /dev/virtio-ports/org.qemu.guest_agent.0] [-v]
 *
 * Protocol reference: QEMU's qga/qapi-schema.json. Unknown commands get a CommandNotFound
 * error, as with qemu-ga.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/syspage.h>
#include <sys/sysmgr.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static int verbose;

/* ---- a small JSON parser (objects, arrays, strings, numbers, true/false/null) ------------ */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;
typedef struct jv {
	jtype t;
	double num;
	bool b;
	char *str;           /* J_STR; also the key when inside an object */
	struct jv *kids;     /* J_ARR, J_OBJ: first child */
	struct jv *next;     /* sibling */
	char *key;
} jv;

static const char *jp;

static void jskip(void) { while (*jp && isspace((unsigned char)*jp)) jp++; }

static jv *jnew(jtype t) { jv *v = calloc(1, sizeof *v); v->t = t; return v; }

static void jfree(jv *v)
{
	while (v) {
		jv *n = v->next;
		jfree(v->kids);
		free(v->str);
		free(v->key);
		free(v);
		v = n;
	}
}

static char *jstring(void)
{
	if (*jp != '"')
		return NULL;
	jp++;
	size_t cap = 64, n = 0;
	char *s = malloc(cap);
	while (*jp && *jp != '"') {
		char c = *jp++;
		if (c == '\\' && *jp) {
			c = *jp++;
			switch (c) {
			case 'n': c = '\n'; break;
			case 't': c = '\t'; break;
			case 'r': c = '\r'; break;
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'u': { /* keep ASCII, replace the rest */
				unsigned u = 0;
				for (int i = 0; i < 4 && isxdigit((unsigned char)*jp); i++, jp++)
					u = u * 16 + (unsigned)(isdigit((unsigned char)*jp) ? *jp - '0' : (tolower(*jp) - 'a' + 10));
				c = u < 128 ? (char)u : '?';
				break;
			}
			default: break; /* \" \\ \/ */
			}
		}
		if (n + 2 > cap)
			s = realloc(s, cap *= 2);
		s[n++] = c;
	}
	if (*jp != '"') {
		free(s);
		return NULL;
	}
	jp++;
	s[n] = '\0';
	return s;
}

static jv *jvalue(int depth)
{
	if (depth > 32)
		return NULL;
	jskip();
	if (*jp == '{' || *jp == '[') {
		bool obj = *jp == '{';
		jv *v = jnew(obj ? J_OBJ : J_ARR), **tail = &v->kids;
		jp++;
		jskip();
		if (*jp == (obj ? '}' : ']')) {
			jp++;
			return v;
		}
		for (;;) {
			char *key = NULL;
			if (obj) {
				jskip();
				if (!(key = jstring())) break;
				jskip();
				if (*jp++ != ':') { free(key); break; }
			}
			jv *k = jvalue(depth + 1);
			if (!k) { free(key); break; }
			k->key = key;
			*tail = k;
			tail = &k->next;
			jskip();
			if (*jp == ',') { jp++; continue; }
			if (*jp == (obj ? '}' : ']')) { jp++; return v; }
			break;
		}
		jfree(v);
		return NULL;
	}
	if (*jp == '"') {
		char *s = jstring();
		if (!s) return NULL;
		jv *v = jnew(J_STR);
		v->str = s;
		return v;
	}
	if (!strncmp(jp, "true", 4)) { jp += 4; jv *v = jnew(J_BOOL); v->b = true; return v; }
	if (!strncmp(jp, "false", 5)) { jp += 5; return jnew(J_BOOL); }
	if (!strncmp(jp, "null", 4)) { jp += 4; return jnew(J_NULL); }
	char *end;
	double d = strtod(jp, &end);
	if (end == jp)
		return NULL;
	jp = end;
	jv *v = jnew(J_NUM);
	v->num = d;
	return v;
}

static jv *jget(jv *obj, const char *key)
{
	if (!obj || obj->t != J_OBJ)
		return NULL;
	for (jv *k = obj->kids; k; k = k->next)
		if (k->key && !strcmp(k->key, key))
			return k;
	return NULL;
}

/* ---- response building -------------------------------------------------------------------- */

typedef struct {
	char *s;
	size_t n, cap;
} buf_t;

static void bput(buf_t *b, const char *fmt, ...)
{
	va_list ap;
	for (;;) {
		va_start(ap, fmt);
		int k = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
		va_end(ap);
		if (k >= 0 && b->n + (size_t)k < b->cap) {
			b->n += (size_t)k;
			return;
		}
		b->cap = b->cap ? b->cap * 2 + (size_t)k : 4096;
		b->s = realloc(b->s, b->cap);
	}
}

static void bstr(buf_t *b, const char *s)
{
	bput(b, "\"");
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') bput(b, "\\%c", c);
		else if (c == '\n') bput(b, "\\n");
		else if (c < 0x20 || c >= 0x7f) bput(b, "\\u%04x", c);
		else bput(b, "%c", c);
	}
	bput(b, "\"");
}

static void b64(buf_t *b, const unsigned char *d, size_t n)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	bput(b, "\"");
	for (size_t i = 0; i < n; i += 3) {
		unsigned v = (unsigned)d[i] << 16 | (i + 1 < n ? (unsigned)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
		bput(b, "%c%c%c%c", t[v >> 18 & 63], t[v >> 12 & 63], i + 1 < n ? t[v >> 6 & 63] : '=', i + 2 < n ? t[v & 63] : '=');
	}
	bput(b, "\"");
}

static void error(buf_t *b, const char *cls, const char *desc)
{
	b->n = 0;
	bput(b, "{\"error\": {\"class\": \"%s\", \"desc\": ", cls);
	bstr(b, desc);
	bput(b, "}}");
}

/* ---- guest-exec ----------------------------------------------------------------------------- */

#define MAX_EXEC 16
typedef struct {
	pid_t pid;
	int out, err;            /* pipes, -1 when closed */
	buf_t obuf, ebuf;
	bool exited;
	int status;
} exec_t;
static exec_t execs[MAX_EXEC];

static void drain(int *fd, buf_t *b)
{
	if (*fd < 0)
		return;
	char tmp[4096];
	ssize_t n;
	while ((n = read(*fd, tmp, sizeof tmp)) > 0) {
		if (b->n + (size_t)n + 1 > b->cap) {
			b->cap = b->n + (size_t)n + 4096;
			b->s = realloc(b->s, b->cap);
		}
		memcpy(b->s + b->n, tmp, (size_t)n);
		b->n += (size_t)n;
	}
	if (n == 0) {
		close(*fd);
		*fd = -1;
	}
}

static void cmd_exec(jv *args, buf_t *r)
{
	jv *path = jget(args, "path"), *argv = jget(args, "arg"), *cap = jget(args, "capture-output");
	if (!path || path->t != J_STR) {
		error(r, "GenericError", "guest-exec: 'path' is required");
		return;
	}
	int slot = -1;
	for (int i = 0; i < MAX_EXEC; i++)
		if (!execs[i].pid) { slot = i; break; }
	if (slot < 0) {
		error(r, "GenericError", "too many processes started and not yet collected");
		return;
	}
	char *av[64];
	int ac = 0;
	av[ac++] = path->str;
	if (argv && argv->t == J_ARR)
		for (jv *a = argv->kids; a && ac < 63; a = a->next)
			if (a->t == J_STR)
				av[ac++] = a->str;
	av[ac] = NULL;
	bool capture = cap && cap->t == J_BOOL && cap->b;
	int po[2] = {-1, -1}, pe[2] = {-1, -1};
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	if (capture && pipe(po) == 0 && pipe(pe) == 0) {
		posix_spawn_file_actions_adddup2(&fa, po[1], 1);
		posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
		posix_spawn_file_actions_addclose(&fa, po[0]);
		posix_spawn_file_actions_addclose(&fa, pe[0]);
	} else {
		posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
		capture = false;
	}
	pid_t pid;
	int e = posix_spawnp(&pid, path->str, &fa, NULL, av, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (po[1] >= 0) close(po[1]);
	if (pe[1] >= 0) close(pe[1]);
	if (e != 0) {
		if (po[0] >= 0) close(po[0]);
		if (pe[0] >= 0) close(pe[0]);
		char msg[160];
		snprintf(msg, sizeof msg, "cannot run %s: %s", path->str, strerror(e));
		error(r, "GenericError", msg);
		return;
	}
	memset(&execs[slot], 0, sizeof execs[slot]);
	execs[slot].pid = pid;
	execs[slot].out = capture ? po[0] : -1;
	execs[slot].err = capture ? pe[0] : -1;
	if (capture) {
		fcntl(po[0], F_SETFL, O_NONBLOCK);
		fcntl(pe[0], F_SETFL, O_NONBLOCK);
	}
	bput(r, "{\"return\": {\"pid\": %d}}", (int)pid);
}

static void cmd_exec_status(jv *args, buf_t *r)
{
	jv *p = jget(args, "pid");
	int slot = -1;
	for (int i = 0; p && p->t == J_NUM && i < MAX_EXEC; i++)
		if (execs[i].pid == (pid_t)p->num) { slot = i; break; }
	if (slot < 0) {
		error(r, "GenericError", "Invalid parameter 'pid'");
		return;
	}
	exec_t *x = &execs[slot];
	drain(&x->out, &x->obuf);
	drain(&x->err, &x->ebuf);
	if (!x->exited && waitpid(x->pid, &x->status, WNOHANG) == x->pid)
		x->exited = true;
	if (x->exited) {
		drain(&x->out, &x->obuf);
		drain(&x->err, &x->ebuf);
	}
	bput(r, "{\"return\": {\"exited\": %s", x->exited ? "true" : "false");
	if (x->exited) {
		if (WIFSIGNALED(x->status))
			bput(r, ", \"signal\": %d", WTERMSIG(x->status));
		else
			bput(r, ", \"exitcode\": %d", WEXITSTATUS(x->status));
		if (x->obuf.n) { bput(r, ", \"out-data\": "); b64(r, (unsigned char *)x->obuf.s, x->obuf.n); }
		if (x->ebuf.n) { bput(r, ", \"err-data\": "); b64(r, (unsigned char *)x->ebuf.s, x->ebuf.n); }
		free(x->obuf.s);
		free(x->ebuf.s);
		if (x->out >= 0) close(x->out);
		if (x->err >= 0) close(x->err);
		memset(x, 0, sizeof *x); /* collected */
	}
	bput(r, "}}");
}

/* ---- the other commands ------------------------------------------------------------------- */

static const char *commands[] = {
	"guest-sync", "guest-sync-delimited", "guest-ping", "guest-info", "guest-get-osinfo",
	"guest-get-host-name", "guest-get-time", "guest-set-time", "guest-get-timezone",
	"guest-get-users", "guest-get-vcpus", "guest-get-fsinfo", "guest-network-get-interfaces",
	"guest-exec", "guest-exec-status", "guest-shutdown",
};

static void cmd_info(buf_t *r)
{
	bput(r, "{\"return\": {\"version\": \"qnx-ga 1.0\", \"supported_commands\": [");
	for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
		bput(r, "%s{\"name\": \"%s\", \"enabled\": true, \"success-response\": %s}", i ? ", " : "",
		     commands[i], strcmp(commands[i], "guest-shutdown") ? "true" : "false");
	bput(r, "]}}");
}

static void cmd_osinfo(buf_t *r)
{
	struct utsname u;
	uname(&u);
	bput(r, "{\"return\": {\"id\": \"qnx\", \"name\": \"QNX\", \"pretty-name\": ");
	char pretty[300];
	snprintf(pretty, sizeof pretty, "QNX %s", u.release);
	bstr(r, pretty);
	bput(r, ", \"version\": ");
	bstr(r, u.release);
	bput(r, ", \"version-id\": ");
	bstr(r, u.release);
	bput(r, ", \"kernel-release\": ");
	bstr(r, u.release);
	bput(r, ", \"kernel-version\": ");
	bstr(r, u.version);
	bput(r, ", \"machine\": ");
	bstr(r, u.machine);
	bput(r, "}}");
}

static void cmd_interfaces(buf_t *r)
{
	struct ifaddrs *ifs, *a;
	if (getifaddrs(&ifs) == -1) {
		error(r, "GenericError", strerror(errno));
		return;
	}
	bput(r, "{\"return\": [");
	bool first = true;
	for (a = ifs; a; a = a->ifa_next) { /* one entry per interface, from its link address */
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_LINK)
			continue;
		struct sockaddr_dl *dl = (struct sockaddr_dl *)a->ifa_addr;
		bput(r, "%s{\"name\": ", first ? "" : ", ");
		first = false;
		bstr(r, a->ifa_name);
		if (dl->sdl_alen == 6) {
			unsigned char *m = (unsigned char *)LLADDR(dl);
			bput(r, ", \"hardware-address\": \"%02x:%02x:%02x:%02x:%02x:%02x\"", m[0], m[1], m[2], m[3], m[4], m[5]);
		}
		bput(r, ", \"ip-addresses\": [");
		bool f2 = true;
		for (struct ifaddrs *b = ifs; b; b = b->ifa_next) {
			if (!b->ifa_addr || strcmp(b->ifa_name, a->ifa_name))
				continue;
			char ip[INET6_ADDRSTRLEN];
			int prefix = 0;
			if (b->ifa_addr->sa_family == AF_INET) {
				inet_ntop(AF_INET, &((struct sockaddr_in *)b->ifa_addr)->sin_addr, ip, sizeof ip);
				if (b->ifa_netmask)
					prefix = __builtin_popcount(((struct sockaddr_in *)b->ifa_netmask)->sin_addr.s_addr);
			} else if (b->ifa_addr->sa_family == AF_INET6) {
				inet_ntop(AF_INET6, &((struct sockaddr_in6 *)b->ifa_addr)->sin6_addr, ip, sizeof ip);
				if (b->ifa_netmask)
					for (int k = 0; k < 16; k++)
						prefix += __builtin_popcount(((struct sockaddr_in6 *)b->ifa_netmask)->sin6_addr.s6_addr[k]);
			} else
				continue;
			bput(r, "%s{\"ip-address-type\": \"%s\", \"ip-address\": \"%s\", \"prefix\": %d}", f2 ? "" : ", ",
			     b->ifa_addr->sa_family == AF_INET ? "ipv4" : "ipv6", ip, prefix);
			f2 = false;
		}
		bput(r, "]}");
	}
	bput(r, "]}");
	freeifaddrs(ifs);
}

static void cmd_fsinfo(buf_t *r)
{
	static const char *mounts[] = {"/", "/data", "/system"};
	bput(r, "{\"return\": [");
	bool first = true;
	for (size_t i = 0; i < sizeof mounts / sizeof *mounts; i++) {
		struct statvfs s;
		if (statvfs(mounts[i], &s) == -1)
			continue;
		unsigned long long total = (unsigned long long)s.f_blocks * s.f_frsize;
		unsigned long long used = (unsigned long long)(s.f_blocks - s.f_bfree) * s.f_frsize;
		bput(r, "%s{\"name\": ", first ? "" : ", ");
		bstr(r, mounts[i]);
		bput(r, ", \"mountpoint\": ");
		bstr(r, mounts[i]);
		bput(r, ", \"type\": ");
		bstr(r, s.f_basetype[0] ? s.f_basetype : "unknown");
		bput(r, ", \"total-bytes\": %llu, \"used-bytes\": %llu, \"disk\": []}", total, used);
		first = false;
	}
	bput(r, "]}");
}

static void cmd_vcpus(buf_t *r)
{
	bput(r, "{\"return\": [");
	for (int i = 0; i < _syspage_ptr->num_cpu; i++)
		bput(r, "%s{\"logical-id\": %d, \"online\": true, \"can-offline\": false}", i ? ", " : "", i);
	bput(r, "]}");
}

static int pending_reboot;

/* Returns false if no response must be sent (guest-shutdown, per the protocol). */
static bool dispatch(jv *req, buf_t *r, bool *delimited)
{
	jv *ex = jget(req, "execute"), *args = jget(req, "arguments");
	if (!ex || ex->t != J_STR) {
		error(r, "GenericError", "Invalid JSON syntax: 'execute' missing");
		return true;
	}
	const char *c = ex->str;
	if (verbose)
		fprintf(stderr, "qnx-ga: %s\n", c);
	struct timespec ts;
	if (!strcmp(c, "guest-sync") || !strcmp(c, "guest-sync-delimited")) {
		jv *id = jget(args, "id");
		if (!id || id->t != J_NUM) {
			error(r, "GenericError", "Invalid parameter 'id'");
			return true;
		}
		*delimited = !strcmp(c, "guest-sync-delimited");
		bput(r, "{\"return\": %.0f}", id->num);
	} else if (!strcmp(c, "guest-ping")) {
		bput(r, "{\"return\": {}}");
	} else if (!strcmp(c, "guest-info")) {
		cmd_info(r);
	} else if (!strcmp(c, "guest-get-osinfo")) {
		cmd_osinfo(r);
	} else if (!strcmp(c, "guest-get-host-name")) {
		char h[256] = "";
		gethostname(h, sizeof h - 1);
		bput(r, "{\"return\": {\"host-name\": ");
		bstr(r, h);
		bput(r, "}}");
	} else if (!strcmp(c, "guest-get-time")) {
		clock_gettime(CLOCK_REALTIME, &ts);
		bput(r, "{\"return\": %lld}", (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec);
	} else if (!strcmp(c, "guest-set-time")) {
		jv *t = jget(args, "time");
		if (t && t->t == J_NUM) {
			long long ns = (long long)t->num;
			ts.tv_sec = (time_t)(ns / 1000000000LL);
			ts.tv_nsec = (long)(ns % 1000000000LL);
			if (clock_settime(CLOCK_REALTIME, &ts) == -1) {
				error(r, "GenericError", strerror(errno));
				return true;
			}
		}
		/* Without 'time', qemu-ga reads the hardware clock; QNX's clock already follows it. */
		bput(r, "{\"return\": {}}");
	} else if (!strcmp(c, "guest-get-timezone")) {
		tzset();
		bput(r, "{\"return\": {\"zone\": ");
		bstr(r, tzname[0]);
		bput(r, ", \"offset\": %ld}}", -timezone);
	} else if (!strcmp(c, "guest-get-users")) {
		bput(r, "{\"return\": []}");
	} else if (!strcmp(c, "guest-get-vcpus")) {
		cmd_vcpus(r);
	} else if (!strcmp(c, "guest-get-fsinfo")) {
		cmd_fsinfo(r);
	} else if (!strcmp(c, "guest-network-get-interfaces")) {
		cmd_interfaces(r);
	} else if (!strcmp(c, "guest-exec")) {
		cmd_exec(args, r);
	} else if (!strcmp(c, "guest-exec-status")) {
		cmd_exec_status(args, r);
	} else if (!strcmp(c, "guest-shutdown")) {
		jv *m = jget(args, "mode");
		const char *mode = m && m->t == J_STR ? m->str : "powerdown";
		if (strcmp(mode, "reboot")) {
			/* QNX has no ACPI power-off here; refuse rather than pretend. */
			error(r, "GenericError", "QNX can only reboot this machine: use mode \"reboot\"");
			return true;
		}
		pending_reboot = 1;
		return false; /* qemu-ga sends no response to guest-shutdown */
	} else {
		char msg[160];
		snprintf(msg, sizeof msg, "The command %s has not been found", c);
		error(r, "CommandNotFound", msg);
	}
	return true;
}

int main(int argc, char **argv)
{
	const char *path = "/dev/virtio-ports/org.qemu.guest_agent.0";
	for (int c; (c = getopt(argc, argv, "p:v")) != -1;) {
		if (c == 'p') path = optarg;
		else if (c == 'v') verbose = 1;
	}
	int fd = open(path, O_RDWR);
	if (fd == -1) {
		fprintf(stderr, "qnx-ga: %s: %s\n", path, strerror(errno));
		return 1;
	}
	fprintf(stderr, "qnx-ga: listening on %s\n", path);
	char *in = NULL;
	size_t n = 0, cap = 0;
	for (;;) {
		char tmp[4096];
		ssize_t k = read(fd, tmp, sizeof tmp);
		if (k <= 0) {
			if (k < 0 && errno != EINTR) {
				perror("qnx-ga: read");
				return 1;
			}
			continue;
		}
		if (n + (size_t)k + 1 > cap)
			in = realloc(in, cap = n + (size_t)k + 4096);
		for (ssize_t i = 0; i < k; i++) {
			if ((unsigned char)tmp[i] == 0xFF) { /* a 0xFF byte resets the parser (sync-delimited) */
				n = 0;
				continue;
			}
			in[n++] = tmp[i];
		}
		in[n] = '\0';
		/* Parse every complete JSON object in the buffer. */
		for (;;) {
			jp = in;
			jskip();
			if (!*jp) { n = 0; break; }
			if (*jp != '{') { /* garbage: drop up to the next object */
				char *o = strchr(in, '{');
				n = o ? n - (size_t)(o - in) : 0;
				memmove(in, o ? o : in, n);
				in[n] = '\0';
				if (!o) break;
				continue;
			}
			const char *start = jp;
			jv *req = jvalue(0);
			if (!req) {
				if (strlen(start) > 65536) n = 0; /* not going to complete */
				break;                             /* wait for more data */
			}
			buf_t r = {0};
			bool delimited = false;
			if (dispatch(req, &r, &delimited)) {
				if (delimited) {
					unsigned char ff = 0xFF;
					write(fd, &ff, 1);
				}
				bput(&r, "\n");
				write(fd, r.s, r.n);
			}
			free(r.s);
			jfree(req);
			size_t used = (size_t)(jp - in);
			memmove(in, jp, n - used);
			n -= used;
			in[n] = '\0';
			if (pending_reboot) {
				fprintf(stderr, "qnx-ga: rebooting at the host's request\n");
				sync();
				sysmgr_reboot();
			}
		}
	}
}
