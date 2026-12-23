#include <stdatomic.h>
#include "myspinlock.h"

void my_spinlock_init(my_spinlock_t *lock) {
    atomic_store(lock, 0);
}

void my_spinlock_lock(my_spinlock_t *lock) {
    int expected = 0;
    while (!atomic_compare_exchange_weak(lock, &expected, 1)) {
        expected = 0;
    }
}

void my_spinlock_unlock(my_spinlock_t *lock) {
    atomic_store(lock, 0);
}