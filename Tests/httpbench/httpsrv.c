/*
 * httpsrv.c -- minimal HTTP/1.1 keep-alive server and req/s benchmark.
 *
 * One source, three builds:
 *   - XenevaOS   (XEClib, -DXE_HTTP_XENEVA)
 *   - Linux ARM64 guest (static)
 *   - Linux host (x86-64) load generator
 *
 * Modes:
 *   httpsrv [--port N]                    serve forever on 0.0.0.0:N
 *   httpsrv --self PORT SECONDS CONNS     server + client in one process,
 *                                         loopback only, prints req/s
 *   httpsrv --client HOST PORT SECONDS CONNS
 *                                         client only, prints req/s
 *
 * The benchmark client keeps CONNS TCP connections open, has PIPELINE
 * requests in flight on each, and counts complete fixed-size responses.
 * The server is a small poll() loop: it accepts connections, parses request
 * headers until CRLFCRLF, and queues a constant response.  No threads and no
 * heap allocation, so XenevaOS and Linux run the same userspace instructions.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#if defined(XE_HTTP_XENEVA)
/* XEClib's <sys/socket.h> uses both `struct sockaddr` and `sockaddr`
 * without declaring either; declare an incomplete type so C sees both. */
struct sockaddr;
typedef struct sockaddr sockaddr;
#endif
#include <sys/socket.h>
#include <arpa/inet.h>

#if defined(XE_HTTP_XENEVA)
#include <_xeneva.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/_keproc.h>
typedef iovec xe_iovec;
typedef msghdr xe_msghdr;
typedef sockaddr_in xe_sockaddr_in;
#define xe_close(fd) _KeCloseFile(fd)
#define XE_CONNECT_CAST(a) ((sockaddr_*)(a))
#define bench_print _KePrint
#define bench_flush() ((void)0)
static uint64_t now_us(void) {
	return _KeGetCurrentUS();
}
#else
#include <unistd.h>
#include <time.h>
typedef struct iovec xe_iovec;
typedef struct msghdr xe_msghdr;
typedef struct sockaddr_in xe_sockaddr_in;
#define xe_close(fd) close(fd)
#define XE_CONNECT_CAST(a) ((struct sockaddr*)(a))
#define bench_print printf
#define bench_flush() fflush(stdout)
static uint64_t now_us(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL +
		   (uint64_t)ts.tv_nsec / 1000ULL;
}
#endif

static void bench_sleep_ms(int ms) {
#if defined(XE_HTTP_XENEVA)
	_KeProcessSleep((uint64_t)ms);
#else
	usleep((useconds_t)ms * 1000);
#endif
}

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define DEFAULT_PORT 8080
#define MAX_CONNS	 8
#define PIPELINE	 32
#define IN_CAP		 8192
#define OUT_CAP		 16384
#define RESP_CAP	 (PIPELINE * RESP_LEN + 4096)

static const char http_response[] =
	"HTTP/1.1 200 OK\r\n"
	"Content-Length: 13\r\n"
	"Content-Type: text/plain\r\n"
	"Connection: keep-alive\r\n"
	"\r\n"
	"Hello, World!";
#define RESP_LEN ((int)(sizeof(http_response) - 1))

static const char http_request[] =
	"GET / HTTP/1.1\r\n"
	"Host: httpbench\r\n"
	"Connection: keep-alive\r\n"
	"\r\n";
#define REQ_LEN ((int)(sizeof(http_request) - 1))

typedef struct {
	int fd;
	int used;
	size_t in_len;
	size_t out_len;
	size_t out_off;
	char in[IN_CAP];
	char out[OUT_CAP];
} SrvConn;

typedef struct {
	int fd;
	int dead;
	size_t send_off;
	size_t resp_len;
	int outstanding;
	unsigned long done;
	char resp[RESP_CAP];
} CliConn;

/* --- fd helpers ------------------------------------------------------- */

static int fd_send_all(int fd, const char* buf, size_t len) {
	while (len) {
		xe_iovec iov;
		xe_msghdr msg;
		ssize_t n;

		iov.iov_base = (void*)buf;
		iov.iov_len = len;
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		n = sendmsg(fd, &msg, MSG_NOSIGNAL);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -1;
		}
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

static int fd_recv(int fd, char* buf, size_t len) {
	xe_iovec iov;
	xe_msghdr msg;
	ssize_t n;

	iov.iov_base = buf;
	iov.iov_len = len;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	do {
		n = recvmsg(fd, &msg, 0);
	} while (n < 0 && errno == EINTR);
	return (int)n;
}

static int create_listener(int port, uint32_t addr) {
	int fd;
	int one = 1;
	xe_sockaddr_in a;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = addr;
	if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 ||
		listen(fd, MAX_CONNS * 2) != 0) {
		xe_close(fd);
		return -1;
	}
	return fd;
}

static int connect_to(uint32_t addr, int port) {
	int fd;
	xe_sockaddr_in a;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((unsigned short)port);
	a.sin_addr.s_addr = addr;
	if (connect(fd, XE_CONNECT_CAST(&a), sizeof(a)) != 0) {
		xe_close(fd);
		return -1;
	}
	return fd;
}

/* --- server ----------------------------------------------------------- */

/* Returns the number of bytes through CRLFCRLF, or 0 for a partial header. */
static int header_complete(const char* b, size_t len) {
	size_t i;

	for (i = 0; i + 3 < len; i++) {
		if (b[i] == '\r' && b[i + 1] == '\n' &&
			b[i + 2] == '\r' && b[i + 3] == '\n')
			return (int)(i + 4);
	}
	return 0;
}

static void srv_close(SrvConn* c) {
	if (c->fd >= 0) {
		xe_close(c->fd);
		c->fd = -1;
	}
	c->used = 0;
}

/* Parse every complete request already buffered and queue responses. */
static void srv_drain(SrvConn* c) {
	while (c->in_len) {
		int used = header_complete(c->in, c->in_len);

		if (!used)
			break;
		if (c->out_len + (size_t)RESP_LEN > sizeof(c->out))
			break;
		memcpy(c->out + c->out_len, (void*)http_response,
			(size_t)RESP_LEN);
		c->out_len += (size_t)RESP_LEN;
		memmove(c->in, c->in + used, c->in_len - (size_t)used);
		c->in_len -= (size_t)used;
	}
}

static void srv_flush(SrvConn* c) {
	while (c->out_off < c->out_len) {
		int n = fd_send_all(c->fd, c->out + c->out_off,
			c->out_len - c->out_off);
		if (n != 0) {
			srv_close(c);
			return;
		}
		c->out_off = c->out_len;
	}
	c->out_len = 0;
	c->out_off = 0;
}

static void srv_readable(SrvConn* c) {
	size_t room = sizeof(c->in) - c->in_len;
	int n;

	if (room == 0) {
		srv_close(c);
		return;
	}
	n = fd_recv(c->fd, c->in + c->in_len, room);
	if (n <= 0) {
		srv_close(c);
		return;
	}
	c->in_len += (size_t)n;
	srv_drain(c);
	if (c->used)
		srv_flush(c);
}

static void srv_accept_one(int lfd, SrvConn* conns, int max) {
	int fd = accept(lfd, NULL, NULL);
	int i;

	if (fd < 0)
		return;
	for (i = 0; i < max; i++) {
		if (!conns[i].used) {
			memset(&conns[i], 0, sizeof(conns[i]));
			conns[i].fd = fd;
			conns[i].used = 1;
			return;
		}
	}
	/* All slots busy: drop the new connection instead of blocking accept. */
	xe_close(fd);
}

/* --- client ----------------------------------------------------------- */

static void cli_send_batch(CliConn* c, const char* batch, size_t total) {
	if (c->dead || c->outstanding != 0)
		return;
	while (c->send_off < total) {
		ssize_t n;

		{
			xe_iovec iov;
			xe_msghdr msg;

			iov.iov_base = (void*)(batch + c->send_off);
			iov.iov_len = total - c->send_off;
			memset(&msg, 0, sizeof(msg));
			msg.msg_iov = &iov;
			msg.msg_iovlen = 1;
			n = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
		}
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			c->dead = 1;
			return;
		}
		c->send_off += (size_t)n;
	}
	c->send_off = 0;
	c->outstanding = PIPELINE;
}

static void cli_readable(CliConn* c) {
	size_t room = sizeof(c->resp) - c->resp_len;
	int n;

	if (c->dead || room == 0) {
		c->dead = 1;
		return;
	}
	n = fd_recv(c->fd, c->resp + c->resp_len, room);
	if (n <= 0) {
		c->dead = 1;
		return;
	}
	c->resp_len += (size_t)n;
	while (c->resp_len >= (size_t)RESP_LEN) {
		if (memcmp(c->resp, http_response, (size_t)RESP_LEN) != 0) {
			c->dead = 1;
			return;
		}
		c->done++;
		if (c->outstanding > 0)
			c->outstanding--;
		memmove(c->resp, c->resp + RESP_LEN,
			c->resp_len - (size_t)RESP_LEN);
		c->resp_len -= (size_t)RESP_LEN;
	}
}

/* One pass over the client connections.  Returns 0 while all are healthy. */
static int cli_step(CliConn* cli, int ncli, const char* batch, size_t total,
	long timeout_ms) {
	struct pollfd pfds[MAX_CONNS];
	int map[MAX_CONNS];
	int n = 0;
	int i;
	int rc;

	for (i = 0; i < ncli; i++) {
		short events;

		if (cli[i].dead)
			continue;
		events = POLLIN;
		if (cli[i].outstanding == 0 || cli[i].send_off > 0)
			events |= POLLOUT;
		pfds[n].fd = cli[i].fd;
		pfds[n].events = events;
		pfds[n].revents = 0;
		map[n] = i;
		n++;
	}
	if (n == 0)
		return -1;
	rc = poll(pfds, (nfds_t)n, (int)timeout_ms);
	if (rc <= 0)
		return rc;
	for (i = 0; i < n; i++) {
		CliConn* c = &cli[map[i]];

		if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
			c->dead = 1;
			continue;
		}
		if (pfds[i].revents & POLLOUT)
			cli_send_batch(c, batch, total);
		if (!c->dead && (pfds[i].revents & POLLIN))
			cli_readable(c);
	}
	return 0;
}

/* --- self benchmark --------------------------------------------------- */

static int run_self(uint32_t addr, int port, int seconds, int conns) {
	static char batch[PIPELINE * REQ_LEN];
	static SrvConn srv[MAX_CONNS];
	static CliConn cli[MAX_CONNS];
	int lfd;
	int i;
	unsigned long requests = 0;
	uint64_t start;
	uint64_t deadline;
	uint64_t elapsed;

	if (conns < 1)
		conns = 1;
	if (conns > MAX_CONNS)
		conns = MAX_CONNS;

	for (i = 0; i < conns; i++)
		for (int r = 0; r < PIPELINE; r++)
			memcpy(batch + (size_t)r * REQ_LEN, (void*)http_request,
				REQ_LEN);

	lfd = create_listener(port, addr);
	if (lfd < 0) {
		bench_print("HTTPSRV self-bench failed: listen %d\n", port);
		bench_flush();
		return 1;
	}

	memset(srv, 0, sizeof(srv));
	for (i = 0; i < MAX_CONNS; i++) {
		srv[i].fd = -1;
		cli[i].fd = -1;
	}
	for (i = 0; i < conns; i++) {
		cli[i].fd = connect_to(addr, port);
		if (cli[i].fd < 0) {
			bench_print("HTTPSRV self-bench failed: connect %d\n", port);
			bench_flush();
			return 1;
		}
	}

	/* Let init's remaining boot services finish; the timed window starts
	 * after this, so the delay is not part of the measurement. */
	bench_sleep_ms(2000);

	start = now_us();
	deadline = start + (uint64_t)seconds * 1000000ULL;
	for (;;) {
		struct pollfd pfds[1 + MAX_CONNS * 2];
		short kind[1 + MAX_CONNS * 2];
		int idx[1 + MAX_CONNS * 2];
		int n = 0;
		int rc;
		uint64_t now = now_us();
		int timeout;

		if (now >= deadline)
			break;
		timeout = (int)((deadline - now) / 1000ULL);
		if (timeout > 50)
			timeout = 50;
		if (timeout < 0)
			timeout = 0;

		pfds[n].fd = lfd;
		pfds[n].events = POLLIN;
		pfds[n].revents = 0;
		kind[n] = 0;
		idx[n] = 0;
		n++;
		for (i = 0; i < MAX_CONNS; i++) {
			if (!srv[i].used)
				continue;
			pfds[n].fd = srv[i].fd;
			pfds[n].events = POLLIN;
			if (srv[i].out_len > srv[i].out_off)
				pfds[n].events |= POLLOUT;
			pfds[n].revents = 0;
			kind[n] = 1;
			idx[n] = i;
			n++;
		}
		for (i = 0; i < conns; i++) {
			short events;

			if (cli[i].dead)
				continue;
			events = POLLIN;
			if (cli[i].outstanding == 0 || cli[i].send_off > 0)
				events |= POLLOUT;
			pfds[n].fd = cli[i].fd;
			pfds[n].events = events;
			pfds[n].revents = 0;
			kind[n] = 2;
			idx[n] = i;
			n++;
		}

		rc = poll(pfds, (nfds_t)n, timeout);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (i = 0; i < n; i++) {
			short re = pfds[i].revents;

			if (!re)
				continue;
			if (kind[i] == 0) {
				if (re & POLLIN)
					srv_accept_one(lfd, srv, MAX_CONNS);
			} else if (kind[i] == 1) {
				SrvConn* c = &srv[idx[i]];

				if (re & (POLLERR | POLLHUP | POLLNVAL)) {
					srv_close(c);
					continue;
				}
				if (re & POLLIN)
					srv_readable(c);
				if (c->used && (re & POLLOUT))
					srv_flush(c);
			} else {
				CliConn* c = &cli[idx[i]];

				if (re & (POLLERR | POLLHUP | POLLNVAL)) {
					c->dead = 1;
					continue;
				}
				if (re & POLLOUT)
					cli_send_batch(c, batch,
						(size_t)PIPELINE * REQ_LEN);
				if (!c->dead && (re & POLLIN))
					cli_readable(c);
			}
		}
	}
	elapsed = now_us() - start;

	for (i = 0; i < conns; i++)
		requests += cli[i].done;

	if (elapsed == 0)
		elapsed = 1;
	{
		unsigned int reqps = (unsigned int)((uint64_t)requests * 1000000ULL /
											elapsed);

		bench_print("HTTPSRV self-bench port=%d conns=%d requests=%d "
					"elapsed_us=%d reqps=%d\n",
					port, conns, (int)requests, (int)elapsed,
					(int)reqps);
	}
	bench_print("HTTPSRV done\n");
	bench_flush();
	return 0;
}

/* --- client-only benchmark ------------------------------------------- */

static int run_client(uint32_t addr, int port, int seconds, int conns) {
	static char batch[PIPELINE * REQ_LEN];
	static CliConn cli[MAX_CONNS];
	int i;
	unsigned long requests = 0;
	uint64_t start;
	uint64_t deadline;
	uint64_t elapsed;

	if (conns < 1)
		conns = 1;
	if (conns > MAX_CONNS)
		conns = MAX_CONNS;
	for (i = 0; i < conns; i++)
		for (int r = 0; r < PIPELINE; r++)
			memcpy(batch + (size_t)r * REQ_LEN, (void*)http_request,
				REQ_LEN);
	memset(cli, 0, sizeof(cli));
	for (i = 0; i < MAX_CONNS; i++)
		cli[i].fd = -1;
	for (i = 0; i < conns; i++) {
		cli[i].fd = connect_to(addr, port);
		if (cli[i].fd < 0) {
			bench_print("HTTPSRV client-bench failed: connect %d\n", port);
			bench_flush();
			return 1;
		}
	}
	start = now_us();
	deadline = start + (uint64_t)seconds * 1000000ULL;
	for (;;) {
		uint64_t now = now_us();
		long timeout;
		int rc;

		if (now >= deadline)
			break;
		timeout = (long)((deadline - now) / 1000ULL);
		if (timeout > 50)
			timeout = 50;
		rc = cli_step(cli, conns, batch, (size_t)PIPELINE * REQ_LEN,
			timeout);
		if (rc < 0) {
			/* All connections died. */
			break;
		}
	}
	elapsed = now_us() - start;
	for (i = 0; i < conns; i++)
		requests += cli[i].done;
	if (elapsed == 0)
		elapsed = 1;
	bench_print("HTTPSRV client-bench port=%d seconds=%d conns=%d "
				"requests=%d reqps=%d\n",
				port, seconds, conns, (int)requests,
				(int)((uint64_t)requests * 1000000ULL / elapsed));
	bench_flush();
	return 0;
}

/* --- serve forever ---------------------------------------------------- */

static int run_serve(int port) {
	static SrvConn conns[MAX_CONNS];
	int lfd;
	int i;

	lfd = create_listener(port, htonl(INADDR_ANY));
	if (lfd < 0) {
		bench_print("HTTPSRV serve failed: listen %d\n", port);
		bench_flush();
		return 1;
	}
	memset(conns, 0, sizeof(conns));
	for (i = 0; i < MAX_CONNS; i++)
		conns[i].fd = -1;
	bench_print("HTTPSRV listening port=%d\n", port);
	bench_flush();

	for (;;) {
		struct pollfd pfds[1 + MAX_CONNS];
		short kind[1 + MAX_CONNS];
		int idx[1 + MAX_CONNS];
		int n = 0;
		int rc;

		pfds[n].fd = lfd;
		pfds[n].events = POLLIN;
		pfds[n].revents = 0;
		kind[n] = 0;
		idx[n] = 0;
		n++;
		for (i = 0; i < MAX_CONNS; i++) {
			if (!conns[i].used)
				continue;
			pfds[n].fd = conns[i].fd;
			pfds[n].events = POLLIN;
			if (conns[i].out_len > conns[i].out_off)
				pfds[n].events |= POLLOUT;
			pfds[n].revents = 0;
			kind[n] = 1;
			idx[n] = i;
			n++;
		}
		rc = poll(pfds, (nfds_t)n, 500);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (i = 0; i < n; i++) {
			short re = pfds[i].revents;

			if (!re)
				continue;
			if (kind[i] == 0) {
				if (re & POLLIN)
					srv_accept_one(lfd, conns, MAX_CONNS);
			} else {
				SrvConn* c = &conns[idx[i]];

				if (re & (POLLERR | POLLHUP | POLLNVAL)) {
					srv_close(c);
					continue;
				}
				if (re & POLLIN)
					srv_readable(c);
				if (c->used && (re & POLLOUT))
					srv_flush(c);
			}
		}
	}
	return 0;
}

/* --- main ------------------------------------------------------------- */

static int is_prog(const char* s) {
	if (!s || !s[0])
		return 1;
	if (s[0] == '/')
		return 1;
	if (strstr(s, ".exe"))
		return 1;
	if (strstr(s, "httpsrv"))
		return 1;
	return 0;
}

static int lookup4(const char* host, uint32_t* out) {
	uint32_t a;

	if (!host || !host[0])
		return -1;
	if (!strcmp(host, "localhost")) {
		*out = htonl(INADDR_LOOPBACK);
		return 0;
	}
	a = inet_addr(host);
	if (a == INADDR_NONE)
		return -1;
	*out = a;
	return 0;
}

int main(int argc, char** argv) {
	int mode = 0; /* 0 serve, 1 self, 2 client */
	int port = DEFAULT_PORT;
	int seconds = 5;
	int conns = 4;
	const char* host = "127.0.0.1";
	uint32_t addr = htonl(INADDR_LOOPBACK);
	int i;

	for (i = 0; i < argc; i++) {
		if (is_prog(argv[i]))
			continue;
		if (!strcmp(argv[i], "--port") && i + 1 < argc) {
			port = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--self") && i + 3 < argc) {
			mode = 1;
			port = atoi(argv[++i]);
			seconds = atoi(argv[++i]);
			conns = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--client") && i + 3 < argc) {
			mode = 2;
			host = argv[++i];
			port = atoi(argv[++i]);
			seconds = atoi(argv[++i]);
			conns = atoi(argv[++i]);
		} else if (!strncmp(argv[i], "--seconds=", 10)) {
			seconds = atoi(argv[i] + 10);
		} else if (!strncmp(argv[i], "--conns=", 8)) {
			conns = atoi(argv[i] + 8);
		} else if (argv[i][0] != '-' && (i != 0 || argv[i][0] >= '0')) {
			port = atoi(argv[i]);
		}
	}

	if (mode == 1) {
		addr = htonl(INADDR_LOOPBACK);
		return run_self(addr, port, seconds, conns);
	}
	if (mode == 2) {
		if (lookup4(host, &addr) != 0) {
			bench_print("HTTPSRV client-bench failed: bad host %s\n", host);
			bench_flush();
			return 1;
		}
		return run_client(addr, port, seconds, conns);
	}
	return run_serve(port);
}
