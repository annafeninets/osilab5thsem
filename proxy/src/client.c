#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>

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
	struct timespec started;
	clock_gettime(CLOCK_MONOTONIC, &started);
	for (;;) {
		if (atomic_load(&g_stop))
			return -1;
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - started.tv_sec >= 10)
			return -1;
		if (len == cap)
			return -1;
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
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
			continue;
		return -1;
	}
}

static void *client_main(void *arg)
{
	client_arg_t *ca = arg;
	int fd = ca->fd;
	cache_t *cache = ca->cache;
	free(ca);
	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	char reqbuf[HDR_MAX];
	size_t reqlen = 0;
	if (read_request(fd, reqbuf, sizeof(reqbuf), &reqlen) != 0) {
		send_error(fd, 400, "cannot read request");
		close(fd);
		thread_finished();
		return NULL;
	}

	request_t req;
	const char *why = "";
	int pr = http_parse_request(reqbuf, reqlen, &req, &why);
	if (pr != 0) {
		send_error(fd, pr == -2 ? 500 : 400, why);
		close(fd);
		thread_finished();
		return NULL;
	}

	if (!req.is_get) {
		send_error(fd, 501, "only GET is supported");
		request_free(&req);
		close(fd);
		thread_finished();
		return NULL;
	}

	int created = 0;
	entry_t *e = cache_acquire(cache, req.key, &created);
	if (!e) {
		send_error(fd, 503, "shutting down or out of memory");
		request_free(&req);
		close(fd);
		thread_finished();
		return NULL;
	}

	if (created) {
		size_t up_len = 0;
		char *up = http_build_upstream(&req, &up_len);
		if (!up) {
			entry_finish(cache, e, E_FAILED);
			entry_release(cache, e);
			send_error(fd, 500, "out of memory");
			request_free(&req);
			close(fd);
			thread_finished();
			return NULL;
		}
		if (start_fetcher(cache, e, req.host, req.port, up, up_len) != 0) {
			entry_release(cache, e);
			send_error(fd, 500, "cannot start fetcher");
			request_free(&req);
			close(fd);
			thread_finished();
			return NULL;
		}
	}

	(void)entry_stream_to_fd(e, fd);

	entry_release(cache, e);
	request_free(&req);
	close(fd);
	thread_finished();
	return NULL;
}

int start_client(cache_t *cache, int fd)
{
	client_arg_t *ca = xmalloc(sizeof(*ca));
	ca->fd = fd;
	ca->cache = cache;

	thread_started();
	pthread_t tid;
	int rc = pthread_create(&tid, NULL, client_main, ca);
	if (rc != 0) {
		thread_finished();
		free(ca);
		return -1;
	}
	pthread_detach(tid);
	return 0;
}