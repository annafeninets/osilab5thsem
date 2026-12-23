#ifndef OS_MY_SPINLOCK_H
#define OS_MY_SPINLOCK_H

#include <stdatomic.h>

typedef atomic_int my_spinlock_t;

void my_spinlock_init(my_spinlock_t *s);
void my_spinlock_lock(my_spinlock_t *s);
void my_spinlock_unlock(my_spinlock_t *s);

#endif