#define _GNU_SOURCE
#include "../src/common.h"
#include "../src/cache.h"
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <poll.h>

atomic_int g_stop = 0;

/* Link this test with --wrap=malloc to deterministically exercise block OOM. */
extern void *__real_malloc(size_t size);
static atomic_int fail_malloc_countdown = -1;

void *__wrap_malloc(size_t size)
{
    int remaining = atomic_load(&fail_malloc_countdown);
    if (remaining >= 0) {
        if (remaining == 0) {
            atomic_store(&fail_malloc_countdown, -1);
            errno = ENOMEM;
            return NULL;
        }
        atomic_fetch_sub(&fail_malloc_countdown, 1);
    }
    return __real_malloc(size);
}

static int tests_run;
static int tests_failed;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s (errno=%d: %s)\n", \
                __FILE__, __LINE__, #expr, errno, strerror(errno)); \
        tests_failed++; \
        return; \
    } \
} while (0)

#define TEST(fn) do { \
    tests_run++; \
    fprintf(stderr, "[TEST] %s\n", #fn); \
    fn(); \
} while (0)

static entry_t *make_complete(cache_t *c, const char *key, const char *data)
{
    int created = 0;
    entry_t *e = cache_acquire(c, key, &created);
    if (!e || !created) return NULL;
    if (entry_append(c, e, data, strlen(data)) != 0) {
        entry_finish(c, e, E_FAILED);
        entry_release(c, e);
        return NULL;
    }
    entry_finish(c, e, E_COMPLETE);
    entry_release(c, e);
    return e;
}

static int read_exact(int fd, char *buf, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r > 0) off += (size_t)r;
        else if (r < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

static void test_keeps_completed_entry_without_readers(void)
{
    cache_t *c = cache_create(1024);
    CHECK(c != NULL);
    CHECK(make_complete(c, "key", "persistent-payload") != NULL);

    int created = 1;
    entry_t *e = cache_acquire(c, "key", &created);
    CHECK(e != NULL);
    CHECK(created == 0);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(entry_stream_to_fd(e, sv[0]) == 0);
    char got[32] = {0};
    CHECK(read_exact(sv[1], got, strlen("persistent-payload")) == 0);
    CHECK(memcmp(got, "persistent-payload", strlen("persistent-payload")) == 0);
    close(sv[0]); close(sv[1]);
    entry_release(c, e);
    cache_destroy(c);
}

static void test_concurrent_same_key_uses_one_loading_entry(void)
{
    cache_t *c = cache_create(1024);
    CHECK(c != NULL);
    int first_created = 0;
    entry_t *first = cache_acquire(c, "same-url", &first_created);
    CHECK(first != NULL && first_created == 1);

    int second_created = 1;
    entry_t *second = cache_acquire(c, "same-url", &second_created);
    CHECK(second == first);
    CHECK(second_created == 0);
    CHECK(entry_append(c, first, "shared", 6) == 0);
    entry_finish(c, first, E_COMPLETE);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(entry_stream_to_fd(second, sv[0]) == 0);
    char got[6];
    CHECK(read_exact(sv[1], got, sizeof(got)) == 0);
    CHECK(memcmp(got, "shared", 6) == 0);
    close(sv[0]); close(sv[1]);
    entry_release(c, second);
    entry_release(c, first);
    cache_destroy(c);
}

static void test_does_not_evict_when_space_is_available(void)
{
    cache_t *c = cache_create(128);
    CHECK(c != NULL);
    CHECK(make_complete(c, "first", "11111111") != NULL);
    CHECK(make_complete(c, "second", "22222222") != NULL);
    CHECK(make_complete(c, "third", "33333333") != NULL);

    int created = 1;
    entry_t *a = cache_acquire(c, "first", &created);
    CHECK(a != NULL && created == 0);
    entry_release(c, a);
    entry_t *b = cache_acquire(c, "second", &created);
    CHECK(b != NULL && created == 0);
    entry_release(c, b);
    entry_t *d = cache_acquire(c, "third", &created);
    CHECK(d != NULL && created == 0);
    entry_release(c, d);
    cache_destroy(c);
}

static void test_lru_evicts_oldest_idle_completed_entry(void)
{
    cache_t *c = cache_create(8);
    CHECK(c != NULL);
    CHECK(make_complete(c, "A", "aaaa") != NULL);
    CHECK(make_complete(c, "B", "bbbb") != NULL);

    int created = 1;
    entry_t *a = cache_acquire(c, "A", &created);
    CHECK(a != NULL && created == 0);
    entry_release(c, a); /* A is now most recently used. */

    pthread_t gc;
    CHECK(pthread_create(&gc, NULL, gc_thread, c) == 0);
    int made = 0;
    entry_t *cc = cache_acquire(c, "C", &made);
    CHECK(cc != NULL && made == 1);
    CHECK(entry_append(c, cc, "cccc", 4) == 0);
    entry_finish(c, cc, E_COMPLETE);
    entry_release(c, cc);

    a = cache_acquire(c, "A", &created);
    CHECK(a != NULL && created == 0);
    entry_release(c, a);
    entry_t *b = cache_acquire(c, "B", &created);
    CHECK(b != NULL && created == 1); /* B was LRU victim. */
    entry_finish(c, b, E_FAILED);
    entry_release(c, b);

    cache_shutdown(c);
    CHECK(pthread_join(gc, NULL) == 0);
    cache_destroy(c);
}

struct stream_args { entry_t *e; int fd; int result; };
static void *stream_worker(void *p)
{
    struct stream_args *a = p;
    a->result = entry_stream_to_fd(a->e, a->fd);
    return NULL;
}

static void test_streams_while_writer_is_appending(void)
{
    cache_t *c = cache_create(1024);
    CHECK(c != NULL);
    int created = 0;
    entry_t *e = cache_acquire(c, "stream", &created);
    CHECK(e != NULL && created == 1);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct stream_args args = { .e = e, .fd = sv[0], .result = -99 };
    pthread_t t;
    CHECK(pthread_create(&t, NULL, stream_worker, &args) == 0);
    CHECK(entry_append(c, e, "abc", 3) == 0);
    struct pollfd pfd = { .fd = sv[1], .events = POLLIN };
    CHECK(poll(&pfd, 1, 2000) == 1);
    char got[6];
    CHECK(read_exact(sv[1], got, 3) == 0);
    CHECK(memcmp(got, "abc", 3) == 0);
    CHECK(entry_append(c, e, "def", 3) == 0);
    entry_finish(c, e, E_COMPLETE);
    CHECK(pthread_join(t, NULL) == 0);
    CHECK(args.result == 0);
    CHECK(read_exact(sv[1], got + 3, 3) == 0);
    CHECK(memcmp(got, "abcdef", 6) == 0);
    close(sv[0]); close(sv[1]);
    entry_release(c, e);
    cache_destroy(c);
}

typedef struct {
    cache_t *cache;
    const char *key;
    const char *payload;
    int result;
} append_worker_args_t;

static void *append_worker(void *arg)
{
    append_worker_args_t *a = arg;
    int created = 0;
    entry_t *e = cache_acquire(a->cache, a->key, &created);
    if (!e || !created) {
        a->result = -1;
        return NULL;
    }
    a->result = entry_append(a->cache, e, a->payload, 4);
    entry_finish(a->cache, e, a->result == 0 ? E_COMPLETE : E_FAILED);
    entry_release(a->cache, e);
    return NULL;
}

static void test_multiple_space_waiters_make_progress(void)
{
    cache_t *c = cache_create(8);
    CHECK(c != NULL);
    CHECK(make_complete(c, "old-A", "aaaa") != NULL);
    CHECK(make_complete(c, "old-B", "bbbb") != NULL);

    pthread_t gc;
    CHECK(pthread_create(&gc, NULL, gc_thread, c) == 0);
    append_worker_args_t a = { .cache = c, .key = "new-C", .payload = "cccc", .result = -99 };
    append_worker_args_t b = { .cache = c, .key = "new-D", .payload = "dddd", .result = -99 };
    pthread_t ta, tb;
    CHECK(pthread_create(&ta, NULL, append_worker, &a) == 0);
    CHECK(pthread_create(&tb, NULL, append_worker, &b) == 0);
    CHECK(pthread_join(ta, NULL) == 0);
    CHECK(pthread_join(tb, NULL) == 0);
    CHECK(a.result == 0);
    CHECK(b.result == 0);

    cache_shutdown(c);
    CHECK(pthread_join(gc, NULL) == 0);
    cache_destroy(c);
}

static void test_active_reader_is_not_evicted(void)
{
    cache_t *c = cache_create(4);
    CHECK(c != NULL);
    int created = 0;
    entry_t *a = cache_acquire(c, "held", &created);
    CHECK(a && created == 1);
    CHECK(entry_append(c, a, "aaaa", 4) == 0);
    entry_finish(c, a, E_COMPLETE);
    /* Keep a's reader reference: GC must not evict it. */

    pthread_t gc;
    CHECK(pthread_create(&gc, NULL, gc_thread, c) == 0);
    entry_t *b = cache_acquire(c, "new", &created);
    CHECK(b && created == 1);
    CHECK(entry_append(c, b, "bbbb", 4) == -1);
    entry_finish(c, b, E_FAILED);
    entry_release(c, b);

    entry_release(c, a); /* It becomes eligible only now. */
    a = cache_acquire(c, "held", &created);
    CHECK(a != NULL && created == 0); /* Timed-out waiter must not cause stale eviction. */
    entry_release(c, a);
    b = cache_acquire(c, "newer", &created);
    CHECK(b && created == 1);
    CHECK(entry_append(c, b, "cccc", 4) == 0);
    entry_finish(c, b, E_COMPLETE);
    entry_release(c, b);

    cache_shutdown(c);
    CHECK(pthread_join(gc, NULL) == 0);
    cache_destroy(c);
}

static void test_block_allocation_failure_rolls_back_reserved_bytes(void)
{
    const size_t payload_size = CACHE_BLOCK_SIZE + 1024U;
    cache_t *c = cache_create(payload_size);
    CHECK(c != NULL);
    char *payload = malloc(payload_size);
    CHECK(payload != NULL);
    memset(payload, 'x', payload_size);

    int created = 0;
    entry_t *e = cache_acquire(c, "oom", &created);
    CHECK(e != NULL && created == 1);

    /* First block allocation succeeds; the second is forced to fail. */
    atomic_store(&fail_malloc_countdown, 1);
    errno = 0;
    CHECK(entry_append(c, e, payload, payload_size) == -1);
    CHECK(errno == ENOMEM);
    entry_finish(c, e, E_FAILED);
    entry_release(c, e);

    /* The failed call must not leave its unused reservation charged. */
    entry_t *retry = cache_acquire(c, "retry-after-oom", &created);
    CHECK(retry != NULL && created == 1);
    CHECK(entry_append(c, retry, payload, payload_size) == 0);
    entry_finish(c, retry, E_COMPLETE);
    entry_release(c, retry);

    cache_destroy(c);
    free(payload);
}

static void test_failed_entry_is_not_reused(void)
{
    cache_t *c = cache_create(128);
    CHECK(c != NULL);
    int created = 0;
    entry_t *e = cache_acquire(c, "retry", &created);
    CHECK(e && created == 1);
    CHECK(entry_append(c, e, "bad", 3) == 0);
    entry_finish(c, e, E_FAILED);
    entry_release(c, e);

    entry_t *again = cache_acquire(c, "retry", &created);
    CHECK(again && created == 1);
    entry_finish(c, again, E_FAILED);
    entry_release(c, again);
    cache_destroy(c);
}

static void test_shutdown_wakes_stream_waiter(void)
{
    cache_t *c = cache_create(128);
    CHECK(c != NULL);
    int created = 0;
    entry_t *e = cache_acquire(c, "waiting", &created);
    CHECK(e && created == 1);
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct stream_args args = { .e = e, .fd = sv[0], .result = -99 };
    pthread_t t;
    CHECK(pthread_create(&t, NULL, stream_worker, &args) == 0);
    atomic_store(&g_stop, 1);
    cache_shutdown(c);
    CHECK(pthread_join(t, NULL) == 0);
    CHECK(args.result == -1);
    atomic_store(&g_stop, 0);
    entry_finish(c, e, E_FAILED);
    entry_release(c, e);
    close(sv[0]); close(sv[1]);
    cache_destroy(c);
}

int main(void)
{
    TEST(test_keeps_completed_entry_without_readers);
    TEST(test_concurrent_same_key_uses_one_loading_entry);
    TEST(test_does_not_evict_when_space_is_available);
    TEST(test_lru_evicts_oldest_idle_completed_entry);
    TEST(test_streams_while_writer_is_appending);
    TEST(test_active_reader_is_not_evicted);
    TEST(test_multiple_space_waiters_make_progress);
    TEST(test_failed_entry_is_not_reused);
    TEST(test_block_allocation_failure_rolls_back_reserved_bytes);
    TEST(test_shutdown_wakes_stream_waiter);
    fprintf(stderr, "\n%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
