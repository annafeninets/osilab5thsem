#include "common.h"
#include "cache.h"
#include "http.h"
#include <netdb.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <poll.h>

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

	int rc = getaddrinfo(host, port, &hints, &res);
	if (rc != 0) {
		fprintf(stderr, "getaddrinfo(%s): %s\n", host, gai_strerror(rc));
		return -1;
	}

	int fd = -1;
	for (ai = res; ai; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
			break;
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

void *fetcher_main(void *arg)
{
	fetch_arg_t *fa = arg;
	entry_t *e = fa->e;
	cache_t *c = fa->cache;

	int fd = connect_origin(fa->host, fa->port);
	if (fd < 0) {
		entry_fail(e, 502, "cannot connect to origin");
		goto done;
	}

	if (send_all(fd, fa->req, fa->req_len) != 0) {
		entry_fail(e, 502, "failed to send request to origin");
		goto close_fd;
	}

	/* читаем заголовки */
	char hb[HDR_MAX];
	size_t hl = 0;
	char *hend = NULL;
	while (!hend) {
		if (hl == sizeof(hb)) {
			entry_fail(e, 502, "response headers too large");
			goto close_fd;
		}
		ssize_t n = recv(fd, hb + hl, sizeof(hb) - hl, 0);
		if (n > 0) {
			size_t from = hl >= 3 ? hl - 3 : 0;
			hl += (size_t)n;
			hend = memmem(hb + from, hl - from, "\r\n\r\n", 4);
			continue;
		}
		if (n == 0) {
			entry_fail(e, 502, "origin closed before full headers");
			goto close_fd;
		}
		if (errno == EINTR)
			continue;
		entry_fail(e, 502, "recv error from origin");
		goto close_fd;
	}

	size_t head_len = (size_t)(hend - hb) + 4;
	response_t rs;
	const char *why = "";
	if (http_parse_response(hb, head_len, &rs, &why) != 0) {
		entry_fail(e, 502, "invalid response from origin");
		goto close_fd;
	}

	/* отдаём заголовки клиентам — они могут начать читать */
	entry_set_headers(e, rs.head, rs.head_len);
	rs.head = NULL; /* ownership moved */
	int has_cl = rs.has_cl;
	unsigned long long remaining = rs.cl;
	int no_body = (rs.status == 204 || rs.status == 304 || rs.status < 200);
	response_free(&rs);

	if (no_body) {
		entry_finish(e);
		goto close_fd;
	}

	/* тело: сначала то, что уже пришло вместе с заголовками */
	char buf[IO_BUF];
	size_t have = hl - head_len;
	const char *src = hb + head_len;

	for (;;) {
		size_t n = have;
		if (has_cl && n > remaining)
			n = (size_t)remaining;
		if (n > 0) {
			if (entry_append(e, src, n) != 0) {
				entry_fail(e, 500, "out of memory");
				goto close_fd;
			}
			if (has_cl)
				remaining -= n;
		}
		if (has_cl && remaining == 0) {
			entry_finish(e);
			goto close_fd;
		}

		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r > 0) {
			src = buf;
			have = (size_t)r;
			continue;
		}
		if (r == 0) {
			if (has_cl)
				entry_fail(e, 502, "origin closed before full body");
			else
				entry_finish(e); /* chunked/unknown length — EOF = конец */
			goto close_fd;
		}
		if (errno == EINTR)
			continue;
		entry_fail(e, 502, "recv error while reading body");
		goto close_fd;
	}

close_fd:
	close(fd);
done:
	entry_release(c, e); /* fetcher's ref */
	free(fa->host);
	free(fa->req);
	free(fa);
	return NULL;
}

/* запустить поток загрузки; entry уже с refs для fetcher */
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

	pthread_t tid;
	int rc = pthread_create(&tid, NULL, fetcher_main, fa);
	if (rc != 0) {
		entry_fail(e, 500, "cannot create fetcher thread");
		entry_release(cache, e);
		free(fa->host);
		free(fa->req);
		free(fa);
		return -1;
	}
	pthread_detach(tid);
	return 0;
}
