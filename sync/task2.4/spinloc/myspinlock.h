#pragma once

int cas(int *addr, int expected, int desired);

typedef struct { int state; } my_spinlock_t;

void my_spinlock_init(my_spinlock_t *s);
void my_spinlock_destroy(my_spinlock_t *s);
void my_spinlock_lock(my_spinlock_t *s);
void my_spinlock_unlock(my_spinlock_t *s);