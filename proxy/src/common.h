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

#define HDR_MAX        16384
#define IO_BUF         65536
#define BLOCK_SIZE     65536
#define DEFAULT_PORT   80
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

static inline void *xmalloc(size_t n)
{
	void *p = malloc(n);
	if (!p) {
		fprintf(stderr, "out of memory\n");
		abort();
	}
	return p;
}

static inline char *xstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = xmalloc(n);
	memcpy(p, s, n);
	return p;
}

extern atomic_int g_stop;

void thread_started(void);
void thread_finished(void);
int  wait_for_threads(int timeout_sec);

#endif