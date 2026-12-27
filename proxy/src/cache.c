#include "common.h"
#include "cache.h"
#include <sys/socket.h>
#include <poll.h>

#define CACHE_BUCKET_COUNT 4096
#define SPACE_WAIT_TIMEOUT_SEC 3
#define STREAM_WAIT_INTERVAL_MS 200

typedef struct space_waiter {
    size_t bytes_needed;
    struct space_waiter *next;
} space_waiter_t;

struct cache {
    pthread_mutex_t mu;
    entry_t *buckets[CACHE_BUCKET_COUNT];
    entry_t *lru_head;
    entry_t *lru_tail;
    size_t current_size;
    size_t max_size;
    int gc_requested;
    space_waiter_t *space_waiters;
    atomic_int shutting_down;
    pthread_cond_t space_available;
    pthread_cond_t gc_needed;
};

static unsigned hash_key(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; ++s) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h % CACHE_BUCKET_COUNT;
}

static void lru_remove_locked(cache_t *c, entry_t *e)
{
    if (!e->in_lru)
        return;
    if (e->lru_prev)
        e->lru_prev->lru_next = e->lru_next;
    else
        c->lru_head = e->lru_next;
    if (e->lru_next)
        e->lru_next->lru_prev = e->lru_prev;
    else
        c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
    e->in_lru = 0;
}

static void lru_add_mru_locked(cache_t *c, entry_t *e)
{
    if (e->in_lru)
        lru_remove_locked(c, e);
    e->lru_prev = c->lru_tail;
    e->lru_next = NULL;
    if (c->lru_tail)
        c->lru_tail->lru_next = e;
    else
        c->lru_head = e;
    c->lru_tail = e;
    e->in_lru = 1;
}


cache_t *cache_create(size_t max_size)
{
    if (max_size == 0)
        return NULL;
    cache_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->max_size = max_size;
    int err = pthread_mutex_init(&c->mu, NULL);
    if (err) {
      free(c);
      errno = err;
      return NULL;
    }
    err = pthread_cond_init(&c->space_available, NULL);
    if (err) {
        pthread_mutex_destroy(&c->mu); free(c); errno = err; return NULL;
    }
    err = pthread_cond_init(&c->gc_needed, NULL);
    if (err) {
        pthread_cond_destroy(&c->space_available);
        pthread_mutex_destroy(&c->mu); free(c); errno = err; return NULL;
    }
    atomic_init(&c->shutting_down, 0);
    return c;
}

size_t cache_capacity(cache_t *c)
{
    return c ? c->max_size : 0;
}

static void free_blocks(CacheBlock *b)
{
    while (b) {
        CacheBlock *next = b->next;
        free(b);
        b = next;
    }
}

static void entry_free(entry_t *e)
{
    if (!e) return;
    free_blocks(e->head);
    free(e->key);
    pthread_cond_destroy(&e->cv);
    pthread_mutex_destroy(&e->mu);
    free(e);
}

static void cache_unlink_locked(cache_t *c, entry_t *e)
{
    if (e->in_map && e->hprev) {
        *e->hprev = e->hnext;
        if (e->hnext)
            e->hnext->hprev = e->hprev;
        e->hnext = NULL;
        e->hprev = NULL;
        e->in_map = 0;
    }
    lru_remove_locked(c, e);
}

void cache_shutdown(cache_t *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    atomic_store(&c->shutting_down, 1);
    pthread_cond_broadcast(&c->gc_needed);
    pthread_cond_broadcast(&c->space_available);
    pthread_mutex_unlock(&c->mu);
}

void cache_destroy(cache_t *c)
{
    if (!c) return;
    entry_t *detached[CACHE_BUCKET_COUNT];
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0; i < CACHE_BUCKET_COUNT; ++i) {
        detached[i] = c->buckets[i];
        c->buckets[i] = NULL;
    }
    c->lru_head = c->lru_tail = NULL;
    c->current_size = 0;
    pthread_mutex_unlock(&c->mu);

    for (size_t i = 0; i < CACHE_BUCKET_COUNT; ++i) {
        entry_t *e = detached[i];
        while (e) {
            entry_t *next = e->hnext;
            e->in_map = e->in_lru = 0;
            e->lru_prev = e->lru_next = NULL;
            entry_free(e);
            e = next;
        }
    }
    pthread_cond_destroy(&c->space_available);
    pthread_cond_destroy(&c->gc_needed);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

static entry_t *entry_alloc(const char *key)
{
    entry_t *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->key = strdup(key);
    if (!e->key) { free(e); return NULL; }
    atomic_init(&e->state, E_LOADING);
    int err = pthread_mutex_init(&e->mu, NULL);
    if (err) { free(e->key); free(e); errno = err; return NULL; }
    err = pthread_cond_init(&e->cv, NULL);
    if (err) {
        pthread_mutex_destroy(&e->mu); free(e->key); free(e); errno = err; return NULL;
    }
    return e;
}

entry_t *cache_acquire(cache_t *c, const char *key, int *created)
{
    if (!c || !key || !created) return NULL;
    *created = 0;
    unsigned h = hash_key(key);

    pthread_mutex_lock(&c->mu);
    if (atomic_load(&c->shutting_down)) {
        pthread_mutex_unlock(&c->mu);
        return NULL;
    }
    for (entry_t *e = c->buckets[h]; e; e = e->hnext) {
        if (strcmp(e->key, key) == 0 &&
            (atomic_load(&e->state) == E_COMPLETE || atomic_load(&e->state) == E_LOADING)) {
            if (e->readers == 0) lru_remove_locked(c, e);
            e->readers++;
            pthread_mutex_unlock(&c->mu);
            return e;
        }
    }
    pthread_mutex_unlock(&c->mu);

    entry_t *candidate = entry_alloc(key);
    if (!candidate) return NULL;

    pthread_mutex_lock(&c->mu);
    if (atomic_load(&c->shutting_down)) {
        pthread_mutex_unlock(&c->mu);
        entry_free(candidate);
        return NULL;
    }
    for (entry_t *e = c->buckets[h]; e; e = e->hnext) {
        if (strcmp(e->key, key) == 0 &&
            (atomic_load(&e->state) == E_COMPLETE || atomic_load(&e->state) == E_LOADING)) {
            if (e->readers == 0) lru_remove_locked(c, e);
            e->readers++;
            pthread_mutex_unlock(&c->mu);
            entry_free(candidate);
            return e;
        }
    }

    candidate->readers = 1;
    candidate->writer_active = 1;
    candidate->in_map = 1;
    candidate->hprev = &c->buckets[h];
    candidate->hnext = c->buckets[h];
    if (candidate->hnext)
        candidate->hnext->hprev = &candidate->hnext;
    c->buckets[h] = candidate;
    *created = 1;
    pthread_mutex_unlock(&c->mu);
    return candidate;
}

static size_t smallest_space_request_locked(const cache_t *c)
{
    size_t smallest = SIZE_MAX;
    for (const space_waiter_t *w = c->space_waiters; w; w = w->next) {
        if (w->bytes_needed < smallest)
            smallest = w->bytes_needed;
    }
    return smallest;
}

static void remove_space_waiter_locked(cache_t *c, space_waiter_t *waiter)
{
    space_waiter_t **link = &c->space_waiters;
    while (*link && *link != waiter)
        link = &(*link)->next;
    if (*link == waiter)
        *link = waiter->next;
    waiter->next = NULL;

    c->gc_requested = (c->space_waiters != NULL);
    pthread_cond_broadcast(&c->space_available);
    if (c->gc_requested)
        pthread_cond_signal(&c->gc_needed);
}

static int reserve_space(cache_t *c, entry_t *e, size_t n)
{
    pthread_mutex_lock(&c->mu);
    if (n > c->max_size) {
        pthread_mutex_unlock(&c->mu);
        fprintf(stderr, "response chunk exceeds cache limit (%zu bytes): %s\n", c->max_size, e->key);
        errno = EFBIG;
        return -1;
    }

    if (n <= c->max_size - c->current_size) {
        c->current_size += n;
        pthread_mutex_unlock(&c->mu);
        return 0;
    }

    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        int saved_errno = errno;
        pthread_mutex_unlock(&c->mu);
        errno = saved_errno;
        return -1;
    }
    deadline.tv_sec += SPACE_WAIT_TIMEOUT_SEC;

    space_waiter_t waiter = { .bytes_needed = n, .next = c->space_waiters };
    c->space_waiters = &waiter;
    c->gc_requested = 1;
    pthread_cond_signal(&c->gc_needed);

    for (;;) {
        if (atomic_load(&c->shutting_down)) {
            remove_space_waiter_locked(c, &waiter);
            pthread_mutex_unlock(&c->mu);
            errno = ECANCELED;
            return -1;
        }

        if (n <= c->max_size - c->current_size) {
            remove_space_waiter_locked(c, &waiter);
            c->current_size += n;
            pthread_mutex_unlock(&c->mu);
            return 0;
        }

        int err = pthread_cond_timedwait(&c->space_available, &c->mu, &deadline);
        if (err == ETIMEDOUT && n > c->max_size - c->current_size) {
            remove_space_waiter_locked(c, &waiter);
            pthread_mutex_unlock(&c->mu);
            fprintf(stderr, "cache is full and no completed idle entry can be evicted: %s\n", e->key);
            errno = ETIMEDOUT;
            return -1;
        }
        if (err != 0 && err != ETIMEDOUT) {
            remove_space_waiter_locked(c, &waiter);
            pthread_mutex_unlock(&c->mu);
            errno = err;
            return -1;
        }
    }
}

int entry_append(cache_t *c, entry_t *e, const char *buf, size_t n)
{
    if (!n) return 0;
    if (!c || !e || !buf || reserve_space(c, e, n) != 0)
        return -1;

    size_t off = 0;
    while (off < n) {
        CacheBlock *target = NULL;
        size_t target_off = 0;
        size_t take = 0;
        CacheBlock *prealloc = NULL;

        pthread_mutex_lock(&e->mu);
        size_t free_space = e->tail ? e->tail->capacity - e->tail->size : 0;
        if (free_space != 0) {
            target = e->tail;
            target_off = target->size;
            take = n - off;
            if (take > free_space) take = free_space;
            pthread_mutex_unlock(&e->mu);
        } else {
            pthread_mutex_unlock(&e->mu);

            size_t cap = n - off;
            if (cap > CACHE_BLOCK_SIZE) cap = CACHE_BLOCK_SIZE;
            size_t allocation_size = sizeof(*prealloc) + cap;
            prealloc = malloc(allocation_size);
            if (!prealloc) {
                int alloc_errno = errno ? errno : ENOMEM;
                pthread_mutex_lock(&c->mu);
                e->total_size += off;
                c->current_size -= n - off;
                pthread_cond_broadcast(&c->space_available);
                if (c->space_waiters) {
                    c->gc_requested = 1;
                    pthread_cond_signal(&c->gc_needed);
                }
                pthread_mutex_unlock(&c->mu);
                fprintf(stderr,
                        "cache block allocation failed: key=%s requested=%zu bytes: %s\n",
                        e->key, allocation_size, strerror(alloc_errno));
                errno = alloc_errno;
                return -1;
            }
            prealloc->next = NULL;
            prealloc->size = 0;
            prealloc->capacity = cap;

            pthread_mutex_lock(&e->mu);
            if (e->tail) e->tail->next = prealloc;
            else e->head = prealloc;
            e->tail = prealloc;
            target = prealloc;
            target_off = 0;
            take = n - off;
            if (take > cap) take = cap;
            pthread_mutex_unlock(&e->mu);
        }

        memcpy(target->data + target_off, buf + off, take);

        pthread_mutex_lock(&e->mu);
        target->size = target_off + take;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->mu);
        off += take;
    }

    pthread_mutex_lock(&c->mu);
    e->total_size += n;
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static int entry_should_free_locked(entry_t *e)
{
    return e->readers == 0 && !e->writer_active && atomic_load(&e->state) != E_COMPLETE;
}

void entry_finish(cache_t *c, entry_t *e, estate_t final_state)
{
    if (!c || !e) return;
    pthread_mutex_lock(&e->mu);
    atomic_store(&e->state, final_state);
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->mu);

    pthread_mutex_lock(&c->mu);
    e->writer_active = 0;
    if (final_state != E_COMPLETE && e->in_map)
        cache_unlink_locked(c, e);
    if (final_state == E_COMPLETE && e->readers == 0)
        lru_add_mru_locked(c, e);
    int destroy = entry_should_free_locked(e);
    if (destroy) {
        if (e->in_map) cache_unlink_locked(c, e);
        if (e->total_size <= c->current_size) c->current_size -= e->total_size;
        else c->current_size = 0;
        pthread_cond_broadcast(&c->space_available);
    }
    if (c->space_waiters) {
        c->gc_requested = 1;
        pthread_cond_signal(&c->gc_needed);
    }
    pthread_mutex_unlock(&c->mu);
    if (destroy) entry_free(e);
}

void entry_release(cache_t *c, entry_t *e)
{
    if (!c || !e) return;
    pthread_mutex_lock(&c->mu);
    if (e->readers > 0) e->readers--;
    if (e->readers == 0 && !e->writer_active && atomic_load(&e->state) == E_COMPLETE)
        lru_add_mru_locked(c, e);
    int destroy = entry_should_free_locked(e);
    if (destroy) {
        if (e->in_map) cache_unlink_locked(c, e);
        if (e->total_size <= c->current_size) c->current_size -= e->total_size;
        else c->current_size = 0;
        pthread_cond_broadcast(&c->space_available);
    }
    if (e->readers == 0 && c->space_waiters) {
        c->gc_requested = 1;
        pthread_cond_signal(&c->gc_needed);
    }
    pthread_mutex_unlock(&c->mu);
    if (destroy) entry_free(e);
}


int entry_stream_to_fd(entry_t *e, int fd)
{
    CacheBlock *curr = NULL;
    size_t block_off = 0;
    for (;;) {
        unsigned char tmp[IO_BUF];
        size_t n = 0;
        const unsigned char *src = NULL;
        int done = 0;
        pthread_mutex_lock(&e->mu);
        if (!curr) curr = e->head;
        while (curr && block_off >= curr->size) {
            if (!curr->next) break;
            curr = curr->next;
            block_off = 0;
        }
        if (curr && block_off < curr->size) {
            n = curr->size - block_off;
            if (n > sizeof(tmp)) n = sizeof(tmp);
            src = curr->data + block_off;
            block_off += n;
        } else if (atomic_load(&e->state) == E_COMPLETE || atomic_load(&e->state) == E_NON_CACHEABLE) {
            done = 1;
        } else if (atomic_load(&e->state) == E_FAILED || atomic_load(&g_stop)) {
            int stopped = atomic_load(&g_stop);
            pthread_mutex_unlock(&e->mu);
            errno = stopped ? ECANCELED : EIO;
            return -1;
        } else {
            struct timespec ts;
            if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
                pthread_mutex_unlock(&e->mu);
                return -1;
            }
            ts.tv_nsec += STREAM_WAIT_INTERVAL_MS * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            int wait_err = pthread_cond_timedwait(&e->cv, &e->mu, &ts);
            if (wait_err != 0 && wait_err != ETIMEDOUT) {
                pthread_mutex_unlock(&e->mu);
                errno = wait_err;
                return -1;
            }
        }
        pthread_mutex_unlock(&e->mu);
        if (done) return 0;
        if (n) {
          /* 11. Копирование и отправка выполняются после снятия блокировки, чтобы медленный клиент */
            memcpy(tmp, src, n);
            if (proxy_send_all(fd, tmp, n) != 0) return -1;
        }
    }
}

void *gc_thread(void *arg)
{
    cache_t *c = arg;
    pthread_mutex_lock(&c->mu);
    for (;;) {
        while (!c->gc_requested && !atomic_load(&c->shutting_down))
            pthread_cond_wait(&c->gc_needed, &c->mu);
        if (atomic_load(&c->shutting_down)) break;

        while (c->space_waiters &&
               smallest_space_request_locked(c) > c->max_size - c->current_size) {
            entry_t *victim = c->lru_head;
            if (!victim) break;
            lru_remove_locked(c, victim);
            cache_unlink_locked(c, victim);
            if (victim->total_size <= c->current_size) c->current_size -= victim->total_size;
            else c->current_size = 0;
            pthread_cond_broadcast(&c->space_available);
            pthread_mutex_unlock(&c->mu);
            entry_free(victim);
            pthread_mutex_lock(&c->mu);
        }
        c->gc_requested = 0;
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}