#include "common.h"
#include "cache.h"

#define NBUCKETS 256

struct cache {
	pthread_mutex_t mu;
	entry_t *buckets[NBUCKETS];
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

cache_t *cache_create(void)
{
	cache_t *c = xmalloc(sizeof(*c));
	memset(c, 0, sizeof(*c));
	CHK(pthread_mutex_init(&c->mu, NULL));
	return c;
}

static void entry_free(entry_t *e)
{
	free(e->key);
	free(e->head);
	free(e->data);
	pthread_cond_destroy(&e->cv);
	pthread_mutex_destroy(&e->mu);
	free(e);
}

void cache_destroy(cache_t *c)
{
	if (!c)
		return;
	for (int i = 0; i < NBUCKETS; i++) {
		entry_t *e = c->buckets[i];
		while (e) {
			entry_t *n = e->hnext;
			entry_free(e);
			e = n;
		}
	}
	pthread_mutex_destroy(&c->mu);
	free(c);
}

static entry_t *entry_alloc(const char *key)
{
	entry_t *e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->key = xstrdup(key);
	e->state = E_INIT;
	CHK(pthread_mutex_init(&e->mu, NULL));
	CHK(pthread_cond_init(&e->cv, NULL));
	return e;
}

entry_t *cache_acquire(cache_t *c, const char *key, int *created)
{
	*created = 0;
	LOCK(&c->mu);

	entry_t *e = NULL;
	for (e = c->buckets[hash_key(key)]; e; e = e->hnext)
		if (strcmp(e->key, key) == 0)
			break;

	if (e) {
		e->refs++;
	} else {
		e = entry_alloc(key);
		if (!e) {
			UNLOCK(&c->mu);
			return NULL;
		}
		/* refs = 1 (client) + 1 (fetcher, которого сейчас запустят) */
		e->refs = 2;
		*created = 1;
		unsigned h = hash_key(key);
		e->hnext = c->buckets[h];
		c->buckets[h] = e;
		e->in_map = 1;
	}

	UNLOCK(&c->mu);
	return e;
}

void entry_release(cache_t *c, entry_t *e)
{
	LOCK(&c->mu);
	e->refs--;
	if (e->refs == 0) {
		/* убираем из хэш-таблицы и освобождаем */
		if (e->in_map) {
			entry_t **pp = &c->buckets[hash_key(e->key)];
			while (*pp && *pp != e)
				pp = &(*pp)->hnext;
			if (*pp)
				*pp = e->hnext;
			e->in_map = 0;
		}
		UNLOCK(&c->mu);
		entry_free(e);
		return;
	}
	UNLOCK(&c->mu);
}

void entry_set_headers(entry_t *e, char *head, size_t hl)
{
	LOCK(&e->mu);
	e->head = head;
	e->head_len = hl;
	e->state = E_BODY;
	CHK(pthread_cond_broadcast(&e->cv));
	UNLOCK(&e->mu);
}

int entry_append(entry_t *e, const char *buf, size_t n)
{
	LOCK(&e->mu);
	if (e->len + n > e->cap) {
		size_t ncap = e->cap ? e->cap * 2 : 4096;
		while (ncap < e->len + n)
			ncap *= 2;
		char *nd = realloc(e->data, ncap);
		if (!nd) {
			UNLOCK(&e->mu);
			return -1;
		}
		e->data = nd;
		e->cap = ncap;
	}
	memcpy(e->data + e->len, buf, n);
	e->len += n;
	CHK(pthread_cond_broadcast(&e->cv));
	UNLOCK(&e->mu);
	return 0;
}

void entry_finish(entry_t *e)
{
	LOCK(&e->mu);
	e->state = E_DONE;
	CHK(pthread_cond_broadcast(&e->cv));
	UNLOCK(&e->mu);
}

void entry_fail(entry_t *e, int status, const char *msg)
{
	LOCK(&e->mu);
	e->state = E_FAILED;
	e->err_status = status;
	e->err_msg = msg;
	CHK(pthread_cond_broadcast(&e->cv));
	UNLOCK(&e->mu);
}

int entry_wait_headers(entry_t *e, const char **head, size_t *hl,
                       int *err_status, const char **err_msg)
{
	LOCK(&e->mu);
	while (e->state == E_INIT)
		CHK(pthread_cond_wait(&e->cv, &e->mu));

	if (e->state == E_FAILED) {
		*err_status = e->err_status;
		*err_msg = e->err_msg;
		UNLOCK(&e->mu);
		return -1;
	}
	*head = e->head;
	*hl = e->head_len;
	UNLOCK(&e->mu);
	return 0;
}

ssize_t entry_read(entry_t *e, size_t *off, char *dst, size_t max)
{
	LOCK(&e->mu);
	if (e->state == E_FAILED) {
		UNLOCK(&e->mu);
		return -1;
	}
	if (*off < e->len) {
		size_t n = e->len - *off;
		if (n > max)
			n = max;
		memcpy(dst, e->data + *off, n);
		*off += n;
		UNLOCK(&e->mu);
		return (ssize_t)n;
	}
	/* данных пока нет */
	if (e->state == E_DONE) {
		UNLOCK(&e->mu);
		return 0; /* EOF */
	}
	UNLOCK(&e->mu);
	return 0; /* ждать */
}

void entry_wait(entry_t *e)
{
	LOCK(&e->mu);
	CHK(pthread_cond_wait(&e->cv, &e->mu));
	UNLOCK(&e->mu);
}
