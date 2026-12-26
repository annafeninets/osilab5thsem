#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#define BLOCK_SIZE 65536

typedef enum {
	E_LOADING,
	E_COMPLETE,
	E_FAILED,
	E_NON_CACHEABLE
} estate_t;

typedef struct CacheBlock {
	char data[BLOCK_SIZE];
	size_t size;
	struct CacheBlock *next;
} CacheBlock;

typedef struct entry {
	char *key;

	CacheBlock *head;
	CacheBlock *tail;
	size_t total_size;

	estate_t state;
	uint64_t last_access;

	int readers;
	int writer_active;
	int in_map;

	pthread_mutex_t mu;
	pthread_cond_t  cv;

	struct entry *hnext;
} entry_t;

typedef struct cache cache_t;

cache_t *cache_create(size_t max_size);
size_t   cache_capacity(cache_t *c);
void     cache_shutdown(cache_t *c);
void     cache_destroy(cache_t *c);

entry_t *cache_acquire(cache_t *c, const char *key, int *created);

int  entry_append(cache_t *c, entry_t *e, const char *buf, size_t n);

void entry_finish(cache_t *c, entry_t *e, estate_t final_state);

void entry_release(cache_t *c, entry_t *e);

int entry_stream_to_fd(entry_t *e, int fd);

void *gc_thread(void *arg);

#endif