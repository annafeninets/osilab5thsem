#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>
#include <pthread.h>

typedef enum {
	E_INIT,
	E_BODY,
	E_DONE,
	E_FAILED
} estate_t;

typedef struct entry {
	char *key;
	int   refs;
	int   in_map;

	pthread_mutex_t mu;
	pthread_cond_t  cv;

	estate_t state;
	char    *head;
	size_t   head_len;
	char    *data;
	size_t   len;
	size_t   cap;

	int         err_status;
	const char *err_msg;

	struct entry *hnext;
} entry_t;

typedef struct cache cache_t;

cache_t *cache_create(void);
void     cache_destroy(cache_t *c);

entry_t *cache_acquire(cache_t *c, const char *key, int *created);
void     entry_release(cache_t *c, entry_t *e);

void entry_set_headers(entry_t *e, char *head, size_t hl);
int  entry_append(entry_t *e, const char *buf, size_t n);
void entry_finish(entry_t *e);
void entry_fail(entry_t *e, int status, const char *msg);

int entry_wait_headers(entry_t *e, const char **head, size_t *hl,
                       int *err_status, const char **err_msg);

size_t entry_read(entry_t *e, size_t *off, char *dst, size_t max);

void entry_wait(entry_t *e);

#endif