#ifndef MYTHREAD_H
#define MYTHREAD_H

#include <stdbool.h>
#include <setjmp.h>
#include <stddef.h>

typedef struct mythread {
    int task_id;

    void* (*start_routine)(void*);
    void* args;

    void* retval;

    int detached;
    volatile int cancelled;
    volatile int finished;
    int joined;

    void* stack_base;
    size_t stack_size;

    int child_tid;

    jmp_buf env;
    volatile int env_ready;

    int reaper_queued;

    struct mythread* next;
} mythread_struct;

typedef mythread_struct* mythread_t;

int  mythread_create(mythread_t* thread, void* (*start_routine)(void*), void* args);
int  mythread_join(mythread_t thread, void** retval);
int  mythread_cancel(mythread_t thread);
void mythread_testcancel(void);
int  mythread_detach(mythread_t thread);
mythread_t mythread_self(void);
void mythread_exit(void* retval) __attribute__((noreturn));

#endif