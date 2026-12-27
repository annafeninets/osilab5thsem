#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#define CACHE_BLOCK_SIZE 65536U

typedef enum {
    E_LOADING,
    E_COMPLETE,
    E_FAILED,
    E_NON_CACHEABLE
} estate_t;

typedef struct CacheBlock {
    struct CacheBlock *next;
    size_t size;
    size_t capacity;
    unsigned char data[];
} CacheBlock;

typedef struct entry {
    char *key;

    CacheBlock *head;
    CacheBlock *tail;

    size_t total_size;
    atomic_int state;
    unsigned readers;
    int writer_active;
    int in_map;
    int in_lru;
    struct entry *lru_prev;
    struct entry *lru_next;
    struct entry *hnext;
    struct entry **hprev;

    pthread_mutex_t mu;
    pthread_cond_t cv;
} entry_t;

typedef struct cache cache_t;

cache_t *cache_create(size_t max_size);
size_t cache_capacity(cache_t *c);
void cache_shutdown(cache_t *c);
void cache_destroy(cache_t *c);

entry_t *cache_acquire(cache_t *c, const char *key, int *created);
int entry_append(cache_t *c, entry_t *e, const char *buf, size_t n);
void entry_finish(cache_t *c, entry_t *e, estate_t final_state);
void entry_release(cache_t *c, entry_t *e);
int entry_stream_to_fd(entry_t *e, int fd);
void *gc_thread(void *arg);

#endif