#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>

/* объявлено в fetcher.c */
int start_fetcher(cache_t *cache, entry_t *e,
                  const char *host, const char *port,
                  char *req, size_t req_len);

typedef struct {
	int      fd;
	cache_t *cache;
} client_arg_t;

static void send_error(int fd, int status, const char *msg)
{
	char buf[512];
	size_t n = http_build_error(buf, sizeof(buf), status, msg);
	(void)send(fd, buf, n, MSG_NOSIGNAL);
}

static int read_request(int fd, char *buf, size_t cap, size_t *out_len)
{
	size_t len = 0;
	for (;;) {
		if (len == cap)
			return -1; /* слишком большой */
		ssize_t n = recv(fd, buf + len, cap - len, 0);
		if (n > 0) {
			size_t from = len >= 3 ? len - 3 : 0;
			len += (size_t)n;
			if (memmem(buf + from, len - from, "\r\n\r\n", 4)) {
				*out_len = len;
				return 0;
			}
			continue;
		}
		if (n == 0)
			return -1;
		if (errno == EINTR)
			continue;
		return -1;
	}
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

void *client_main(void *arg)
{
	client_arg_t *ca = arg;
	int fd = ca->fd;
	cache_t *cache = ca->cache;
	free(ca);

	char reqbuf[HDR_MAX];
	size_t reqlen = 0;
	if (read_request(fd, reqbuf, sizeof(reqbuf), &reqlen) != 0) {
		send_error(fd, 400, "cannot read request");
		close(fd);
		return NULL;
	}

	request_t req;
	const char *why = "";
	int pr = http_parse_request(reqbuf, reqlen, &req, &why);
	if (pr != 0) {
		send_error(fd, pr == -2 ? 500 : 400, why);
		close(fd);
		return NULL;
	}

	/* по заданию кэшируем; для простоты поддерживаем только GET */
	if (!req.is_get) {
		send_error(fd, 501, "only GET is supported");
		request_free(&req);
		close(fd);
		return NULL;
	}

	int created = 0;
	entry_t *e = cache_acquire(cache, req.key, &created);
	if (!e) {
		send_error(fd, 500, "out of memory");
		request_free(&req);
		close(fd);
		return NULL;
	}

	if (created) {
		size_t up_len = 0;
		char *up = http_build_upstream(&req, &up_len);
		if (!up) {
			entry_fail(e, 500, "out of memory");
			entry_release(cache, e);
			request_free(&req);
			close(fd);
			return NULL;
		}
		/* ownership of up передаётся в fetcher */
		if (start_fetcher(cache, e, req.host, req.port, up, up_len) != 0) {
			/* start_fetcher уже сделал fail + release своего ref */
			entry_release(cache, e);
			request_free(&req);
			close(fd);
			return NULL;
		}
	}

	/* ждём заголовки и отдаём клиенту */
	const char *head = NULL;
	size_t head_len = 0;
	int err_st = 0;
	const char *err_msg = NULL;
	if (entry_wait_headers(e, &head, &head_len, &err_st, &err_msg) != 0) {
		send_error(fd, err_st ? err_st : 502, err_msg ? err_msg : "upstream error");
		entry_release(cache, e);
		request_free(&req);
		close(fd);
		return NULL;
	}

	if (send_all(fd, head, head_len) != 0)
		goto out;

	/*
	 * Streaming тела: отдаём данные сразу, как только они появляются в кэше.
	 * Чтение off/len/state — под e->mu, чтобы не пропустить signal от fetcher.
	 */
	size_t off = 0;
	char buf[IO_BUF];
	for (;;) {
		size_t n = 0;
		int done = 0, failed = 0;

		LOCK(&e->mu);
		while (off >= e->len && e->state == E_BODY)
			CHK(pthread_cond_wait(&e->cv, &e->mu));

		if (e->state == E_FAILED) {
			failed = 1;
		} else if (off < e->len) {
			n = e->len - off;
			if (n > sizeof(buf))
				n = sizeof(buf);
			memcpy(buf, e->data + off, n);
			off += n;
		} else {
			/* off >= len и состояние не BODY → DONE */
			done = 1;
		}
		UNLOCK(&e->mu);

		if (failed || done)
			break;
		if (n > 0 && send_all(fd, buf, n) != 0)
			break;
	}

out:
	entry_release(cache, e);
	request_free(&req);
	close(fd);
	return NULL;
}

int start_client(cache_t *cache, int fd)
{
	client_arg_t *ca = xmalloc(sizeof(*ca));
	ca->fd = fd;
	ca->cache = cache;

	pthread_t tid;
	int rc = pthread_create(&tid, NULL, client_main, ca);
	if (rc != 0) {
		free(ca);
		return -1;
	}
	pthread_detach(tid);
	return 0;
}
