#include "common.h"
#include "cache.h"
#include <sys/socket.h>

#define NBUCKETS 256
#define SPACE_WAIT_TIMEOUT_SEC 2

struct cache {
	pthread_mutex_t mu;
	entry_t *buckets[NBUCKETS];
	size_t current_size;
	size_t max_size;
	int gc_requested;
	size_t gc_required;
	uint64_t access_clock;
	atomic_int shutting_down;
	pthread_cond_t space_available;
	pthread_cond_t gc_needed;
};

static unsigned hash_key(const char *s)
{
	unsigned h = 2166136261u;
	for (; *s; s++) {
		h ^= (unsigned char)*s;
		h *= 16777619u;
	}
	return h % NBUCKETS;
}

cache_t *cache_create(size_t max_size)
{
	cache_t *c = xmalloc(sizeof(*c));
	memset(c, 0, sizeof(*c));
	c->max_size = max_size;
	CHK(pthread_mutex_init(&c->mu, NULL));
	CHK(pthread_cond_init(&c->space_available, NULL));
	CHK(pthread_cond_init(&c->gc_needed, NULL));
	return c;
}

size_t cache_capacity(cache_t *c)
{
	return c ? c->max_size : 0;
}

static void free_blocks(CacheBlock *head)
{
	while (head) {
		CacheBlock *n = head->next;
		free(head);
		head = n;
	}
}

static void entry_free(entry_t *e)
{
	if (!e)
		return;
	free_blocks(e->head);
	free(e->key);
	pthread_cond_destroy(&e->cv);
	pthread_mutex_destroy(&e->mu);
	free(e);
}

void cache_shutdown(cache_t *c)
{
	if (!c)
		return;
	LOCK(&c->mu);
	atomic_store(&c->shutting_down, 1);
	CHK(pthread_cond_broadcast(&c->gc_needed));
	CHK(pthread_cond_broadcast(&c->space_available));
	for (int i = 0; i < NBUCKETS; i++) {
		for (entry_t *e = c->buckets[i]; e; e = e->hnext) {
			LOCK(&e->mu);
			CHK(pthread_cond_broadcast(&e->cv));
			UNLOCK(&e->mu);
		}
	}
	UNLOCK(&c->mu);
}

void cache_destroy(cache_t *c)
{
	if (!c)
		return;
	LOCK(&c->mu);
	for (int i = 0; i < NBUCKETS; i++) {
		entry_t *e = c->buckets[i];
		c->buckets[i] = NULL;
		while (e) {
			entry_t *n = e->hnext;
			entry_free(e);
			e = n;
		}
	}
	c->current_size = 0;
	UNLOCK(&c->mu);
	pthread_cond_destroy(&c->space_available);
	pthread_cond_destroy(&c->gc_needed);
	pthread_mutex_destroy(&c->mu);
	free(c);
}

static entry_t *entry_alloc(const char *key)
{
	entry_t *e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->key = strdup(key);
	if (!e->key) {
		free(e);
		return NULL;
	}
	e->state = E_LOADING;
	CHK(pthread_mutex_init(&e->mu, NULL));
	CHK(pthread_cond_init(&e->cv, NULL));
	return e;
}

static void cache_unlink_locked(cache_t *c, entry_t *target)
{
	entry_t **pp = &c->buckets[hash_key(target->key)];
	while (*pp && *pp != target)
		pp = &(*pp)->hnext;
	if (*pp) {
		*pp = target->hnext;
		target->hnext = NULL;
		target->in_map = 0;
	}
}

entry_t *cache_acquire(cache_t *c, const char *key, int *created)
{
	*created = 0;
	LOCK(&c->mu);
	if (atomic_load(&c->shutting_down)) {
		UNLOCK(&c->mu);
		return NULL;
	}

	unsigned h = hash_key(key);
	entry_t *e = NULL;
	for (e = c->buckets[h]; e; e = e->hnext)
		if (strcmp(e->key, key) == 0)
			break;

	if (e) {
		LOCK(&e->mu);
		if (e->state == E_COMPLETE || e->state == E_LOADING) {
			e->readers++;
					*created = 0;
			UNLOCK(&e->mu);
			UNLOCK(&c->mu);
			return e;
		}
		UNLOCK(&e->mu);
	}

	e = entry_alloc(key);
	if (!e) {
		UNLOCK(&c->mu);
		return NULL;
	}
	e->readers = 1;
	e->last_access = ++c->access_clock;
	e->writer_active = 1;
	e->in_map = 1;
	e->hnext = c->buckets[h];
	c->buckets[h] = e;
	*created = 1;
	UNLOCK(&c->mu);
	return e;
}

static int reserve_space(cache_t *c, entry_t *e, size_t len)
{
	LOCK(&c->mu);

	size_t already;
	LOCK(&e->mu);
	already = e->total_size;
	UNLOCK(&e->mu);

	if (len > c->max_size || already > c->max_size - len) {
		UNLOCK(&c->mu);
		fprintf(stderr, "response exceeds cache limit (%zu bytes): %s\n",
		        c->max_size, e->key);
		return -1;
	}

	while (c->current_size + len > c->max_size &&
	       !atomic_load(&c->shutting_down)) {
		c->gc_requested = 1;
		if (len > c->gc_required)
			c->gc_required = len;
		CHK(pthread_cond_signal(&c->gc_needed));

		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += SPACE_WAIT_TIMEOUT_SEC;
		int err = pthread_cond_timedwait(&c->space_available, &c->mu, &deadline);
		if (err != 0 && c->current_size + len > c->max_size) {
			UNLOCK(&c->mu);
			fprintf(stderr, "cannot free space for: %s\n", e->key);
			return -1;
		}
	}

	if (atomic_load(&c->shutting_down)) {
		UNLOCK(&c->mu);
		return -1;
	}
	c->current_size += len;
	UNLOCK(&c->mu);
	return 0;
}

int entry_append(cache_t *c, entry_t *e, const char *buf, size_t n)
{
	if (n == 0)
		return 0;
	if (reserve_space(c, e, n) != 0)
		return -1;

	size_t offset = 0;
	while (offset < n) {
		CacheBlock *prealloc = NULL;
		LOCK(&e->mu);
		int need_block = (e->tail == NULL || e->tail->size == BLOCK_SIZE);
		UNLOCK(&e->mu);

		if (need_block) {
			prealloc = malloc(sizeof(CacheBlock));
			if (!prealloc) {
				LOCK(&c->mu);
				c->current_size -= (n - offset);
				CHK(pthread_cond_broadcast(&c->space_available));
				UNLOCK(&c->mu);
				return -1;
			}
			prealloc->size = 0;
			prealloc->next = NULL;
		}

		LOCK(&e->mu);
		if (e->tail == NULL || e->tail->size == BLOCK_SIZE) {
			if (!prealloc) {
				UNLOCK(&e->mu);
				continue;
			}
			if (e->tail == NULL)
				e->head = prealloc;
			else
				e->tail->next = prealloc;
			e->tail = prealloc;
			prealloc = NULL;
		}

		size_t space = BLOCK_SIZE - e->tail->size;
		size_t to_copy = (n - offset < space) ? (n - offset) : space;
		memcpy(e->tail->data + e->tail->size, buf + offset, to_copy);
		e->tail->size += to_copy;
		e->total_size += to_copy;
		offset += to_copy;
		CHK(pthread_cond_broadcast(&e->cv));
		UNLOCK(&e->mu);

		free(prealloc);
	}
	return 0;
}

static int entry_unused_locked(cache_t *c, entry_t *e)
{
	if (e->readers != 0 || e->writer_active)
		return 0;

	int destroy = (e->state != E_COMPLETE);
	if (destroy) {
		if (e->in_map)
			cache_unlink_locked(c, e);
		c->current_size -= e->total_size;
		CHK(pthread_cond_broadcast(&c->space_available));
	}
	return destroy;
}

void entry_finish(cache_t *c, entry_t *e, estate_t final_state)
{
	if (!e)
		return;

	LOCK(&c->mu);
	LOCK(&e->mu);

	e->state = final_state;
	e->writer_active = 0;
	CHK(pthread_cond_broadcast(&e->cv));
	if (e->readers == 0) {
		c->gc_requested = 1;
		CHK(pthread_cond_signal(&c->gc_needed));
	}

	if (final_state != E_COMPLETE && e->in_map)
		cache_unlink_locked(c, e);

	int destroy = entry_unused_locked(c, e);
	UNLOCK(&e->mu);
	UNLOCK(&c->mu);

	if (destroy)
		entry_free(e);
}

void entry_release(cache_t *c, entry_t *e)
{
	if (!e)
		return;

	LOCK(&c->mu);
	LOCK(&e->mu);

	e->readers--;
	if (e->readers == 0) {
		c->gc_requested = 1;
		CHK(pthread_cond_signal(&c->gc_needed));
	}
	int destroy = entry_unused_locked(c, e);
	UNLOCK(&e->mu);
	UNLOCK(&c->mu);

	if (destroy)
		entry_free(e);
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

int entry_stream_to_fd(entry_t *e, int fd)
{
	CacheBlock *curr = NULL;
	size_t block_off = 0;

	for (;;) {
		char tmp[IO_BUF];
		size_t n = 0;
		int done = 0;
		int failed = 0;

		LOCK(&e->mu);

		if (curr == NULL)
			curr = e->head;

		for (;;) {
			if (atomic_load(&g_stop)) {
				failed = 1;
				break;
			}
			if (e->state == E_FAILED) {
				failed = 1;
				break;
			}

			while (curr != NULL && block_off >= curr->size) {
				if (curr->next == NULL)
					break;
				curr = curr->next;
				block_off = 0;
			}

			if (curr != NULL && block_off < curr->size) {
				size_t avail = curr->size - block_off;
				n = avail > sizeof(tmp) ? sizeof(tmp) : avail;
				memcpy(tmp, curr->data + block_off, n);
				block_off += n;
				break;
			}

			if (e->state == E_COMPLETE || e->state == E_NON_CACHEABLE) {
				done = 1;
				break;
			}

			CHK(pthread_cond_wait(&e->cv, &e->mu));
			if (curr == NULL)
				curr = e->head;
		}

		UNLOCK(&e->mu);

		if (failed)
			return -1;
		if (done)
			return 0;
		if (n > 0 && send_all(fd, tmp, n) != 0)
			return -1;
	}
}

void *gc_thread(void *arg)
{
	cache_t *c = arg;
	LOCK(&c->mu);
	for (;;) {
		while (!c->gc_requested && !atomic_load(&c->shutting_down))
			CHK(pthread_cond_wait(&c->gc_needed, &c->mu));
		if (atomic_load(&c->shutting_down))
			break;

		if (c->current_size + c->gc_required <= c->max_size) {
			c->gc_requested = 0;
			c->gc_required = 0;
			continue;
		}

		entry_t *victim = NULL;
		uint64_t oldest = 0;
		for (int i = 0; i < NBUCKETS; i++) {
			for (entry_t *e = c->buckets[i]; e; e = e->hnext) {
				LOCK(&e->mu);
				if (e->state == E_COMPLETE && e->readers == 0 && !e->writer_active &&
				    (!victim || e->last_access < oldest)) {
					victim = e;
					oldest = e->last_access;
				}
				UNLOCK(&e->mu);
			}
		}

		if (!victim) {
			c->gc_requested = 0;
			continue;
		}

		cache_unlink_locked(c, victim);
		c->current_size -= victim->total_size;
		CHK(pthread_cond_broadcast(&c->space_available));
		UNLOCK(&c->mu);
		entry_free(victim);
		LOCK(&c->mu);
	}
	UNLOCK(&c->mu);
	return NULL;
}