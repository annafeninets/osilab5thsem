#pragma once

int cas(int *addr, int expected, int desired);

typedef struct { int state; } my_mutex_t;

void my_mutex_init(my_mutex_t *m);
void my_mutex_destroy(my_mutex_t *m);
void my_mutex_lock(my_mutex_t *m);
void my_mutex_unlock(my_mutex_t *m);