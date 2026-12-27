#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>

#define CLIENT_HEADER_TIMEOUT_MS 10000
#define CLIENT_SOCKET_TIMEOUT_SEC 1

int start_fetcher(cache_t *cache, entry_t *e,
                  const char *host, const char *port,
                  char *req, size_t req_len);

typedef struct {
	int      fd;
	cache_t *cache;
} client_arg_t;

static void send_error(int fd, int status, const char *msg)
{
	char buf[ERROR_RESPONSE_BUFFER_SIZE];
	size_t n = http_build_error(buf, sizeof(buf), status, msg);
	if (n && proxy_send_all(fd, buf, n) != 0)
		fprintf(stderr, "client error response send failed: %s\n", strerror(errno));
}
/* 7. Возвращаем отдельный статус для каждой причины завершения
 * чтения, чтобы вызывающий код мог отличить таймаут,
 * закрытие соединения, превышение размера заголовков,
 * остановку прокси и настоящую ошибку ввода-вывода.*/
typedef enum {
	REQUEST_READ_OK = 0,
	REQUEST_READ_STOPPED,
	REQUEST_READ_TIMEOUT,
	REQUEST_READ_TOO_LARGE,
	REQUEST_READ_EOF,
	REQUEST_READ_IO_ERROR
} request_read_result_t;

static request_read_result_t read_request(int fd, char *buf, size_t cap, size_t *out_len)
{
	size_t len = 0;
	struct timespec started;
         /* 7. CLOCK_MONOTONIC используется для общего дедлайна чтения заголовков.*/
	if (clock_gettime(CLOCK_MONOTONIC, &started) != 0)
		return REQUEST_READ_IO_ERROR;
	for (;;) {
		if (atomic_load(&g_stop))
			return REQUEST_READ_STOPPED;
		struct timespec now;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			return REQUEST_READ_IO_ERROR;
		int64_t elapsed_ms = (int64_t)(now.tv_sec - started.tv_sec) * 1000 +
		                     (now.tv_nsec - started.tv_nsec) / 1000000;
		if (elapsed_ms >= CLIENT_HEADER_TIMEOUT_MS)
			return REQUEST_READ_TIMEOUT;
		if (len == cap)
			return REQUEST_READ_TOO_LARGE;
		ssize_t n = recv(fd, buf + len, cap - len, 0);
		if (n > 0) {
			size_t from = len >= 3 ? len - 3 : 0;
			len += (size_t)n;
			if (memmem(buf + from, len - from, "\r\n\r\n", 4)) {
				*out_len = len;
				return REQUEST_READ_OK;
			}
			continue;
		}
		if (n == 0)
			return REQUEST_READ_EOF;
		if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
			continue;
		return REQUEST_READ_IO_ERROR;
	}
}

static void *client_main(void *arg)
{
	client_arg_t *ca = arg;
	int fd = ca->fd;
	cache_t *cache = ca->cache;
	free(ca);
	entry_t *entry = NULL;
	request_t req;
	memset(&req, 0, sizeof(req));
	int request_parsed = 0;

	if (proxy_set_socket_timeouts(fd, CLIENT_SOCKET_TIMEOUT_SEC, CLIENT_SOCKET_TIMEOUT_SEC) != 0) {
		fprintf(stderr, "cannot configure client socket timeouts: %s\n", strerror(errno));
		goto cleanup;
	}

	char reqbuf[HDR_MAX];
	size_t reqlen = 0;
	request_read_result_t read_result = read_request(fd, reqbuf, sizeof(reqbuf), &reqlen);
	if (read_result != REQUEST_READ_OK) {
		int status = 400;
		const char *message = "client closed before completing request";
		switch (read_result) {
		case REQUEST_READ_STOPPED: status = 503; message = "proxy is shutting down"; break;
		case REQUEST_READ_TIMEOUT: status = 408; message = "request header timeout (10 seconds)"; break;
		case REQUEST_READ_TOO_LARGE: status = 431; message = "request headers exceed configured limit"; break;
		case REQUEST_READ_IO_ERROR: status = 400; message = "request read failed"; break;
		case REQUEST_READ_EOF: break;
		case REQUEST_READ_OK: break;
		}
		if (read_result == REQUEST_READ_IO_ERROR)
			fprintf(stderr, "read_request failed: %s (%s)\n", message, strerror(errno));
		else
			fprintf(stderr, "read_request failed: %s\n", message);
		if (read_result != REQUEST_READ_STOPPED && read_result != REQUEST_READ_EOF)
			send_error(fd, status, message);
		goto cleanup;
	}

	const char *why = "";
	int pr = http_parse_request(reqbuf, reqlen, &req, &why);
	if (pr != 0) {
		send_error(fd, pr == -2 ? 500 : 400, why);
		goto cleanup;
	}
	request_parsed = 1;

	if (!req.is_get) {
		send_error(fd, 501, "only GET is supported");
		goto cleanup;
	}

	int created = 0;
	entry = cache_acquire(cache, req.key, &created);
	if (!entry) {
		send_error(fd, 503, "shutting down or out of memory");
		goto cleanup;
	}

	if (created) {
		size_t up_len = 0;
		char *up = http_build_upstream(&req, &up_len);
		if (!up) {
			entry_finish(cache, entry, E_FAILED);
			send_error(fd, 500, "out of memory");
			goto cleanup;
		}
		if (start_fetcher(cache, entry, req.host, req.port, up, up_len) != 0) {
            int fetch_start_errno = errno;
            fprintf(stderr, "cannot start fetcher for %s: %s\n",
                    req.key, strerror(fetch_start_errno));
			send_error(fd, 500, "cannot start fetcher");
			goto cleanup;
		}
	}
/* 10. Проверка результата потоковой передачи ответа.
 * При ошибке сохраняем errno до логирования, чтобы не потерять
 * исходную причину. Если часть ответа уже передана клиенту, закрываем соединение через общую секцию cleanup.*/
	if (entry_stream_to_fd(entry, fd) != 0) {
		int stream_errno = errno;
		fprintf(stderr, "response stream failed for %s: %s\n",
		        req.key, strerror(stream_errno));
	}
/*6. Единая точка завершения клиентского потока.*/
cleanup:
	if (entry)
		entry_release(cache, entry);
	if (request_parsed)
		request_free(&req);
	close(fd);
	thread_finished();
	return NULL;
}

int start_client(cache_t *cache, int fd)
{
    client_arg_t *ca = malloc(sizeof(*ca));
    if (!ca) {
        errno = ENOMEM;
        return -1;
    }
    ca->fd = fd;
    ca->cache = cache;

    pthread_attr_t attr;
    int attr_initialized = 0;
    int thread_counted = 0;
    int rc = pthread_attr_init(&attr);
    if (rc != 0)
        goto fail;
    attr_initialized = 1;

    rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc != 0)
        goto fail;

    thread_started();
    thread_counted = 1;
    pthread_t tid;
    rc = pthread_create(&tid, &attr, client_main, ca);
    if (rc != 0)
        goto fail;

    int destroy_rc = pthread_attr_destroy(&attr);
    if (destroy_rc != 0)
        fprintf(stderr, "pthread_attr_destroy(client): %s\n", strerror(destroy_rc));
    return 0;

fail: {
    int saved_error = rc;
    if (thread_counted)
        thread_finished();
    if (attr_initialized) {
        int destroy_rc = pthread_attr_destroy(&attr);
        if (destroy_rc != 0)
            fprintf(stderr, "pthread_attr_destroy(client cleanup): %s\n", strerror(destroy_rc));
    }
    free(ca);
    errno = saved_error;
    return -1;
}
}