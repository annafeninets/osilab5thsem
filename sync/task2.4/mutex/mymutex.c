#define _GNU_SOURCE
#include "mymutex.h"

int futex(int *uaddr, int futex_op, int val,
          const struct timespec *timeout, int *uaddr2, int val3)
{
    return syscall(SYS_futex, uaddr, futex_op, val, timeout, uaddr2, val3);
}

static void futex_wait(atomic_int *addr, int expected)
{
    futex((int *)addr, FUTEX_WAIT, expected, NULL, NULL, 0);
}

static void futex_wake(atomic_int *addr)
{
    futex((int *)addr, FUTEX_WAKE, 1, NULL, NULL, 0);
}

void my_mutex_init(my_mutex_t *m, my_mutex_type_t type)
{
    atomic_store(&m->lock, 0);
    m->owner = 0;
    m->recursion = 0;
    m->type = type;
}

void my_mutex_lock(my_mutex_t *m)
{
    pid_t tid = get_tid();

    if (m->type == MY_MUTEX_RECURSIVE && m->owner == tid) {
        m->recursion++;
        return;
    }

    if (m->type != MY_MUTEX_RECURSIVE && m->owner == tid) {
        if (m->type == MY_MUTEX_ERRORCHECK) {
            fprintf(stderr, "my_mutex_lock: deadlock detected (tid=%d)\n", tid);
            return;
        }
        fprintf(stderr, "my_mutex_lock: deadlock (tid=%d)\n", tid);
    }

    int expected = 0;
    if (atomic_compare_exchange_strong(&m->lock, &expected, 1)) {
        m->owner = tid;
        m->recursion = 1;
        return;
    }

    for (;;) {
        expected = 0;
        if (atomic_compare_exchange_strong(&m->lock, &expected, 1)) {
            m->owner = tid;
            m->recursion = 1;
            return;
        }

        int cur = atomic_load(&m->lock);
        if (cur == 1) {
            expected = 1;
            atomic_compare_exchange_strong(&m->lock, &expected, 2);
        }
        futex_wait(&m->lock, 2);
    }
}

void my_mutex_unlock(my_mutex_t *m)
{
    pid_t tid = get_tid();

    if (m->type == MY_MUTEX_ERRORCHECK && m->owner != tid) {
        fprintf(stderr, "my_mutex_unlock: not owner (tid=%d, owner=%d)\n",
                tid, m->owner);
        return;
    }

    if (m->type == MY_MUTEX_RECURSIVE && m->owner == tid) {
        m->recursion--;
        if (m->recursion > 0)
            return;
    }

    m->owner = 0;

    int expected = 1;
    if (atomic_compare_exchange_strong(&m->lock, &expected, 0))
        return;

    atomic_store(&m->lock, 0);
    futex_wake(&m->lock);
}