/*
 * vport-test: the QNX side of the tests in tests/test_virtio.py, run against a virtio port.
 *
 *   vport-test send   <port> <bytes> <seed>   write a deterministic stream, print MB/s
 *   vport-test recv   <port> <bytes> <seed>   read and verify it byte by byte, print MB/s
 *                                             (timed from the first byte received)
 *   vport-test echo   <port> <count>          echo <count> single bytes back (latency)
 *   vport-test poll   <port> <timeout-ms>     poll() for input: prints "timeout" or "input <n>"
 *   vport-test nonblock <port>                O_NONBLOCK read on an empty port: expects EAGAIN
 *   vport-test eintr  <port>                  blocked read interrupted by SIGALRM: expects EINTR
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint32_t rng;
static uint8_t next_byte(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return (uint8_t)rng;
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void on_alarm(int s) { (void)s; }

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: see the comment at the top of vport-test.c\n");
		return 2;
	}
	const char *mode = argv[1], *port = argv[2];
	int flags = !strcmp(mode, "nonblock") ? O_RDWR | O_NONBLOCK : O_RDWR;
	int fd = open(port, flags);
	if (fd == -1) {
		printf("open: %s\n", strerror(errno));
		return 1;
	}
	static uint8_t buf[65536];

	if (!strcmp(mode, "send") || !strcmp(mode, "recv")) {
		long total = atol(argv[3]);
		rng = (uint32_t)strtoul(argv[4], NULL, 0) | 1;
		long done = 0, bad = 0;
		double t0 = now();
		while (done < total) {
			size_t n = total - done < (long)sizeof buf ? (size_t)(total - done) : sizeof buf;
			if (mode[0] == 's') {
				for (size_t i = 0; i < n; i++)
					buf[i] = next_byte();
				for (size_t off = 0; off < n;) { /* finish partial writes */
					ssize_t w = write(fd, buf + off, n - off);
					if (w <= 0) { printf("write: %s\n", strerror(errno)); return 1; }
					off += (size_t)w;
				}
				done += (long)n;
			} else {
				ssize_t r = read(fd, buf, n);
				if (r <= 0) { printf("read: %s\n", strerror(errno)); return 1; }
				if (done == 0)
					t0 = now(); /* time the transfer from its first byte, not from our start */
				for (ssize_t i = 0; i < r; i++)
					bad += buf[i] != next_byte();
				done += r;
			}
		}
		double dt = now() - t0;
		printf("%s %ld bytes in %.3f s: %.2f MB/s, %ld mismatched\n", mode, done, dt, done / dt / 1e6, bad);
		return bad != 0;
	}
	if (!strcmp(mode, "echo")) {
		long count = atol(argv[3]);
		for (long i = 0; i < count; i++) {
			uint8_t c;
			if (read(fd, &c, 1) != 1 || write(fd, &c, 1) != 1) { printf("echo failed at %ld\n", i); return 1; }
		}
		printf("echoed %ld bytes\n", count);
		return 0;
	}
	if (!strcmp(mode, "poll")) {
		struct pollfd p = {.fd = fd, .events = POLLIN};
		int r = poll(&p, 1, atoi(argv[3]));
		if (r == 0)
			printf("timeout\n");
		else if (r > 0 && (p.revents & POLLIN))
			printf("input %zd\n", read(fd, buf, sizeof buf));
		else
			printf("poll: %d revents 0x%x %s\n", r, p.revents, strerror(errno));
		return 0;
	}
	if (!strcmp(mode, "nonblock")) {
		ssize_t r = read(fd, buf, sizeof buf);
		printf("%s\n", r == -1 && errno == EAGAIN ? "EAGAIN" : "unexpected");
		return 0;
	}
	if (!strcmp(mode, "eintr")) {
		struct sigaction sa = {0};
		sa.sa_handler = on_alarm;
		sigaction(SIGALRM, &sa, NULL);
		alarm(1);
		ssize_t r = read(fd, buf, sizeof buf);
		printf("%s\n", r == -1 && errno == EINTR ? "EINTR" : "unexpected");
		return 0;
	}
	fprintf(stderr, "unknown mode %s\n", mode);
	return 2;
}
