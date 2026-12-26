#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>

typedef struct {
	entry_t *e;
	cache_t *cache;
	char    *host;
	char     port[8];
	char    *req;
	size_t   req_len;
} fetch_arg_t;

static int connect_origin(const char *host, const char *port)
{
	struct addrinfo hints, *res = NULL, *ai;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	int err = getaddrinfo(host, port, &hints, &res);
	if (err != 0)
		return -1;

	int fd = -1;
	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0)
			continue;
		int flags = fcntl(fd, F_GETFL, 0);
		if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
			close(fd); fd = -1; continue;
		}
		int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
		if (cr < 0 && errno == EINPROGRESS) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			cr = poll(&pfd, 1, 5000);
			if (cr > 0) {
				int soerr = 0; socklen_t sl = sizeof(soerr);
				if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr)
					cr = -1;
				else cr = 0;
			} else cr = -1;
		}
		if (cr == 0) {
			(void)fcntl(fd, F_SETFL, flags);
			break;
		}
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	return fd;
}

static int send_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return -1;
	}
	return 0;
}

typedef struct {
	int fd;
	char data[IO_BUF];
	size_t pos;
	size_t len;
} upstream_reader_t;

static int upstream_fill(upstream_reader_t *r)
{
	for (;;) {
		if (r->pos < r->len) return 1;
		if (atomic_load(&g_stop)) return -1;
		ssize_t n = recv(r->fd, r->data, sizeof(r->data), 0);
		if (n > 0) { r->pos = 0; r->len = (size_t)n; return 1; }
		if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
		return 0;
	}
}

static int upstream_read_exact(upstream_reader_t *r, char *dst, size_t n)
{
	while (n) {
		int ready = upstream_fill(r);
		if (ready <= 0) return -1;
		size_t take = r->len - r->pos;
		if (take > n) take = n;
		memcpy(dst, r->data + r->pos, take);
		r->pos += take; dst += take; n -= take;
	}
	return 0;
}

static int upstream_read_line(upstream_reader_t *r, char *line, size_t cap)
{
	size_t n = 0;
	for (;;) {
		char ch;
		if (upstream_read_exact(r, &ch, 1) != 0) return -1;
		if (n + 1 >= cap) return -1;
		line[n++] = ch;
		if (n >= 2 && line[n-2] == '\r' && line[n-1] == '\n') {
			line[n-2] = 0;
			return (int)(n - 2);
		}
	}
}

static int read_chunked_body(upstream_reader_t *reader, cache_t *cache, entry_t *entry)
{
	char line[128];
	for (;;) {
		int ll = upstream_read_line(reader, line, sizeof(line));
		if (ll < 0) return -1;
		size_t chunk = 0;
		int digits = 0;
		for (int i = 0; i < ll && line[i] != ';'; i++) {
			unsigned char ch = (unsigned char)line[i];
			unsigned value;
			if (ch >= '0' && ch <= '9') value = ch - '0';
			else if (ch >= 'a' && ch <= 'f') value = ch - 'a' + 10;
			else if (ch >= 'A' && ch <= 'F') value = ch - 'A' + 10;
			else return -1;
			if (chunk > (SIZE_MAX - value) / 16) return -1;
			chunk = chunk * 16 + value;
			digits++;
		}
		if (!digits) return -1;
		if (chunk == 0) {
			do {
                ll = upstream_read_line(reader, line, sizeof(line));
                if (ll < 0) return -1;
            } while (ll != 0);
			return 0;
		}
		char block[IO_BUF];
		while (chunk) {
			size_t take = chunk > sizeof(block) ? sizeof(block) : chunk;
			if (upstream_read_exact(reader, block, take) != 0) return -1;
			if (entry_append(cache, entry, block, take) != 0) return -1;
			chunk -= take;
		}
		char crlf[2];
		if (upstream_read_exact(reader, crlf, 2) != 0 || crlf[0] != '\r' || crlf[1] != '\n') return -1;
	}
}

static void *fetcher_main(void *arg)
{
	fetch_arg_t *fa = arg;
	entry_t *e = fa->e;
	cache_t *c = fa->cache;
	estate_t final = E_FAILED;

	int fd = connect_origin(fa->host, fa->port);
	if (fd < 0)
		goto done;
	struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (send_all(fd, fa->req, fa->req_len) != 0)
		goto close_fd;

	char hb[HDR_MAX];
	size_t hl = 0;
	char *hend = NULL;
	while (!hend) {
		if (atomic_load(&g_stop))
			goto close_fd;
		if (hl >= sizeof(hb))
			goto close_fd;
		ssize_t n = recv(fd, hb + hl, sizeof(hb) - hl, 0);
		if (n > 0) {
			size_t from = hl >= 3 ? hl - 3 : 0;
			hl += (size_t)n;
			hend = memmem(hb + from, hl - from, "\r\n\r\n", 4);
			continue;
		}
		if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK))
			goto close_fd;
	}

	size_t head_len = (size_t)(hend - hb) + 4;
	response_t rs;
	const char *why = "";
	if (http_parse_response(hb, head_len, &rs, &why) != 0)
		goto close_fd;

	int status = rs.status;
	int has_cl = rs.has_cl;
	int is_chunked = rs.chunked;
	unsigned long long remaining = rs.cl;
	int no_body = (status == 204 || status == 304 || status < 200);

	if (has_cl) {
		size_t capacity = cache_capacity(c);
		if (remaining > capacity || rs.head_len > capacity - (size_t)remaining) {
			fprintf(stderr, "response exceeds cache capacity (%zu bytes): %s\n",
			        capacity, e->key);
			response_free(&rs);
			final = E_FAILED;
			goto close_fd;
		}
	}
	if (entry_append(c, e, rs.head, rs.head_len) != 0) {
		response_free(&rs);
		goto close_fd;
	}
	response_free(&rs);

	if (no_body || (has_cl && remaining == 0)) {
		final = (status == 200) ? E_COMPLETE : E_NON_CACHEABLE;
		goto close_fd;
	}

	if (is_chunked) {
		upstream_reader_t reader;
		memset(&reader, 0, sizeof(reader));
		reader.fd = fd;
		reader.len = hl - head_len;
		if (reader.len > sizeof(reader.data)) goto close_fd;
		if (reader.len) memcpy(reader.data, hb + head_len, reader.len);
		if (read_chunked_body(&reader, c, e) != 0) goto close_fd;
		final = (status == 200) ? E_COMPLETE : E_NON_CACHEABLE;
		goto close_fd;
	}

	char buf[IO_BUF];
	size_t have = hl - head_len;
	const char *src = hb + head_len;

	for (;;) {
		size_t n = have;
		if (has_cl && n > remaining)
			n = (size_t)remaining;
		if (n > 0) {
			if (entry_append(c, e, src, n) != 0)
				goto close_fd;
			if (has_cl)
				remaining -= n;
		}
		if (has_cl && remaining == 0) {
			final = (status == 200) ? E_COMPLETE : E_NON_CACHEABLE;
			goto close_fd;
		}

		if (atomic_load(&g_stop))
			goto close_fd;
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r > 0) {
			src = buf;
			have = (size_t)r;
			continue;
		}
		if (r == 0) {
			if (has_cl)
				final = E_FAILED;
			else
				final = (status == 200) ? E_COMPLETE : E_NON_CACHEABLE;
			goto close_fd;
		}
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
			continue;
		final = E_FAILED;
		goto close_fd;
	}

close_fd:
	close(fd);
done:
	entry_finish(c, e, final);
	free(fa->host);
	free(fa->req);
	free(fa);
	thread_finished();
	return NULL;
}

int start_fetcher(cache_t *cache, entry_t *e,
                  const char *host, const char *port,
                  char *req, size_t req_len)
{
	fetch_arg_t *fa = xmalloc(sizeof(*fa));
	fa->e = e;
	fa->cache = cache;
	fa->host = xstrdup(host);
	strncpy(fa->port, port, sizeof(fa->port) - 1);
	fa->port[sizeof(fa->port) - 1] = 0;
	fa->req = req;
	fa->req_len = req_len;

	thread_started();
	pthread_t tid;
	int rc = pthread_create(&tid, NULL, fetcher_main, fa);
	if (rc != 0) {
		thread_finished();
		entry_finish(cache, e, E_FAILED);
		free(fa->host);
		free(fa->req);
		free(fa);
		return -1;
	}
	pthread_detach(tid);
	return 0;
}