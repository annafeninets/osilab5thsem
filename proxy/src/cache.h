#ifndef PROXY_CACHE_H
#define PROXY_CACHE_H

#include <stddef.h>
#include <pthread.h>

typedef enum {
	E_INIT,    /* создана, загрузка ещё не началась / идёт */
	E_BODY,    /* заголовки уже есть, тело дописывается */
	E_DONE,    /* полностью загружена */
	E_FAILED   /* ошибка */
} estate_t;

typedef struct entry {
	char *key;
	int   refs;           /* сколько клиентов + fetcher держат запись */
	int   in_map;

	pthread_mutex_t mu;
	pthread_cond_t  cv;   /* сигналит при появлении данных / смене состояния */

	estate_t state;
	char    *head;
	size_t   head_len;
	char    *data;        /* тело ответа (растёт) */
	size_t   len;
	size_t   cap;

	int         err_status;
	const char *err_msg;

	struct entry *hnext;
} entry_t;

typedef struct cache cache_t;

cache_t *cache_create(void);
void     cache_destroy(cache_t *c);

/*
 * Найти или создать запись.
 * *created = 1  — запись только что создана (нужно запустить fetcher)
 * *created = 0  — уже существовала / идёт загрузка
 * Возвращает entry с увеличенным refs; caller обязан вызвать entry_release.
 */
entry_t *cache_acquire(cache_t *c, const char *key, int *created);
void     entry_release(cache_t *c, entry_t *e);

void entry_set_headers(entry_t *e, char *head, size_t hl);
int  entry_append(entry_t *e, const char *buf, size_t n);  /* 0 ok, -1 OOM */
void entry_finish(entry_t *e);
void entry_fail(entry_t *e, int status, const char *msg);

/* Клиент ждёт заголовки. 0 — готовы, -1 — ошибка (err_* заполнены) */
int entry_wait_headers(entry_t *e, const char **head, size_t *hl,
                       int *err_status, const char **err_msg);

/*
 * Клиент читает тело начиная с *off.
 * Возвращает сколько байт скопировал в dst.
 * *off обновляется.
 *  0 и state==DONE  → EOF
 *  0 и state==BODY  → пока нет данных, нужно ждать (caller делает wait)
 * -1                → FAILED
 */
ssize_t entry_read(entry_t *e, size_t *off, char *dst, size_t max);

/* Ждать появления новых данных или смены состояния (под e->mu) */
void entry_wait(entry_t *e);

#endif
