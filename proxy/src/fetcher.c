#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>

#define ORIGIN_CONNECT_TIMEOUT_MS 5000
#define ORIGIN_SOCKET_TIMEOUT_SEC 5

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
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int gai_err = getaddrinfo(host, port, &hints, &res);
    if (gai_err != 0) {
        fprintf(stderr, "getaddrinfo(%s:%s): %s\n", host, port, gai_strerror(gai_err));
        errno = EHOSTUNREACH;
        return -1;
    }

    struct timespec connect_started;
    if (clock_gettime(CLOCK_MONOTONIC, &connect_started) != 0) {
        int saved_errno = errno;
        freeaddrinfo(res);
        errno = saved_errno;
        return -1;
    }

    int connected_fd = -1;
    int last_error = ECONNREFUSED;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
            last_error = errno;
            break;
        }
        int64_t elapsed_ms = (int64_t)(now.tv_sec - connect_started.tv_sec) * 1000 +
            (now.tv_nsec - connect_started.tv_nsec) / 1000000;
        if (elapsed_ms >= ORIGIN_CONNECT_TIMEOUT_MS) {
            last_error = ETIMEDOUT;
            break;
        }

        int candidate_fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (candidate_fd < 0) {
            last_error = errno;
            continue;
        }

        int flags = fcntl(candidate_fd, F_GETFL, 0);
        if (flags < 0 || fcntl(candidate_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            last_error = errno;
            goto close_candidate;
        }

        int connect_result = connect(candidate_fd, ai->ai_addr, ai->ai_addrlen);
        if (connect_result < 0 && errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = candidate_fd, .events = POLLOUT };
            int poll_result;
            for (;;) {
                struct timespec now;
                if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                    last_error = errno;
                    goto close_candidate;
                }
                int64_t elapsed_ms = (int64_t)(now.tv_sec - connect_started.tv_sec) * 1000 +
                    (now.tv_nsec - connect_started.tv_nsec) / 1000000;
                int64_t remaining_ms = ORIGIN_CONNECT_TIMEOUT_MS - elapsed_ms;
                if (remaining_ms <= 0) {
                    last_error = ETIMEDOUT;
                    goto close_candidate;
                }
                pfd.revents = 0;
                poll_result = poll(&pfd, 1, (int)remaining_ms);
                if (poll_result < 0 && errno == EINTR)
                    continue;
                break;
            }
            if (poll_result == 0) {
                last_error = ETIMEDOUT;
                goto close_candidate;
            }
            if (poll_result < 0) {
                last_error = errno;
                goto close_candidate;
            }

            int socket_error = 0;
            socklen_t error_len = sizeof(socket_error);
            if (getsockopt(candidate_fd, SOL_SOCKET, SO_ERROR,
                           &socket_error, &error_len) < 0) {
                last_error = errno;
                goto close_candidate;
            }
            if (socket_error != 0) {
                last_error = socket_error;
                goto close_candidate;
            }
            connect_result = 0;
        }
        if (connect_result < 0) {
            last_error = errno;
            goto close_candidate;
        }

        if (fcntl(candidate_fd, F_SETFL, flags) < 0) {
            last_error = errno;
            goto close_candidate;
        }

        connected_fd = candidate_fd;
        break;

close_candidate:
        (void)close(candidate_fd);
    }

    freeaddrinfo(res);
    if (connected_fd < 0)
        errno = last_error;
    return connected_fd;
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
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			errno = ETIMEDOUT;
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
	if (fd < 0) {
        fprintf(stderr, "cannot connect to origin %s:%s: %s\n",
                fa->host, fa->port, strerror(errno));
		goto done;
    }
	if (proxy_set_socket_timeouts(fd, ORIGIN_SOCKET_TIMEOUT_SEC, ORIGIN_SOCKET_TIMEOUT_SEC) != 0) {
		fprintf(stderr, "cannot configure origin socket timeouts: %s\n", strerror(errno));
		goto close_fd;
	}

	if (proxy_send_all(fd, fa->req, fa->req_len) != 0)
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
		if (n == 0)
			goto close_fd;
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			fprintf(stderr, "origin response-header timeout: %s:%s\n", fa->host, fa->port);
			errno = ETIMEDOUT;
			goto close_fd;
		}
		if (n < 0)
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
		if (errno == EINTR)
			continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			fprintf(stderr, "origin response-body idle timeout: %s:%s\n", fa->host, fa->port);
			errno = ETIMEDOUT;
		}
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
    fetch_arg_t *fa = malloc(sizeof(*fa));
    if (!fa) {
        entry_finish(cache, e, E_FAILED);
        free(req);
        errno = ENOMEM;
        return -1;
    }
    memset(fa, 0, sizeof(*fa));
    fa->e = e;
    fa->cache = cache;
    fa->host = strdup(host);
    fa->req = req;
    fa->req_len = req_len;

    if (!fa->host) {
        errno = ENOMEM;
        goto fail_without_attr;
    }
    size_t port_len = strlen(port);
    if (port_len >= sizeof(fa->port)) {
        errno = EINVAL;
        goto fail_without_attr;
    }
    memcpy(fa->port, port, port_len + 1);

    pthread_attr_t attr;
    int attr_initialized = 0;
    int thread_counted = 0;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) {
        errno = rc;
        goto fail_with_attr_state;
    }
    attr_initialized = 1;

    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc != 0) {
        errno = rc;
        goto fail_with_attr_state;
    }

    thread_started();
    thread_counted = 1;
    pthread_t tid;
    rc = pthread_create(&tid, &attr, fetcher_main, fa);
    if (rc != 0) {
        errno = rc;
        goto fail_with_attr_state;
    }

    {
        int destroy_rc = pthread_attr_destroy(&attr);
        if (destroy_rc != 0)
            fprintf(stderr, "pthread_attr_destroy(fetcher): %s\n", strerror(destroy_rc));
    }
    return 0;

fail_with_attr_state: {
    int saved_error = errno;
    if (thread_counted)
        thread_finished();
    if (attr_initialized) {
        int destroy_rc = pthread_attr_destroy(&attr);
        if (destroy_rc != 0)
            fprintf(stderr, "pthread_attr_destroy(fetcher cleanup): %s\n", strerror(destroy_rc));
    }
    entry_finish(cache, e, E_FAILED);
    free(fa->host);
    free(fa->req);
    free(fa);
    errno = saved_error;
    return -1;
}

fail_without_attr: {
    int saved_error = errno;
    entry_finish(cache, e, E_FAILED);
    free(fa->host);
    free(fa->req);
    free(fa);
    errno = saved_error;
    return -1;
}
}