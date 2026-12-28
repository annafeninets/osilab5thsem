#define _GNU_SOURCE
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "mymutex.h"

int cas(int* addr, int expected, int desired)
{
    return __sync_val_compare_and_swap(addr, expected, desired);
}

void my_mutex_init(my_mutex_t* m)
{
    m->state = 0;
}

void my_mutex_destroy(my_mutex_t* m)
{
    m->state = 0;
}

void my_mutex_lock(my_mutex_t* m)
{
    while (cas(&m->state, 0, 1) != 0)
        syscall(SYS_futex, &m->state, FUTEX_WAIT, 1);
}

void my_mutex_unlock(my_mutex_t* m)
{
    __sync_lock_release(&m->state);
    syscall(SYS_futex, &m->state, FUTEX_WAKE, 1);
}