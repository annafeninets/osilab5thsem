#define _GNU_SOURCE
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "myspinlock.h"

int cas(int* addr, int expected, int desired)
{
    return __sync_val_compare_and_swap(addr, expected, desired);
}

void my_spinlock_init(my_spinlock_t* s)
{
    s->state = 0;
}

void my_spinlock_destroy(my_spinlock_t* s)
{
    s->state = 0;
}

void my_spinlock_lock(my_spinlock_t* s)
{
    while (cas(&s->state, 0, 1) != 0);
}

void my_spinlock_unlock(my_spinlock_t* s)
{
    __sync_lock_release(&s->state);
}