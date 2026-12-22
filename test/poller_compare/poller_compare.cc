/*
  Poller behavior comparison test.

  The same source is built against the Unix poller (src/kernel) and the
  Windows poller (src/kernel_win). Each run prints a normalized report on
  stdout that only contains results that are expected to be identical on
  both platforms; timing details go to stderr. run_compare.sh builds both
  versions, runs them and diffs the two reports.

  SSL is not covered.
*/

#ifdef _WIN32
# include "win_compat.h"
# include "win_wsa.h"
#else
# include <sys/types.h>
# include <sys/socket.h>
# include <sys/uio.h>
# include <netinet/in.h>
# include <netinet/tcp.h>
# include <arpa/inet.h>
# include <unistd.h>
# include <fcntl.h>
# include <pthread.h>
# include <signal.h>
# include <time.h>
#endif
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <map>
#include <string>
#include <vector>
#include "poller.h"
#include "mpoller.h"

#define MAX_OPEN_FILES		(1 << 20)

/* ---------------- platform layer ---------------- */

#ifdef _WIN32
# define SOCK(fd)			sock_from_fd(fd)
# define SHUT_WR			SD_SEND

static double g_qpc_us;

static long long now_us(void)
{
	LARGE_INTEGER c;

	QueryPerformanceCounter(&c);
	return (long long)((double)c.QuadPart * g_qpc_us);
}

static void sleep_ms(int ms)
{
	Sleep((DWORD)ms);
}

static unsigned long long thread_id(void)
{
	return GetCurrentThreadId();
}

static void close_fd(int fd)
{
	if (fd >= 0)
		closesocket(sock_from_fd(fd));
}

static int new_socket(int type)
{
	SOCKET s = WSASocketW(AF_INET, type,
						  type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP,
						  NULL, 0, WSA_FLAG_OVERLAPPED);

	return s == INVALID_SOCKET ? -1 : fd_from_sock(s);
}

static void set_nonblock(int fd)
{
	(void)fd;
}

struct Mutex
{
	SRWLOCK l;
	Mutex() { InitializeSRWLock(&l); }
	void lock() { AcquireSRWLockExclusive(&l); }
	void unlock() { ReleaseSRWLockExclusive(&l); }
};

struct Thread
{
	HANDLE h;
	void (*fn)(void *);
	void *arg;
};

static DWORD WINAPI __thread_entry(LPVOID p)
{
	Thread *t = (Thread *)p;

	t->fn(t->arg);
	return 0;
}

static void thread_start(Thread *t, void (*fn)(void *), void *arg)
{
	t->fn = fn;
	t->arg = arg;
	t->h = CreateThread(NULL, 0, __thread_entry, t, 0, NULL);
}

static void thread_join(Thread *t)
{
	WaitForSingleObject(t->h, INFINITE);
	CloseHandle(t->h);
}
#else
# define SOCK(fd)			(fd)

static long long now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void sleep_ms(int ms)
{
	usleep((useconds_t)ms * 1000);
}

static unsigned long long thread_id(void)
{
	return (unsigned long long)(uintptr_t)pthread_self();
}

static void close_fd(int fd)
{
	if (fd >= 0)
		close(fd);
}

static int new_socket(int type)
{
	return socket(AF_INET, type, 0);
}

static void set_nonblock(int fd)
{
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

struct Mutex
{
	pthread_mutex_t m;
	Mutex() { pthread_mutex_init(&m, NULL); }
	void lock() { pthread_mutex_lock(&m); }
	void unlock() { pthread_mutex_unlock(&m); }
};

struct Thread
{
	pthread_t t;
	void (*fn)(void *);
	void *arg;
};

static void *__thread_entry(void *p)
{
	Thread *t = (Thread *)p;

	t->fn(t->arg);
	return NULL;
}

static void thread_start(Thread *t, void (*fn)(void *), void *arg)
{
	t->fn = fn;
	t->arg = arg;
	pthread_create(&t->t, NULL, __thread_entry, t);
}

static void thread_join(Thread *t)
{
	pthread_join(t->t, NULL);
}
#endif

static void loopback_addr(struct sockaddr_in *a, unsigned short port)
{
	memset(a, 0, sizeof (*a));
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a->sin_port = htons(port);
}

static void set_nodelay(int fd)
{
	int on = 1;

	setsockopt(SOCK(fd), IPPROTO_TCP, TCP_NODELAY, (const char *)&on,
			   sizeof (on));
}

static int bound_socket(int type, unsigned short *port)
{
	struct sockaddr_in a;
	socklen_t len = sizeof (a);
	int fd = new_socket(type);

	if (fd < 0)
		return -1;

	loopback_addr(&a, 0);
	if (bind(SOCK(fd), (struct sockaddr *)&a, sizeof (a)) < 0 ||
		getsockname(SOCK(fd), (struct sockaddr *)&a, &len) < 0)
	{
		close_fd(fd);
		return -1;
	}

	*port = ntohs(a.sin_port);
	return fd;
}

static int udp_socket(unsigned short *port)
{
	int fd = bound_socket(SOCK_DGRAM, port);
	int size = 1 << 20;

	if (fd >= 0)
	{
		setsockopt(SOCK(fd), SOL_SOCKET, SO_RCVBUF, (const char *)&size,
				   sizeof (size));
		set_nonblock(fd);
	}

	return fd;
}

static int tcp_listener(unsigned short *port)
{
	int fd = bound_socket(SOCK_STREAM, port);

	if (fd >= 0 && listen(SOCK(fd), 512) < 0)
	{
		close_fd(fd);
		return -1;
	}

	return fd;
}

static int tcp_connect(unsigned short port)
{
	struct sockaddr_in a;
	int fd = new_socket(SOCK_STREAM);

	if (fd < 0)
		return -1;

	loopback_addr(&a, port);
	if (connect(SOCK(fd), (struct sockaddr *)&a, sizeof (a)) < 0)
	{
		close_fd(fd);
		return -1;
	}

	set_nodelay(fd);
	return fd;
}

static int tcp_accept(int lfd)
{
#ifdef _WIN32
	SOCKET s = accept(SOCK(lfd), NULL, NULL);

	return s == INVALID_SOCKET ? -1 : fd_from_sock(s);
#else
	int fd;

	do
		fd = accept(lfd, NULL, NULL);
	while (fd < 0 && errno == EINTR);

	return fd;
#endif
}

static int g_listen_fd = -1;
static unsigned short g_listen_port;
static Mutex g_pair_mutex;

/* *a: poller side (non-blocking on Unix), *b: blocking peer side. */
static int tcp_pair(int *a, int *b)
{
	g_pair_mutex.lock();
	*b = tcp_connect(g_listen_port);
	*a = *b >= 0 ? tcp_accept(g_listen_fd) : -1;
	g_pair_mutex.unlock();
	if (*a < 0)
	{
		close_fd(*b);
		return -1;
	}

	set_nodelay(*a);
	set_nonblock(*a);
	return 0;
}

static int send_all(int fd, const void *buf, size_t len)
{
	const char *p = (const char *)buf;
	long n;

	while (len > 0)
	{
#ifdef _WIN32
		n = send(SOCK(fd), p, (int)(len > 65536 ? 65536 : len), 0);
#else
		n = send(fd, p, len, MSG_NOSIGNAL);
#endif
		if (n <= 0)
			return -1;

		p += n;
		len -= (size_t)n;
	}

	return 0;
}

static long recv_some(int fd, void *buf, size_t len)
{
	return recv(SOCK(fd), (char *)buf, (int)len, 0);
}

static void abort_fd(int fd)
{
	struct linger lg;

	lg.l_onoff = 1;
	lg.l_linger = 0;
	setsockopt(SOCK(fd), SOL_SOCKET, SO_LINGER, (const char *)&lg,
			   sizeof (lg));
	close_fd(fd);
}

/* ---------------- report helpers ---------------- */

static void report(const char *key, const char *fmt, ...)
{
	va_list ap;

	printf("%s: ", key);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
}

static void detail(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	fflush(stderr);
}

static std::string errname(int e)
{
	static const struct { int e; const char *name; } names[] = {
		{ EBADF, "EBADF" }, { EMFILE, "EMFILE" }, { EINVAL, "EINVAL" },
		{ ENOENT, "ENOENT" }, { EEXIST, "EEXIST" },
		{ ETIMEDOUT, "ETIMEDOUT" }, { ECONNRESET, "ECONNRESET" },
		{ ECONNREFUSED, "ECONNREFUSED" }, { ECONNABORTED, "ECONNABORTED" },
		{ EPIPE, "EPIPE" }, { ENOSPC, "ENOSPC" }, { EBADMSG, "EBADMSG" },
		{ ENOMEM, "ENOMEM" }, { EIO, "EIO" }, { ECANCELED, "ECANCELED" },
		{ EAGAIN, "EAGAIN" }, { EINPROGRESS, "EINPROGRESS" },
		{ ENOTCONN, "ENOTCONN" }, { ENOTSOCK, "ENOTSOCK" },
		{ EMSGSIZE, "EMSGSIZE" }, { EADDRINUSE, "EADDRINUSE" },
		{ ENETUNREACH, "ENETUNREACH" }, { EHOSTUNREACH, "EHOSTUNREACH" },
	};
	char buf[32];
	size_t i;

	if (e == 0)
		return "0";

	for (i = 0; i < sizeof (names) / sizeof (names[0]); i++)
	{
		if (names[i].e == e)
			return names[i].name;
	}

	snprintf(buf, sizeof (buf), "errno%d", e);
	return buf;
}

static const char *statename(int state)
{
	switch (state)
	{
	case PR_ST_SUCCESS:		return "SUCCESS";
	case PR_ST_FINISHED:	return "FINISHED";
	case PR_ST_ERROR:		return "ERROR";
	case PR_ST_DELETED:		return "DELETED";
	case PR_ST_MODIFIED:	return "MODIFIED";
	case PR_ST_STOPPED:		return "STOPPED";
	default:				return "?";
	}
}

/* "ok" or the errno name of a failed call */
static std::string rs(int ret, int err)
{
	if (ret >= 0)
		return "ok";

	return "-1/" + errname(err);
}

static const char *yn(bool b)
{
	return b ? "yes" : "no";
}

/* ---------------- poller contexts ---------------- */

struct Ctx;

struct Msg
{
	poller_message_t pm;
	Ctx *ctx;
	unsigned char hdr[8];
	size_t hdr_got;
	uint32_t len;
	uint32_t seq;
	size_t body_got;
	int ok;
};

struct Ctx
{
	int fd;
	int conn;
	poller_t *poller;
	mpoller_t *mpoller;
	std::atomic<int> terminal;
	std::atomic<int> success;
	std::atomic<int> bad;
	std::atomic<int> partial_calls;
	std::atomic<long long> partial_bytes;
	int next_seq;
	volatile int state;
	volatile int error;
	volatile int had_partial_msg;
	volatile long long t_done;
	long long t_start;
	int fail_append;
	int fail_create;
	int fail_partial;
	int fail_accept;
	int del_on_success;
	int mod_on_success;
	struct poller_data mod_data;
	volatile int cb_ret;
	volatile int cb_err;
	void *timer;
	int timer_index;
	volatile int del_ret;
	volatile int del_tried;
	void *keep;
	struct sockaddr_in addr;
	int delay_ms;
	volatile unsigned long long tid;

	Ctx() : terminal(0), success(0), bad(0), partial_calls(0),
			partial_bytes(0)
	{
		fd = -1;
		conn = 0;
		poller = NULL;
		mpoller = NULL;
		next_seq = 0;
		state = -1;
		error = 0;
		had_partial_msg = 0;
		t_done = 0;
		t_start = 0;
		fail_append = 0;
		fail_create = 0;
		fail_partial = 0;
		fail_accept = 0;
		del_on_success = 0;
		mod_on_success = 0;
		memset(&mod_data, 0, sizeof (mod_data));
		cb_ret = 0;
		cb_err = 0;
		timer = NULL;
		timer_index = 0;
		del_ret = 0;
		del_tried = 0;
		keep = NULL;
		memset(&addr, 0, sizeof (addr));
		delay_ms = 0;
		tid = 0;
	}

	~Ctx() { free(keep); }
};

static std::atomic<int> g_double_terminal(0);
static std::atomic<int> g_success_after_terminal(0);

static std::string term(const Ctx *c)
{
	std::string s;

	if (c->terminal.load() == 0)
		return "none";

	s = statename(c->state);
	if (c->error != 0)
		s += "/" + errname(c->error);

	return s;
}

static std::string summary(const std::vector<Ctx *>& v)
{
	std::map<std::string, int> m;
	std::map<std::string, int>::iterator it;
	std::string s;
	char buf[32];
	size_t i;

	for (i = 0; i < v.size(); i++)
		m[term(v[i])]++;

	for (it = m.begin(); it != m.end(); ++it)
	{
		if (!s.empty())
			s += ", ";

		snprintf(buf, sizeof (buf), " x%d", it->second);
		s += it->first + buf;
	}

	return s;
}

static bool wait_terminal(const Ctx *c, int ms)
{
	long long end = now_us() + ms * 1000LL;

	while (c->terminal.load() == 0)
	{
		if (now_us() > end)
			return false;

		sleep_ms(1);
	}

	return true;
}

static bool wait_all(const std::vector<Ctx *>& v, int ms)
{
	long long end = now_us() + ms * 1000LL;
	size_t i;

	for (i = 0; i < v.size(); i++)
	{
		while (v[i]->terminal.load() == 0)
		{
			if (now_us() > end)
				return false;

			sleep_ms(1);
		}
	}

	return true;
}

static bool wait_success(const Ctx *c, int n, int ms)
{
	long long end = now_us() + ms * 1000LL;

	while (c->success.load() < n)
	{
		if (now_us() > end)
			return false;

		sleep_ms(1);
	}

	return true;
}

static void free_all(std::vector<Ctx *>& v)
{
	size_t i;

	for (i = 0; i < v.size(); i++)
		delete v[i];

	v.clear();
}

/* ---------------- message framing ---------------- */

static inline unsigned char pattern(int conn, uint32_t seq, size_t k)
{
	return (unsigned char)(conn * 131 + seq * 7 + k * 13 + (k >> 8));
}

static void wr32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static uint32_t rd32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		   ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static size_t build_msg(std::vector<unsigned char>& buf, int conn,
						uint32_t seq, uint32_t len)
{
	size_t k;

	buf.resize(8 + len);
	wr32(&buf[0], len);
	wr32(&buf[4], seq);
	for (k = 0; k < len; k++)
		buf[8 + k] = pattern(conn, seq, k);

	return buf.size();
}

static int send_msg(int fd, int conn, uint32_t seq, uint32_t len)
{
	std::vector<unsigned char> buf;

	build_msg(buf, conn, seq, len);
	return send_all(fd, &buf[0], buf.size());
}

static int msg_append(const void *buf, size_t *size, poller_message_t *pm)
{
	Msg *m = (Msg *)pm;
	const unsigned char *p = (const unsigned char *)buf;
	size_t n = *size;
	size_t i = 0;

	if (m->ctx->fail_append)
	{
		errno = ENOSPC;
		return -1;
	}

	while (i < n && m->hdr_got < 8)
	{
		m->hdr[m->hdr_got++] = p[i++];
		if (m->hdr_got == 8)
		{
			m->len = rd32(m->hdr);
			m->seq = rd32(m->hdr + 4);
			if (m->len > (1 << 20))
			{
				errno = EBADMSG;
				return -1;
			}
		}
	}

	if (m->hdr_got < 8)
		return 0;

	while (i < n && m->body_got < m->len)
	{
		if (p[i] != pattern(m->ctx->conn, m->seq, m->body_got))
			m->ok = 0;

		i++;
		m->body_got++;
	}

	if (m->body_got < m->len)
		return 0;

	*size = i;
	return 1;
}

static poller_message_t *create_msg(void *context)
{
	Ctx *c = (Ctx *)context;
	Msg *m;

	if (c->fail_create)
	{
		errno = ENOSPC;
		return NULL;
	}

	m = (Msg *)calloc(1, sizeof (Msg));
	if (!m)
		return NULL;

	m->pm.append = msg_append;
	m->ctx = c;
	m->ok = 1;
	return &m->pm;
}

static int on_partial(size_t n, void *context)
{
	Ctx *c = (Ctx *)context;

	c->partial_calls++;
	c->partial_bytes += (long long)n;
	if (c->fail_partial)
	{
		errno = ENOSPC;
		return -1;
	}

	return 0;
}

static void *on_accept(const struct sockaddr *addr, socklen_t addrlen,
					   int fd, void *context)
{
	Ctx *c = (Ctx *)context;

	(void)addr;
	(void)addrlen;
	close_fd(fd);
	if (c->fail_accept)
	{
		errno = ENOSPC;
		return NULL;
	}

	return c;
}

static size_t dgram_len(uint32_t seq)
{
	return 1 + (seq * 53) % 1400;
}

static void *on_recvfrom(const struct sockaddr *addr, socklen_t addrlen,
						 const void *buf, size_t n, void *context)
{
	const unsigned char *p = (const unsigned char *)buf;
	Ctx *c = (Ctx *)context;
	uint32_t seq;
	size_t k;

	(void)addr;
	(void)addrlen;
	if (c->fail_accept)
	{
		errno = ENOSPC;
		return NULL;
	}

	if (n < 4)
	{
		c->bad++;
		return c;
	}

	seq = rd32(p);
	if (seq != (uint32_t)c->next_seq || n - 4 != dgram_len(seq))
		c->bad++;
	else
	{
		for (k = 0; k < n - 4; k++)
		{
			if (p[4 + k] != pattern(c->conn, seq, k))
			{
				c->bad++;
				break;
			}
		}
	}

	c->next_seq = (int)seq + 1;
	return c;
}

static int do_del(Ctx *c)
{
	return c->mpoller ? mpoller_del(c->fd, c->mpoller) :
						poller_del(c->fd, c->poller);
}

static int do_mod(Ctx *c, const struct poller_data *d, int timeout)
{
	return c->mpoller ? mpoller_mod(d, timeout, c->mpoller) :
						poller_mod(d, timeout, c->poller);
}

static void on_result(struct poller_result *res, void *context)
{
	Ctx *c = (Ctx *)res->data.context;
	Msg *m;

	(void)context;
	if (res->state == PR_ST_SUCCESS)
	{
		if (c->terminal.load() != 0)
			g_success_after_terminal++;

		c->tid = thread_id();

		if (res->data.operation == PD_OP_READ)
		{
			m = (Msg *)res->data.message;
			if (!m->ok || m->seq != (uint32_t)c->next_seq)
				c->bad++;

			c->next_seq = (int)m->seq + 1;
			free(m);
		}

		if (++c->success == 1)
		{
			if (c->del_on_success)
			{
				c->cb_ret = do_del(c);
				c->cb_err = errno;
			}
			else if (c->mod_on_success)
			{
				c->cb_ret = do_mod(c, &c->mod_data, -1);
				c->cb_err = errno;
			}
		}

		free(res);
		return;
	}

	c->state = res->state;
	c->error = res->error;
	c->t_done = now_us();
	if (res->data.operation == PD_OP_READ && res->data.message)
	{
		c->had_partial_msg = 1;
		free(res->data.message);
	}

	/* keep timer nodes: poller_del_timer() may still look at them */
	if (res->data.operation == PD_OP_TIMER && !c->keep)
		c->keep = res;
	else
		free(res);

	if (c->terminal.fetch_add(1) != 0)
		g_double_terminal++;
}

/* ---------------- poller helpers ---------------- */

static struct poller_params make_params(void)
{
	struct poller_params p;

	memset(&p, 0, sizeof (p));
	p.max_open_files = MAX_OPEN_FILES;
	p.callback = on_result;
	p.context = NULL;
	return p;
}

static poller_t *new_poller(void)
{
	struct poller_params params = make_params();
	poller_t *p = poller_create(&params);

	if (p && poller_start(p) < 0)
	{
		poller_destroy(p);
		return NULL;
	}

	return p;
}

static void free_poller(poller_t *p)
{
	poller_stop(p);
	poller_destroy(p);
}

static struct poller_data read_data(Ctx *c)
{
	struct poller_data d;

	memset(&d, 0, sizeof (d));
	d.operation = PD_OP_READ;
	d.fd = c->fd;
	d.create_message = create_msg;
	d.context = c;
	d.message = NULL;
	return d;
}

static struct poller_data write_data(Ctx *c, struct iovec *iov, int cnt)
{
	struct poller_data d;

	memset(&d, 0, sizeof (d));
	d.operation = PD_OP_WRITE;
	d.fd = c->fd;
	d.partial_written = on_partial;
	d.context = c;
	d.write_iov = iov;
	d.iovcnt = (unsigned short)cnt;
	return d;
}

static struct poller_data listen_data(Ctx *c)
{
	struct poller_data d;

	memset(&d, 0, sizeof (d));
	d.operation = PD_OP_LISTEN;
	d.fd = c->fd;
	d.accept = on_accept;
	d.context = c;
	d.result = NULL;
	return d;
}

static struct poller_data recvfrom_data(Ctx *c)
{
	struct poller_data d;

	memset(&d, 0, sizeof (d));
	d.operation = PD_OP_RECVFROM;
	d.fd = c->fd;
	d.recvfrom = on_recvfrom;
	d.context = c;
	d.result = NULL;
	return d;
}

static int add_timer_ms(Ctx *c, poller_t *p, long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	c->t_start = now_us();
	return poller_add_timer(&ts, c, &c->timer, p);
}

/*
  Unix: the caller starts a non-blocking connect() and the poller waits for
  it. Windows: the poller issues ConnectEx with data.addr. An immediate
  result on Unix is recorded as if the poller had reported it.
*/
static int start_connect(Ctx *c, unsigned short port, int timeout)
{
	struct poller_data d;

	c->fd = new_socket(SOCK_STREAM);
	if (c->fd < 0)
		return -1;

	loopback_addr(&c->addr, port);
	memset(&d, 0, sizeof (d));
	d.operation = PD_OP_CONNECT;
	d.fd = c->fd;
	d.context = c;
	c->t_start = now_us();
#ifdef _WIN32
	d.addr = (const struct sockaddr *)&c->addr;
	d.addrlen = sizeof (c->addr);
#else
	set_nonblock(c->fd);
	if (connect(c->fd, (struct sockaddr *)&c->addr, sizeof (c->addr)) == 0 ||
		errno != EINPROGRESS)
	{
		c->error = errno == EINPROGRESS ? 0 : errno;
		c->state = c->error ? PR_ST_ERROR : PR_ST_FINISHED;
		c->t_done = now_us();
		c->terminal = 1;
		detail("  connect completed immediately: %s", term(c).c_str());
		return 0;
	}
#endif
	return poller_add(&d, timeout, c->poller);
}

/* ---------------- scenarios ---------------- */

static void scenario_api(void)
{
	poller_t *p = new_poller();
	struct poller_data d;
	struct timespec ts;
	Ctx c1, c2, t1, t2, t3;
	int a, b;
	int ret;

	if (!p || tcp_pair(&a, &b) < 0)
	{
		report("api.setup", "failed");
		return;
	}

	c1.fd = a;
	c1.poller = p;
	c2.fd = a;
	c2.poller = p;

	d = read_data(&c1);
	d.fd = -1;
	ret = poller_add(&d, -1, p);
	report("api.add_negative_fd", "%s", rs(ret, errno).c_str());

	d.fd = MAX_OPEN_FILES + 4;
	ret = poller_add(&d, -1, p);
	report("api.add_fd_too_large", "%s", rs(ret, errno).c_str());

	d = read_data(&c1);
	d.operation = 99;
	ret = poller_add(&d, -1, p);
	report("api.add_bad_operation", "%s", rs(ret, errno).c_str());

	ret = poller_del(a, p);
	report("api.del_unknown_fd", "%s", rs(ret, errno).c_str());

	ret = poller_del(-1, p);
	report("api.del_negative_fd", "%s", rs(ret, errno).c_str());

	d = read_data(&c1);
	ret = poller_mod(&d, -1, p);
	report("api.mod_unknown_fd", "%s", rs(ret, errno).c_str());

	ret = poller_set_timeout(a, 100, p);
	report("api.set_timeout_unknown_fd", "%s", rs(ret, errno).c_str());

	ts.tv_sec = 0;
	ts.tv_nsec = 1000000000L;
	ret = poller_add_timer(&ts, &t1, &t1.timer, p);
	report("api.add_timer_nsec_too_large", "%s", rs(ret, errno).c_str());

	ts.tv_nsec = -1;
	ret = poller_add_timer(&ts, &t1, &t1.timer, p);
	report("api.add_timer_nsec_negative", "%s", rs(ret, errno).c_str());

	d = read_data(&c1);
	ret = poller_add(&d, -1, p);
	report("api.add_read", "%s", rs(ret, errno).c_str());

	ret = poller_add(&d, -1, p);
	report("api.add_duplicate", "%s", rs(ret, errno).c_str());

	d = read_data(&c2);
	ret = poller_mod(&d, -1, p);
	report("api.mod_read_to_read", "%s", rs(ret, errno).c_str());
	wait_terminal(&c1, 2000);
	report("api.mod_old_node_result", "%s", term(&c1).c_str());

	ret = poller_set_timeout(a, -1, p);
	report("api.set_timeout_infinite", "%s", rs(ret, errno).c_str());

	ret = poller_set_timeout(a, 10000, p);
	report("api.set_timeout_10s", "%s", rs(ret, errno).c_str());

	ret = poller_del(a, p);
	report("api.del", "%s", rs(ret, errno).c_str());
	wait_terminal(&c2, 2000);
	report("api.del_result", "%s", term(&c2).c_str());

	ret = poller_del(a, p);
	report("api.del_again", "%s", rs(ret, errno).c_str());

	sleep_ms(100);
	report("api.terminal_callbacks", "%d %d", c1.terminal.load(),
		   c2.terminal.load());

	ret = add_timer_ms(&t1, p, 10000);
	report("api.add_timer", "%s", rs(ret, errno).c_str());
	ret = poller_del_timer(t1.timer, p);
	report("api.del_timer", "%s", rs(ret, errno).c_str());
	report("api.del_timer_callback_before_return", "%s",
		   yn(t1.terminal.load() == 1));
	report("api.del_timer_result", "%s", term(&t1).c_str());
	ret = poller_del_timer(t1.timer, p);
	report("api.del_timer_again", "%s", rs(ret, errno).c_str());

	ret = add_timer_ms(&t2, p, 0);
	wait_terminal(&t2, 2000);
	report("api.zero_timer_result", "%s", term(&t2).c_str());
	ret = poller_del_timer(t2.timer, p);
	report("api.del_timer_after_fire", "%s", rs(ret, errno).c_str());

	ts.tv_sec = -1;
	ts.tv_nsec = 0;
	ret = poller_add_timer(&ts, &t3, &t3.timer, p);
	report("api.add_timer_infinite", "%s", rs(ret, errno).c_str());
	sleep_ms(200);
	report("api.infinite_timer_fired", "%s", yn(t3.terminal.load() != 0));
	ret = poller_del_timer(t3.timer, p);
	report("api.del_infinite_timer", "%s %s", rs(ret, errno).c_str(),
		   term(&t3).c_str());

	free_poller(p);
	close_fd(a);
	close_fd(b);
}

static void scenario_lifecycle(void)
{
	struct poller_params params = make_params();
	poller_t *p = poller_create(&params);
	struct poller_data d;
	Ctx c1, c3, c4, t1, t3;
	int a, b, a2, b2;
	int ret, ret_timer;

	if (!p || tcp_pair(&a, &b) < 0 || tcp_pair(&a2, &b2) < 0)
	{
		report("lifecycle.setup", "failed");
		return;
	}

	c1.fd = a;
	c1.poller = p;
	d = read_data(&c1);
	ret = poller_add(&d, -1, p);
	report("lifecycle.add_before_start", "%s", rs(ret, errno).c_str());

	ret_timer = add_timer_ms(&t1, p, 50);
	report("lifecycle.add_timer_before_start", "%s",
		   rs(ret_timer, errno).c_str());

	report("lifecycle.start", "%s", rs(poller_start(p), errno).c_str());

	if (ret == 0)
	{
		send_msg(b, 0, 0, 100);
		wait_success(&c1, 1, 2000);
		report("lifecycle.read_added_before_start_works", "%s",
			   yn(c1.success.load() == 1));
	}

	if (ret_timer == 0)
	{
		wait_terminal(&t1, 2000);
		report("lifecycle.timer_added_before_start", "%s", term(&t1).c_str());
	}

	poller_stop(p);
	report("lifecycle.stop_result_of_pending_read", "%s", term(&c1).c_str());

	c3.fd = a2;
	c3.poller = p;
	d = read_data(&c3);
	ret = poller_add(&d, -1, p);
	report("lifecycle.add_after_stop", "%s", rs(ret, errno).c_str());
	if (ret == 0)
	{
		ret = poller_del(a2, p);
		report("lifecycle.del_after_stop", "%s %s", rs(ret, errno).c_str(),
			   term(&c3).c_str());
	}

	ret = add_timer_ms(&t3, p, 10000);
	report("lifecycle.add_timer_after_stop", "%s", rs(ret, errno).c_str());
	if (ret == 0)
	{
		ret = poller_del_timer(t3.timer, p);
		report("lifecycle.del_timer_after_stop", "%s %s",
			   rs(ret, errno).c_str(), term(&t3).c_str());
	}

	ret = poller_start(p);
	report("lifecycle.restart", "%s", rs(ret, errno).c_str());
	if (ret == 0)
	{
		c4.fd = a2;
		c4.poller = p;
		d = read_data(&c4);
		ret = poller_add(&d, -1, p);
		report("lifecycle.add_after_restart", "%s", rs(ret, errno).c_str());
		send_msg(b2, 0, 0, 100);
		wait_success(&c4, 1, 2000);
		report("lifecycle.read_after_restart_works", "%s",
			   yn(c4.success.load() == 1));
		poller_stop(p);
		report("lifecycle.stop_after_restart", "%s", term(&c4).c_str());
	}

	poller_destroy(p);
	close_fd(a);
	close_fd(b);
	close_fd(a2);
	close_fd(b2);
}

static void scenario_timers(void)
{
	poller_t *p = new_poller();
	std::vector<Ctx *> v;
	const int N = 300;
	int add_failed = 0;
	int finished = 0;
	int early = 0;
	int late = 0;
	int inversions = 0;
	long long max_early = 0;
	long long max_late = 0;
	long long dl_i, dl_j, el;
	Ctx z, l, *c;
	int i, j;

	if (!p)
	{
		report("timers.setup", "failed");
		return;
	}

	for (i = 0; i < N; i++)
	{
		c = new Ctx;
		c->delay_ms = (i * 37) % 300;
		v.push_back(c);
		if (add_timer_ms(c, p, c->delay_ms) < 0)
			add_failed++;
	}

	wait_all(v, 10000);
	for (i = 0; i < N; i++)
	{
		c = v[i];
		if (c->terminal.load() == 0)
			continue;

		if (c->state == PR_ST_FINISHED && c->error == 0)
			finished++;

		el = c->t_done - c->t_start - c->delay_ms * 1000LL;
		if (el < -2000)
			early++;
		if (el > 100000)
			late++;
		if (-el > max_early)
			max_early = -el;
		if (el > max_late)
			max_late = el;
	}

	for (i = 0; i < N; i++)
	{
		dl_i = v[i]->t_start + v[i]->delay_ms * 1000LL;
		for (j = 0; j < N; j++)
		{
			dl_j = v[j]->t_start + v[j]->delay_ms * 1000LL;
			if (dl_i + 2000 < dl_j && v[j]->t_done < v[i]->t_done)
				inversions++;
		}
	}

	report("timers.count", "%d", N);
	report("timers.add_failed", "%d", add_failed);
	report("timers.finished", "%d", finished);
	report("timers.early_gt_2ms", "%d", early);
	report("timers.late_gt_100ms", "%d", late);
	report("timers.order_inversions", "%d", inversions);
	detail("  timers: max early %lldus, max late %lldus", max_early, max_late);

	add_timer_ms(&z, p, 0);
	wait_terminal(&z, 2000);
	report("timers.zero_delay", "%s", term(&z).c_str());
	report("timers.zero_delay_within_50ms", "%s",
		   yn(z.terminal.load() && z.t_done - z.t_start < 50000));

	add_timer_ms(&l, p, 1200);
	wait_terminal(&l, 5000);
	el = l.t_done - l.t_start;
	report("timers.1200ms", "%s", term(&l).c_str());
	report("timers.1200ms_not_early", "%s", yn(el >= 1198000));
	detail("  timers: 1200ms timer fired after %lldus", el);

	free_poller(p);
	free_all(v);
}

struct DeleterArg
{
	std::vector<Ctx *> *v;
	poller_t *p;
};

static void deleter_routine(void *arg)
{
	DeleterArg *da = (DeleterArg *)arg;
	size_t i;

	for (i = 0; i < da->v->size(); i++)
	{
		Ctx *c = (*da->v)[i];

		if (i % 50 == 0)
			sleep_ms(1);

		c->del_ret = poller_del_timer(c->timer, da->p);
		c->del_tried = 1;
	}
}

static void scenario_timer_delete(void)
{
	poller_t *p = new_poller();
	std::vector<Ctx *> v;
	DeleterArg da;
	Thread th;
	int del_ok = 0;
	int del_sync = 0;
	int fired_early = 0;
	int stopped = 0;
	int deleted = 0;
	int fired = 0;
	int once = 0;
	int mismatch = 0;
	int i;

	if (!p)
	{
		report("timer_delete.setup", "failed");
		return;
	}

	for (i = 0; i < 1000; i++)
	{
		v.push_back(new Ctx);
		add_timer_ms(v[i], p, 2000);
	}

	for (i = 0; i < 1000; i += 2)
	{
		if (poller_del_timer(v[i]->timer, p) == 0)
			del_ok++;

		if (v[i]->terminal.load() == 1 && v[i]->state == PR_ST_DELETED)
			del_sync++;
	}

	sleep_ms(100);
	for (i = 1; i < 1000; i += 2)
	{
		if (v[i]->terminal.load() != 0)
			fired_early++;
	}

	free_poller(p);
	for (i = 1; i < 1000; i += 2)
	{
		if (v[i]->terminal.load() == 1 && v[i]->state == PR_ST_STOPPED)
			stopped++;
	}

	report("timer_delete.deleted", "%d", del_ok);
	report("timer_delete.deleted_synchronously", "%d", del_sync);
	report("timer_delete.others_fired_early", "%d", fired_early);
	report("timer_delete.stopped", "%d", stopped);
	free_all(v);

	p = new_poller();
	if (!p)
	{
		report("timer_race.setup", "failed");
		return;
	}

	for (i = 0; i < 2000; i++)
	{
		v.push_back(new Ctx);
		add_timer_ms(v[i], p, i % 6);
	}

	da.v = &v;
	da.p = p;
	thread_start(&th, deleter_routine, &da);
	thread_join(&th);
	wait_all(v, 5000);
	for (i = 0; i < 2000; i++)
	{
		if (v[i]->terminal.load() == 1)
			once++;

		if (v[i]->state == PR_ST_DELETED)
			deleted++;
		else if (v[i]->state == PR_ST_FINISHED)
			fired++;

		if ((v[i]->del_ret == 0) != (v[i]->state == PR_ST_DELETED))
			mismatch++;
	}

	report("timer_race.total", "%d", 2000);
	report("timer_race.one_terminal_each", "%s", yn(once == 2000));
	report("timer_race.deleted_plus_fired", "%d", deleted + fired);
	report("timer_race.del_return_mismatch", "%d", mismatch);
	detail("  timer race: %d deleted, %d fired", deleted, fired);
	free_poller(p);
	free_all(v);
}

struct WriterArg
{
	int index;
	int nwriters;
	int nmsgs;
	std::vector<int> *peers;
};

static void writer_routine(void *arg)
{
	WriterArg *wa = (WriterArg *)arg;
	std::vector<unsigned char> buf;
	uint32_t rng = 12345u + (uint32_t)wa->index * 7919u;
	size_t off, chunk;
	int r, j;

	for (r = 0; r < wa->nmsgs; r++)
	{
		for (j = wa->index; j < (int)wa->peers->size(); j += wa->nwriters)
		{
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			build_msg(buf, j, (uint32_t)r, rng % 6000);
			off = 0;
			while (off < buf.size())
			{
				rng ^= rng << 13;
				rng ^= rng >> 17;
				rng ^= rng << 5;
				chunk = 1 + rng % 3000;
				if (chunk > buf.size() - off)
					chunk = buf.size() - off;

				send_all((*wa->peers)[j], &buf[off], chunk);
				off += chunk;
				if (rng % 64 == 0)
					sleep_ms(1);
			}
		}
	}

	for (j = wa->index; j < (int)wa->peers->size(); j += wa->nwriters)
		close_fd((*wa->peers)[j]);
}

static void scenario_read(void)
{
	struct poller_params params = make_params();
	mpoller_t *mp = mpoller_create(&params, 4);
	const int C = 64, M = 200, W = 8;
	std::vector<Ctx *> v;
	std::vector<int> peers;
	WriterArg wa[W];
	Thread th[W];
	struct poller_data d;
	std::map<unsigned long long, int> used;
	std::map<unsigned long long, int>::iterator ut;
	std::string dist;
	int msgs = 0, bad = 0, partial = 0;
	int add_failed = 0;
	poller_t *p;
	Ctx *c;
	int a, b, i;

	if (!mp || mpoller_start(mp) < 0)
	{
		report("read.setup", "failed");
		return;
	}

	for (i = 0; i < C; i++)
	{
		if (tcp_pair(&a, &b) < 0)
			break;

		c = new Ctx;
		c->fd = a;
		c->conn = i;
		c->mpoller = mp;
		v.push_back(c);
		peers.push_back(b);
		d = read_data(c);
		if (mpoller_add(&d, -1, mp) < 0)
			add_failed++;
	}

	for (i = 0; i < W; i++)
	{
		wa[i].index = i;
		wa[i].nwriters = W;
		wa[i].nmsgs = M;
		wa[i].peers = &peers;
		thread_start(&th[i], writer_routine, &wa[i]);
	}

	for (i = 0; i < W; i++)
		thread_join(&th[i]);

	wait_all(v, 30000);
	for (i = 0; i < (int)v.size(); i++)
	{
		msgs += v[i]->success.load();
		bad += v[i]->bad.load();
		partial += v[i]->had_partial_msg;
	}

	for (i = 0; i < (int)v.size(); i++)
	{
		unsigned long long tid = v[i]->tid;

		if (tid)
			used[tid]++;
	}

	for (ut = used.begin(); ut != used.end(); ++ut)
		dist += " " + std::to_string(ut->second);

	report("read.connections", "%d", (int)v.size());
	report("read.add_failed", "%d", add_failed);
	report("read.messages", "%d", msgs);
	report("read.bad_messages", "%d", bad);
	report("read.results", "%s", summary(v).c_str());
	report("read.partial_message_at_eof", "%d", partial);
	report("read.mpoller_multiple_threads", "%s", yn(used.size() > 1));
	detail("  read: connections per poller thread:%s", dist.c_str());

	mpoller_stop(mp);
	mpoller_destroy(mp);
	for (i = 0; i < (int)v.size(); i++)
		close_fd(v[i]->fd);
	free_all(v);

	/* single poller sub cases */
	p = new_poller();
	if (!p)
		return;

	{
		std::vector<int> pb;

		for (i = 0; i < 8; i++)
		{
			if (tcp_pair(&a, &b) < 0)
				break;

			c = new Ctx;
			c->fd = a;
			c->poller = p;
			v.push_back(c);
			pb.push_back(b);
			d = read_data(c);
			poller_add(&d, -1, p);
			send_msg(b, 0, 0, 500);
		}

		for (i = 0; i < (int)v.size(); i++)
			wait_success(v[i], 1, 2000);

		/* let the poller post the next receive before the reset */
		sleep_ms(50);
		for (i = 0; i < (int)v.size(); i++)
			abort_fd(pb[i]);

		wait_all(v, 5000);
		report("read.peer_reset", "%s", summary(v).c_str());
		for (i = 0; i < (int)v.size(); i++)
			close_fd(v[i]->fd);
		free_all(v);
	}

	{
		Ctx c1;
		std::vector<unsigned char> buf;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		build_msg(buf, 0, 0, 1000);
		send_all(b, &buf[0], 500);
		sleep_ms(100);
		close_fd(b);
		wait_terminal(&c1, 3000);
		report("read.eof_inside_message", "%s partial_message=%s",
			   term(&c1).c_str(), yn(c1.had_partial_msg != 0));
		close_fd(a);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		c1.fail_append = 1;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		send_msg(b, 0, 0, 100);
		wait_terminal(&c1, 3000);
		report("read.append_error", "%s", term(&c1).c_str());
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		c1.fail_create = 1;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		send_msg(b, 0, 0, 100);
		wait_terminal(&c1, 3000);
		report("read.create_message_null", "%s", term(&c1).c_str());
		close_fd(a);
		close_fd(b);
	}

	free_poller(p);
}

struct TickerArg
{
	int fd;
	int count;
	int interval;
};

static void ticker_routine(void *arg)
{
	TickerArg *ta = (TickerArg *)arg;
	int i;

	for (i = 0; i < ta->count; i++)
	{
		if (send_msg(ta->fd, 0, (uint32_t)i, 64) < 0)
			break;

		sleep_ms(ta->interval);
	}
}

static void scenario_read_timeout(void)
{
	poller_t *p = new_poller();
	std::vector<Ctx *> v;
	std::vector<int> peers;
	struct poller_data d;
	long long el, max_early = 0;
	int early = 0, late = 0;
	int a, b, i, ret;
	Ctx *c;

	if (!p)
	{
		report("timeout.setup", "failed");
		return;
	}

	for (i = 0; i < 100; i++)
	{
		if (tcp_pair(&a, &b) < 0)
			break;

		c = new Ctx;
		c->fd = a;
		c->poller = p;
		c->delay_ms = 100 + (i * 7) % 200;
		v.push_back(c);
		peers.push_back(b);
		d = read_data(c);
		c->t_start = now_us();
		poller_add(&d, c->delay_ms, p);
	}

	wait_all(v, 5000);
	for (i = 0; i < (int)v.size(); i++)
	{
		el = v[i]->t_done - v[i]->t_start - v[i]->delay_ms * 1000LL;
		if (el < -2000)
			early++;
		if (el > 200000)
			late++;
		if (-el > max_early)
			max_early = -el;
	}

	report("timeout.idle_reads", "%s", summary(v).c_str());
	report("timeout.idle_early_gt_2ms", "%d", early);
	report("timeout.idle_late_gt_200ms", "%d", late);
	detail("  timeout: idle read max early %lldus", max_early);
	for (i = 0; i < (int)v.size(); i++)
	{
		close_fd(v[i]->fd);
		close_fd(peers[i]);
	}

	free_all(v);
	peers.clear();

	{
		Ctx c1;
		TickerArg ta;
		Thread th;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		c1.t_start = now_us();
		poller_add(&d, 300, p);
		ta.fd = b;
		ta.count = 16;
		ta.interval = 50;
		thread_start(&th, ticker_routine, &ta);
		wait_terminal(&c1, 3000);
		el = c1.t_done - c1.t_start;
		report("timeout.with_activity", "%s", term(&c1).c_str());
		report("timeout.with_activity_got_messages", "%s",
			   yn(c1.success.load() >= 2));
		report("timeout.with_activity_not_extended", "%s",
			   yn(el >= 298000 && el < 600000));
		detail("  timeout: with activity fired after %lldus, %d messages",
			   el, c1.success.load());
		thread_join(&th);
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;
		long long t;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, 5000, p);
		sleep_ms(50);
		t = now_us();
		ret = poller_set_timeout(a, 100, p);
		wait_terminal(&c1, 3000);
		el = c1.t_done - t;
		report("timeout.shortened", "%s %s", rs(ret, errno).c_str(),
			   term(&c1).c_str());
		report("timeout.shortened_timing_ok", "%s",
			   yn(el >= 98000 && el < 1000000));
		detail("  timeout: shortened fired after %lldus", el);
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, 100, p);
		ret = poller_set_timeout(a, -1, p);
		sleep_ms(400);
		report("timeout.cancelled", "%s fired=%s", rs(ret, errno).c_str(),
			   yn(c1.terminal.load() != 0));
		send_msg(b, 0, 0, 100);
		wait_success(&c1, 1, 2000);
		report("timeout.cancelled_then_read", "%d", c1.success.load());
		poller_del(a, p);
		wait_terminal(&c1, 2000);
		report("timeout.cancelled_then_del", "%s", term(&c1).c_str());
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;
		long long t;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, 100, p);
		sleep_ms(20);
		t = now_us();
		ret = poller_set_timeout(a, 400, p);
		wait_terminal(&c1, 3000);
		el = c1.t_done - t;
		report("timeout.extended", "%s %s", rs(ret, errno).c_str(),
			   term(&c1).c_str());
		report("timeout.extended_timing_ok", "%s",
			   yn(el >= 398000 && el < 1000000));
		detail("  timeout: extended fired after %lldus", el);
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		c1.t_start = now_us();
		ret = poller_set_timeout(a, 0, p);
		wait_terminal(&c1, 2000);
		report("timeout.set_to_zero", "%s %s within_200ms=%s",
			   rs(ret, errno).c_str(), term(&c1).c_str(),
			   yn(c1.terminal.load() && c1.t_done - c1.t_start < 200000));
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		c1.t_start = now_us();
		ret = poller_add(&d, 0, p);
		wait_terminal(&c1, 2000);
		report("timeout.add_with_zero", "%s %s within_200ms=%s",
			   rs(ret, errno).c_str(), term(&c1).c_str(),
			   yn(c1.terminal.load() && c1.t_done - c1.t_start < 200000));
		close_fd(a);
		close_fd(b);
	}

	free_poller(p);
}

struct ReaderArg
{
	int fd;
	long long expect;
	long long got;
	uint32_t hash;
};

static uint32_t fnv(uint32_t h, const unsigned char *p, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
	{
		h ^= p[i];
		h *= 16777619u;
	}

	return h;
}

static void reader_routine(void *arg)
{
	ReaderArg *ra = (ReaderArg *)arg;
	unsigned char buf[65536];
	long n;

	ra->got = 0;
	ra->hash = 2166136261u;
	while (ra->got < ra->expect)
	{
		n = recv_some(ra->fd, buf, sizeof (buf));
		if (n <= 0)
			break;

		ra->hash = fnv(ra->hash, buf, (size_t)n);
		ra->got += n;
	}
}

static void init_iov(std::vector<struct iovec>& iov,
					 std::vector<char>& buf, int n)
{
	int i;

	iov.resize((size_t)n);
	for (i = 0; i < n; i++)
	{
		iov[i].iov_base = &buf[0];
		iov[i].iov_len = buf.size();
	}
}

static void scenario_write(void)
{
	poller_t *p = new_poller();
	std::vector<unsigned char> big;
	std::vector<struct iovec> iov;
	std::vector<char> mb(1 << 20, 'x');
	struct poller_data d;
	size_t sizes[300], total = 0, off = 0;
	long long el;
	int a, b, i;

	if (!p)
	{
		report("write.setup", "failed");
		return;
	}

	for (i = 0; i < 300; i++)
	{
		sizes[i] = i % 10 == 0 ? 0 : (size_t)(i * 7919) % 120000 + 1;
		total += sizes[i];
	}

	big.resize(total);
	for (off = 0; off < total; off++)
		big[off] = (unsigned char)(off * 31 + (off >> 11));

	{
		Ctx c1;
		ReaderArg ra;
		Thread th;
		uint32_t expect_hash = fnv(2166136261u, &big[0], total);

		iov.resize(300);
		off = 0;
		for (i = 0; i < 300; i++)
		{
			iov[i].iov_base = &big[off];
			iov[i].iov_len = sizes[i];
			off += sizes[i];
		}

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		ra.fd = b;
		ra.expect = (long long)total;
		thread_start(&th, reader_routine, &ra);
		d = write_data(&c1, &iov[0], 300);
		poller_add(&d, -1, p);
		wait_terminal(&c1, 30000);
		thread_join(&th);
		report("write.large_iov_array", "%s", term(&c1).c_str());
		report("write.large_iov_array_bytes_ok", "%s",
			   yn(ra.got == (long long)total));
		report("write.large_iov_array_data_ok", "%s",
			   yn(ra.hash == expect_hash));
		detail("  write: %lld bytes, partial_written %d calls, %lld bytes",
			   (long long)total, c1.partial_calls.load(),
			   c1.partial_bytes.load());
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1, c2;
		struct iovec zero[5];

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = write_data(&c1, NULL, 0);
		poller_add(&d, -1, p);
		wait_terminal(&c1, 2000);
		report("write.no_iov", "%s", term(&c1).c_str());

		for (i = 0; i < 5; i++)
		{
			zero[i].iov_base = &big[0];
			zero[i].iov_len = 0;
		}

		c2.fd = a;
		c2.poller = p;
		d = write_data(&c2, zero, 5);
		poller_add(&d, -1, p);
		wait_terminal(&c2, 2000);
		report("write.zero_length_iovs", "%s", term(&c2).c_str());
		close_fd(a);
		close_fd(b);
	}

	init_iov(iov, mb, 64);
	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = write_data(&c1, &iov[0], 64);
		c1.t_start = now_us();
		poller_add(&d, 300, p);
		wait_terminal(&c1, 5000);
		el = c1.t_done - c1.t_start;
		report("write.timeout", "%s", term(&c1).c_str());
		report("write.timeout_partial_written_called", "%s",
			   yn(c1.partial_calls.load() > 0));
		report("write.timeout_timing_ok", "%s",
			   yn(el >= 298000 && el < 2000000));
		detail("  write: timeout after %lldus, %lld bytes written",
			   el, c1.partial_bytes.load());
		close_fd(a);
		close_fd(b);
	}

	init_iov(iov, mb, 64);
	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		c1.fail_partial = 1;
		d = write_data(&c1, &iov[0], 64);
		poller_add(&d, 5000, p);
		wait_terminal(&c1, 6000);
		report("write.partial_written_error", "%s calls=%d",
			   term(&c1).c_str(), c1.partial_calls.load());
		close_fd(a);
		close_fd(b);
	}

	init_iov(iov, mb, 8);
	{
		Ctx c1;

		tcp_pair(&a, &b);
		abort_fd(b);
		sleep_ms(200);
		c1.fd = a;
		c1.poller = p;
		d = write_data(&c1, &iov[0], 8);
		poller_add(&d, 5000, p);
		wait_terminal(&c1, 6000);
		report("write.to_reset_peer", "%s", term(&c1).c_str());
		close_fd(a);
	}

	free_poller(p);
}

struct SenderArg
{
	int fd;
	int first;
	int count;
	int interval;
	int close_after;
};

static void sender_routine(void *arg)
{
	SenderArg *sa = (SenderArg *)arg;
	int i;

	for (i = 0; i < sa->count; i++)
	{
		sleep_ms(sa->interval);
		send_msg(sa->fd, 0, (uint32_t)(sa->first + i), 64);
	}

	if (sa->close_after)
	{
		sleep_ms(sa->interval);
		close_fd(sa->fd);
	}
}

static void scenario_mod_del(void)
{
	poller_t *p = new_poller();
	struct poller_data d;
	int a, b, i, ret;

	if (!p)
	{
		report("mod.setup", "failed");
		return;
	}

	{
		Ctx c1, c2;
		char out[1024], in[1024];
		struct iovec v;
		long got = 0, n;

		memset(out, 'm', sizeof (out));
		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		c2.fd = a;
		c2.poller = p;
		v.iov_base = out;
		v.iov_len = sizeof (out);
		d = write_data(&c2, &v, 1);
		ret = poller_mod(&d, -1, p);
		wait_terminal(&c1, 2000);
		wait_terminal(&c2, 2000);
		while (got < (long)sizeof (in))
		{
			n = recv_some(b, in + got, sizeof (in) - got);
			if (n <= 0)
				break;

			got += n;
		}

		report("mod.read_to_write", "%s", rs(ret, errno).c_str());
		report("mod.read_to_write_old", "%s", term(&c1).c_str());
		report("mod.read_to_write_new", "%s", term(&c2).c_str());
		report("mod.read_to_write_peer_received", "%s",
			   yn(got == (long)sizeof (in) &&
				  memcmp(in, out, sizeof (in)) == 0));
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		ret = poller_del(a, p);
		wait_terminal(&c1, 2000);
		send_msg(b, 0, 0, 100);
		sleep_ms(200);
		report("del.pending_read", "%s %s success=%d",
			   rs(ret, errno).c_str(), term(&c1).c_str(),
			   c1.success.load());
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1;
		SenderArg sa;
		Thread th;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		c1.del_on_success = 1;
		d = read_data(&c1);
		poller_add(&d, -1, p);
		send_msg(b, 0, 0, 64);
		wait_terminal(&c1, 2000);
		sa.fd = b;
		sa.first = 1;
		sa.count = 4;
		sa.interval = 50;
		sa.close_after = 0;
		thread_start(&th, sender_routine, &sa);
		thread_join(&th);
		sleep_ms(200);
		report("del.in_callback", "%s %s success=%d",
			   rs(c1.cb_ret, c1.cb_err).c_str(), term(&c1).c_str(),
			   c1.success.load());
		close_fd(a);
		close_fd(b);
	}

	{
		Ctx c1, c2;
		SenderArg sa;
		Thread th;

		tcp_pair(&a, &b);
		c1.fd = a;
		c1.poller = p;
		c1.mod_on_success = 1;
		c2.fd = a;
		c2.poller = p;
		c2.next_seq = 1;
		c1.mod_data = read_data(&c2);
		d = read_data(&c1);
		poller_add(&d, -1, p);
		send_msg(b, 0, 0, 64);
		wait_terminal(&c1, 2000);
		sa.fd = b;
		sa.first = 1;
		sa.count = 4;
		sa.interval = 50;
		sa.close_after = 1;
		thread_start(&th, sender_routine, &sa);
		thread_join(&th);
		wait_terminal(&c2, 3000);
		report("mod.in_callback", "%s", rs(c1.cb_ret, c1.cb_err).c_str());
		report("mod.in_callback_old", "%s success=%d", term(&c1).c_str(),
			   c1.success.load());
		report("mod.in_callback_new", "%s success=%d bad=%d",
			   term(&c2).c_str(), c2.success.load(), c2.bad.load());
		ret = poller_del(a, p);
		report("del.after_finished", "%s", rs(ret, errno).c_str());
		close_fd(a);
	}

	{
		int received = 0;

		tcp_pair(&a, &b);
		for (i = 0; i < 200; i++)
		{
			Ctx c1, c2;

			c1.fd = a;
			c1.poller = p;
			d = read_data(&c1);
			poller_add(&d, -1, p);
			poller_del(a, p);
			wait_terminal(&c1, 2000);
			send_msg(b, 0, (uint32_t)i, 64);
			c2.fd = a;
			c2.poller = p;
			c2.next_seq = i;
			d = read_data(&c2);
			poller_add(&d, -1, p);
			if (wait_success(&c2, 1, 1000) && c2.bad.load() == 0)
				received++;

			poller_del(a, p);
			wait_terminal(&c2, 2000);
		}

		report("del.data_sent_after_del", "%d of 200 received", received);
		close_fd(a);
		close_fd(b);
	}

	{
		int first = 0, second = 0, lost = 0, bad = 0;

		tcp_pair(&a, &b);
		for (i = 0; i < 300; i++)
		{
			Ctx c1, c2;

			c1.fd = a;
			c1.poller = p;
			c1.next_seq = i;
			d = read_data(&c1);
			poller_add(&d, -1, p);
			sleep_ms(1);
			send_msg(b, 0, (uint32_t)i, 64);
			poller_del(a, p);
			wait_terminal(&c1, 2000);
			bad += c1.bad.load();
			if (c1.success.load() == 1)
			{
				first++;
				continue;
			}

			c2.fd = a;
			c2.poller = p;
			c2.next_seq = i;
			d = read_data(&c2);
			poller_add(&d, -1, p);
			if (wait_success(&c2, 1, 500))
				second++;
			else
				lost++;

			bad += c2.bad.load();
			poller_del(a, p);
			wait_terminal(&c2, 2000);
		}

		report("del.data_in_flight_lost", "%d of 300 (bad %d)", lost, bad);
		detail("  del: in-flight data read by the deleted node %d, "
			   "by the next node %d, lost %d", first, second, lost);
		close_fd(a);
		close_fd(b);
	}

	{
		int deleted = 0;

		tcp_pair(&a, &b);
		for (i = 0; i < 300; i++)
		{
			Ctx *c = new Ctx;

			c->fd = a;
			c->poller = p;
			d = read_data(c);
			poller_add(&d, -1, p);
			if (i % 3 == 0)
				sleep_ms(0);

			poller_del(a, p);
			if (wait_terminal(c, 2000) && c->state == PR_ST_DELETED)
				deleted++;

			delete c;
		}

		report("del.add_del_cycles", "%d of 300 deleted", deleted);
		send_msg(b, 0, 0, 64);
		{
			Ctx c1;

			c1.fd = a;
			c1.poller = p;
			d = read_data(&c1);
			poller_add(&d, -1, p);
			wait_success(&c1, 1, 2000);
			report("del.read_after_cycles", "%d bad=%d", c1.success.load(),
				   c1.bad.load());
			poller_del(a, p);
			wait_terminal(&c1, 2000);
		}

		close_fd(a);
		close_fd(b);
	}

	{
		std::vector<Ctx *> v;
		int modified = 0;

		tcp_pair(&a, &b);
		v.push_back(new Ctx);
		v[0]->fd = a;
		v[0]->poller = p;
		d = read_data(v[0]);
		poller_add(&d, -1, p);
		for (i = 1; i <= 300; i++)
		{
			v.push_back(new Ctx);
			v[i]->fd = a;
			v[i]->poller = p;
			d = read_data(v[i]);
			poller_mod(&d, -1, p);
		}

		poller_del(a, p);
		wait_all(v, 5000);
		for (i = 0; i < 300; i++)
		{
			if (v[i]->state == PR_ST_MODIFIED)
				modified++;
		}

		report("mod.mod_cycles", "%d of 300 modified, last %s", modified,
			   term(v[300]).c_str());
		free_all(v);
		close_fd(a);
		close_fd(b);
	}

	free_poller(p);
}

struct ClientArg
{
	unsigned short port;
	int count;
	int ok;
};

static void client_routine(void *arg)
{
	ClientArg *ca = (ClientArg *)arg;
	int i, fd;

	ca->ok = 0;
	for (i = 0; i < ca->count; i++)
	{
		fd = tcp_connect(ca->port);
		if (fd >= 0)
		{
			ca->ok++;
			close_fd(fd);
		}
	}
}

static void scenario_listen(void)
{
	poller_t *p = new_poller();
	struct poller_data d;
	unsigned short port;
	ClientArg ca[8];
	Thread th[8];
	int connected = 0;
	int ret, i;

	if (!p)
	{
		report("listen.setup", "failed");
		return;
	}

	{
		Ctx c1;

		c1.fd = tcp_listener(&port);
		set_nonblock(c1.fd);
		c1.poller = p;
		d = listen_data(&c1);
		ret = poller_add(&d, -1, p);
		for (i = 0; i < 8; i++)
		{
			ca[i].port = port;
			ca[i].count = 25;
			thread_start(&th[i], client_routine, &ca[i]);
		}

		for (i = 0; i < 8; i++)
		{
			thread_join(&th[i]);
			connected += ca[i].ok;
		}

		wait_success(&c1, connected, 10000);
		report("listen.add", "%s", rs(ret, errno).c_str());
		report("listen.clients", "%d", connected);
		report("listen.accepted", "%d", c1.success.load());
		ret = poller_del(c1.fd, p);
		wait_terminal(&c1, 2000);
		report("listen.del", "%s %s", rs(ret, errno).c_str(),
			   term(&c1).c_str());
		close_fd(c1.fd);
	}

	{
		Ctx c1;
		int fd;

		c1.fd = tcp_listener(&port);
		set_nonblock(c1.fd);
		c1.poller = p;
		c1.fail_accept = 1;
		d = listen_data(&c1);
		poller_add(&d, -1, p);
		fd = tcp_connect(port);
		wait_terminal(&c1, 3000);
		report("listen.accept_callback_null", "%s", term(&c1).c_str());
		close_fd(fd);
		close_fd(c1.fd);
	}

	{
		Ctx c1;

		c1.fd = tcp_listener(&port);
		set_nonblock(c1.fd);
		c1.poller = p;
		d = listen_data(&c1);
		poller_add(&d, 300, p);
		wait_terminal(&c1, 3000);
		report("listen.timeout", "%s", term(&c1).c_str());
		close_fd(c1.fd);
	}

	free_poller(p);
}

static void scenario_connect(void)
{
	poller_t *p = new_poller();
	std::vector<Ctx *> v;
	unsigned short port, free_port;
	int lfd, fd, i;
	Ctx *c;

	if (!p)
	{
		report("connect.setup", "failed");
		return;
	}

	lfd = tcp_listener(&port);
	for (i = 0; i < 50; i++)
	{
		c = new Ctx;
		c->poller = p;
		v.push_back(c);
		if (start_connect(c, port, 10000) < 0)
			detail("  connect: start failed errno %d", errno);
	}

	wait_all(v, 10000);
	report("connect.to_listener", "%s", summary(v).c_str());

	{
		std::vector<int> accepted;
		struct sockaddr_in la, pa;
		struct poller_data d;
		struct iovec iv;
		char out[1024], in[1024];
		socklen_t len;
		long got = 0, n;
		int finished = 0, peer = -1;
		Ctx w;

		for (i = 0; i < (int)v.size(); i++)
		{
			if (v[i]->state == PR_ST_FINISHED)
				finished++;
		}

		for (i = 0; i < finished; i++)
		{
			fd = tcp_accept(lfd);
			if (fd >= 0)
				accepted.push_back(fd);
		}

		len = sizeof (la);
		memset(&la, 0, sizeof (la));
		getsockname(SOCK(v[0]->fd), (struct sockaddr *)&la, &len);
		for (i = 0; i < (int)accepted.size(); i++)
		{
			len = sizeof (pa);
			memset(&pa, 0, sizeof (pa));
			getpeername(SOCK(accepted[i]), (struct sockaddr *)&pa, &len);
			if (pa.sin_port == la.sin_port)
				peer = accepted[i];
		}

		report("connect.local_address_known", "%s", yn(peer >= 0));
		if (peer >= 0)
		{
			memset(out, 'c', sizeof (out));
			w.fd = v[0]->fd;
			w.poller = p;
			iv.iov_base = out;
			iv.iov_len = sizeof (out);
			d = write_data(&w, &iv, 1);
			poller_add(&d, -1, p);
			wait_terminal(&w, 2000);
			while (got < (long)sizeof (in))
			{
				n = recv_some(peer, in + got, sizeof (in) - got);
				if (n <= 0)
					break;

				got += n;
			}

			report("connect.then_write", "%s peer_received=%s",
				   term(&w).c_str(), yn(got == (long)sizeof (in)));
		}

		for (i = 0; i < (int)accepted.size(); i++)
			close_fd(accepted[i]);
	}

	for (i = 0; i < (int)v.size(); i++)
		close_fd(v[i]->fd);
	free_all(v);
	close_fd(lfd);

	fd = bound_socket(SOCK_STREAM, &free_port);
	close_fd(fd);
	{
		Ctx c1;

		c1.poller = p;
		start_connect(&c1, free_port, 15000);
		wait_terminal(&c1, 16000);
		report("connect.refused", "%s", term(&c1).c_str());
		close_fd(c1.fd);
	}

	free_poller(p);
}

static void scenario_udp(void)
{
	poller_t *p = new_poller();
	struct poller_data d;
	struct sockaddr_in to;
	unsigned short port;
	unsigned char buf[2048];
	int s, ret, i;
	size_t k, len;

	if (!p)
	{
		report("udp.setup", "failed");
		return;
	}

	s = new_socket(SOCK_DGRAM);

	{
		Ctx c1;

		c1.fd = udp_socket(&port);
		c1.poller = p;
		c1.conn = 7;
		d = recvfrom_data(&c1);
		ret = poller_add(&d, -1, p);
		loopback_addr(&to, port);
		for (i = 0; i < 500; i++)
		{
			len = dgram_len((uint32_t)i);
			wr32(buf, (uint32_t)i);
			for (k = 0; k < len; k++)
				buf[4 + k] = pattern(7, (uint32_t)i, k);

			sendto(SOCK(s), (const char *)buf, (int)(4 + len), 0,
				   (struct sockaddr *)&to, sizeof (to));
			/* keep well below the receive buffer (Wine caps it) */
			if (i % 5 == 4)
				sleep_ms(1);
		}

		wait_success(&c1, 500, 5000);
		report("udp.add", "%s", rs(ret, errno).c_str());
		report("udp.received", "%d", c1.success.load());
		report("udp.bad", "%d", c1.bad.load());
		ret = poller_del(c1.fd, p);
		wait_terminal(&c1, 2000);
		report("udp.del", "%s %s", rs(ret, errno).c_str(),
			   term(&c1).c_str());
		close_fd(c1.fd);
	}

	{
		Ctx c1;

		c1.fd = udp_socket(&port);
		c1.poller = p;
		c1.fail_accept = 1;
		d = recvfrom_data(&c1);
		poller_add(&d, -1, p);
		loopback_addr(&to, port);
		wr32(buf, 0);
		sendto(SOCK(s), (const char *)buf, 5, 0, (struct sockaddr *)&to,
			   sizeof (to));
		wait_terminal(&c1, 3000);
		report("udp.recvfrom_callback_null", "%s", term(&c1).c_str());
		close_fd(c1.fd);
	}

	{
		Ctx c1;

		c1.fd = udp_socket(&port);
		c1.poller = p;
		d = recvfrom_data(&c1);
		poller_add(&d, 200, p);
		wait_terminal(&c1, 3000);
		report("udp.timeout", "%s", term(&c1).c_str());
		close_fd(c1.fd);
	}

	close_fd(s);
	free_poller(p);
}

static void scenario_stop(void)
{
	poller_t *p = new_poller();
	std::vector<Ctx *> v, del;
	std::vector<int> fds;
	struct poller_data d;
	struct timespec ts;
	unsigned short port;
	int stopped = 0, deleted = 0, missing = 0, other = 0;
	int del_ok = 0, total_stopped = 0;
	int a, b, i, j;
	Ctx *c;

	if (!p)
	{
		report("stop.setup", "failed");
		return;
	}

	for (i = 0; i < 110; i++)
	{
		if (tcp_pair(&a, &b) < 0)
			break;

		c = new Ctx;
		c->fd = a;
		c->poller = p;
		fds.push_back(a);
		fds.push_back(b);
		d = read_data(c);
		poller_add(&d, i < 60 ? -1 : 10000, p);
		if (i < 10)
			del.push_back(c);
		else
			v.push_back(c);
	}

	for (i = 0; i < 100; i++)
	{
		c = new Ctx;
		if (i < 50)
			add_timer_ms(c, p, 10000);
		else
		{
			ts.tv_sec = -1;
			ts.tv_nsec = 0;
			poller_add_timer(&ts, c, &c->timer, p);
		}

		v.push_back(c);
	}

	c = new Ctx;
	c->fd = tcp_listener(&port);
	set_nonblock(c->fd);
	c->poller = p;
	fds.push_back(c->fd);
	d = listen_data(c);
	poller_add(&d, -1, p);
	v.push_back(c);

	for (i = 0; i < (int)del.size(); i++)
	{
		if (poller_del(del[i]->fd, p) == 0)
			del_ok++;
	}

	free_poller(p);
	for (i = 0; i < (int)v.size(); i++)
	{
		if (v[i]->terminal.load() == 0)
			missing++;
		else if (v[i]->state == PR_ST_STOPPED)
			stopped++;
		else
			other++;
	}

	for (i = 0; i < (int)del.size(); i++)
	{
		if (del[i]->terminal.load() == 0)
			missing++;
		else if (del[i]->state == PR_ST_DELETED)
			deleted++;
		else
			other++;
	}

	report("stop.pending_nodes", "%d", (int)v.size());
	report("stop.stopped", "%d", stopped);
	report("stop.deleted_before_stop", "%d of %d (del ok %d)", deleted,
		   (int)del.size(), del_ok);
	report("stop.missing", "%d", missing);
	report("stop.other", "%d", other);
	free_all(v);
	free_all(del);
	for (i = 0; i < (int)fds.size(); i++)
		close_fd(fds[i]);
	fds.clear();

	for (j = 0; j < 20; j++)
	{
		p = new_poller();
		if (!p)
			break;

		for (i = 0; i < 5; i++)
		{
			if (tcp_pair(&a, &b) < 0)
				break;

			c = new Ctx;
			c->fd = a;
			c->poller = p;
			fds.push_back(a);
			fds.push_back(b);
			d = read_data(c);
			poller_add(&d, i % 2 ? 10000 : -1, p);
			v.push_back(c);

			c = new Ctx;
			add_timer_ms(c, p, 10000);
			v.push_back(c);
		}

		free_poller(p);
		for (i = 0; i < (int)v.size(); i++)
		{
			if (v[i]->terminal.load() == 1 && v[i]->state == PR_ST_STOPPED)
				total_stopped++;
		}

		free_all(v);
		for (i = 0; i < (int)fds.size(); i++)
			close_fd(fds[i]);
		fds.clear();
	}

	report("stop.create_stop_cycles", "%d of 200 stopped", total_stopped);
}

struct StressArg
{
	int index;
	int iterations;
	mpoller_t *mp;
	int lost;
	int timer_lost;
	int timer_mismatch;
	int bad;
	int unexpected;
	int add_failed;
	std::map<std::string, int> results;
};

static void stress_routine(void *arg)
{
	StressArg *sa = (StressArg *)arg;
	uint32_t rng = 0x9e3779b9u * (uint32_t)(sa->index + 1);
	struct poller_data d;
	struct timespec ts;
	char wbuf[4096];
	struct iovec wv;
	int a, b, it, n, k, timeout, action;
	Ctx *c, *c2, *t;

	memset(wbuf, 'w', sizeof (wbuf));
	for (it = 0; it < sa->iterations; it++)
	{
#define NEXT() (rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5, rng)
		if (tcp_pair(&a, &b) < 0)
		{
			sa->add_failed++;
			continue;
		}

		c = new Ctx;
		c->fd = a;
		c->conn = sa->index * 1000 + it;
		c->mpoller = sa->mp;
		timeout = NEXT() % 3 == 0 ? -1 : (int)(NEXT() % 30);
		d = read_data(c);
		if (mpoller_add(&d, timeout, sa->mp) < 0)
			sa->add_failed++;

		t = new Ctx;
		ts.tv_sec = 0;
		ts.tv_nsec = (long)(NEXT() % 10) * 1000000L;
		if (mpoller_add_timer(&ts, t, &t->timer, &t->timer_index, sa->mp) < 0)
			sa->add_failed++;

		c2 = NULL;
		action = (int)(NEXT() % 6);
		switch (action)
		{
		case 0:
			n = 1 + (int)(NEXT() % 3);
			for (k = 0; k < n; k++)
				send_msg(b, c->conn, (uint32_t)k, NEXT() % 2000);

			close_fd(b);
			b = -1;
			break;
		case 1:
			mpoller_del(a, sa->mp);
			break;
		case 2:
			sleep_ms((int)(NEXT() % 5));
			mpoller_del(a, sa->mp);
			break;
		case 3:
			mpoller_set_timeout(a, (int)(NEXT() % 10), sa->mp);
			break;
		case 4:
			c2 = new Ctx;
			c2->fd = a;
			c2->mpoller = sa->mp;
			wv.iov_base = wbuf;
			wv.iov_len = sizeof (wbuf);
			d = write_data(c2, &wv, 1);
			if (mpoller_mod(&d, -1, sa->mp) < 0)
			{
				delete c2;
				c2 = NULL;
			}

			break;
		case 5:
			abort_fd(b);
			b = -1;
			break;
		}

		if (NEXT() % 2)
		{
			t->del_ret = mpoller_del_timer(t->timer, t->timer_index, sa->mp);
			t->del_tried = 1;
		}

		if (!wait_terminal(c, 50))
			mpoller_del(a, sa->mp);

		if (c2 && !wait_terminal(c2, 2000))
			mpoller_del(a, sa->mp);

		if (!wait_terminal(c, 5000))
			sa->lost++;
		else
		{
			sa->results[term(c)]++;
			if (c->state == PR_ST_STOPPED || c->state == PR_ST_SUCCESS)
				sa->unexpected++;
		}

		if (c2)
		{
			if (!wait_terminal(c2, 5000))
				sa->lost++;
			else
				sa->results["write " + term(c2)]++;
		}

		if (!wait_terminal(t, 5000))
			sa->timer_lost++;
		else if (t->del_tried &&
				 (t->del_ret == 0) != (t->state == PR_ST_DELETED))
			sa->timer_mismatch++;

		sa->bad += c->bad.load();
		close_fd(a);
		close_fd(b);
		delete c;
		delete c2;
		delete t;
#undef NEXT
	}
}

static void scenario_stress(void)
{
	struct poller_params params = make_params();
	mpoller_t *mp = mpoller_create(&params, 4);
	const int W = 8, K = 150;
	StressArg sa[W];
	Thread th[W];
	std::map<std::string, int> results;
	std::map<std::string, int>::iterator it;
	int lost = 0, timer_lost = 0, mismatch = 0, bad = 0;
	int unexpected = 0, add_failed = 0;
	int i;

	if (!mp || mpoller_start(mp) < 0)
	{
		report("stress.setup", "failed");
		return;
	}

	for (i = 0; i < W; i++)
	{
		sa[i].index = i;
		sa[i].iterations = K;
		sa[i].mp = mp;
		sa[i].lost = 0;
		sa[i].timer_lost = 0;
		sa[i].timer_mismatch = 0;
		sa[i].bad = 0;
		sa[i].unexpected = 0;
		sa[i].add_failed = 0;
		thread_start(&th[i], stress_routine, &sa[i]);
	}

	for (i = 0; i < W; i++)
	{
		thread_join(&th[i]);
		lost += sa[i].lost;
		timer_lost += sa[i].timer_lost;
		mismatch += sa[i].timer_mismatch;
		bad += sa[i].bad;
		unexpected += sa[i].unexpected;
		add_failed += sa[i].add_failed;
		for (it = sa[i].results.begin(); it != sa[i].results.end(); ++it)
			results[it->first] += it->second;
	}

	mpoller_stop(mp);
	mpoller_destroy(mp);

	report("stress.iterations", "%d", W * K);
	report("stress.add_failed", "%d", add_failed);
	report("stress.lost_results", "%d", lost);
	report("stress.unexpected_states", "%d", unexpected);
	report("stress.bad_messages", "%d", bad);
	report("stress.timer_lost", "%d", timer_lost);
	report("stress.timer_del_mismatch", "%d", mismatch);
	for (it = results.begin(); it != results.end(); ++it)
		detail("  stress: %s x%d", it->first.c_str(), it->second);
}

struct Scenario
{
	const char *name;
	void (*fn)(void);
};

int main(int argc, char *argv[])
{
	static const Scenario scenarios[] = {
		{ "api", scenario_api },
		{ "lifecycle", scenario_lifecycle },
		{ "timers", scenario_timers },
		{ "timer_delete", scenario_timer_delete },
		{ "read", scenario_read },
		{ "timeout", scenario_read_timeout },
		{ "write", scenario_write },
		{ "mod_del", scenario_mod_del },
		{ "listen", scenario_listen },
		{ "connect", scenario_connect },
		{ "udp", scenario_udp },
		{ "stop", scenario_stop },
		{ "stress", scenario_stress },
	};
	size_t i;
	int j;
	long long t;

#ifdef _WIN32
	WSADATA wsa;
	LARGE_INTEGER freq;

	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return 1;

	QueryPerformanceFrequency(&freq);
	g_qpc_us = 1000000.0 / (double)freq.QuadPart;
#else
	signal(SIGPIPE, SIG_IGN);
#endif

	g_listen_fd = tcp_listener(&g_listen_port);
	if (g_listen_fd < 0)
	{
		fprintf(stderr, "cannot create listener\n");
		return 1;
	}

	for (i = 0; i < sizeof (scenarios) / sizeof (scenarios[0]); i++)
	{
		if (argc > 1)
		{
			for (j = 1; j < argc; j++)
			{
				if (strcmp(argv[j], scenarios[i].name) == 0)
					break;
			}

			if (j == argc)
				continue;
		}

		detail("[%s]", scenarios[i].name);
		t = now_us();
		scenarios[i].fn();
		detail("  %s: %lld ms", scenarios[i].name, (now_us() - t) / 1000);
	}

	report("global.double_terminal_callbacks", "%d", g_double_terminal.load());
	report("global.success_after_terminal", "%d",
		   g_success_after_terminal.load());
	close_fd(g_listen_fd);
#ifdef _WIN32
	WSACleanup();
#endif
	return 0;
}
