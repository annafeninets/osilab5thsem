#ifndef PROXY_COMMON_H
#define PROXY_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
/*
 * 3.Общие параметры прокси вынесены в именованные константы.
 */
#define HDR_MAX                    16384U
#define IO_BUF                     65536U
#define DEFAULT_PORT               80
#define TCP_PORT_MAX               UINT16_MAX
#define ERROR_RESPONSE_BUFFER_SIZE 512U
#define LISTENER_POLL_INTERVAL_MS  250
#define EMFILE_BACKOFF_MS          250
#define DEFAULT_CACHE_MB 64
#define LISTEN_BACKLOG 128
#define SHUTDOWN_TIMEOUT_SEC 15
#define MIB            (1024ULL * 1024ULL)

#define CHK(call) do { \
	int e_ = (call); \
	if (e_) { \
		fprintf(stderr, "%s:%d: %s failed: %s\n", \
			__FILE__, __LINE__, #call, strerror(e_)); \
		abort(); \
	} \
} while (0)

#define LOCK(m)   CHK(pthread_mutex_lock(m))
#define UNLOCK(m) CHK(pthread_mutex_unlock(m))
/* 5. send() не гарантирует передачу всего буфера за один вызов.
 * Продолжаем отправку с позиции после уже переданных байтов.
 * При EINTR повтор вызова, при остальных ошибках сообщаем
 * вызывающему коду о неудачной отправке.*/
static inline int proxy_send_all(int fd, const void *data, size_t len)
{
    const unsigned char *p = data;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n == 0)
            errno = EPIPE;
        return -1;
    }
    return 0;
}

static inline int proxy_set_socket_timeouts(int fd, time_t recv_seconds, time_t send_seconds)
{
    struct timeval rcv = { .tv_sec = recv_seconds, .tv_usec = 0 };
    struct timeval snd = { .tv_sec = send_seconds, .tv_usec = 0 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv, sizeof(rcv)) < 0)
        return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof(snd)) < 0)
        return -1;
    return 0;
}

extern atomic_int g_stop;

void thread_started(void);
void thread_finished(void);
int  wait_for_threads(int timeout_sec);

#endif