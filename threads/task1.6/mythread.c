#define _GNU_SOURCE
#include "mythread.h"

#include <sys/mman.h>
#include <stdio.h>
#include <sched.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <stdint.h>
#include <limits.h>

#define STACK_SIZE (4096 * 2 * 1024)
#define PAGE 4096

static pthread_key_t  thread_key;
static pthread_once_t key_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t reaper_lock = PTHREAD_MUTEX_INITIALIZER;
static mythread_t       reaper_head = NULL;
static pthread_t        reaper_tid;
static int              reaper_started = 0;

static void make_key(void) {
    pthread_key_create(&thread_key, NULL);
}

static int futex_wait(volatile int* addr, int val) {
    return syscall(SYS_futex, addr, FUTEX_WAIT, val, NULL, NULL, 0);
}

static int futex_wake(volatile int* addr) {
    return syscall(SYS_futex, addr, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

static void* reaper_main(void* arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&reaper_lock);
        mythread_t list = reaper_head;
        reaper_head = NULL;
        pthread_mutex_unlock(&reaper_lock);

        while (list) {
            mythread_t next = list->next;
            while (list->child_tid != 0) {
                futex_wait(&list->child_tid, list->child_tid);
            }
            if (list->stack_base) {
                munmap(list->stack_base, list->stack_size);
            }
            free(list);
            list = next;
        }

        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void ensure_reaper(void) {
    if (!reaper_started) {
        pthread_create(&reaper_tid, NULL, reaper_main, NULL);
        pthread_detach(reaper_tid);
        reaper_started = 1;
    }
}

static void enqueue_for_reaper(mythread_t t) {
    pthread_mutex_lock(&reaper_lock);
    t->next = reaper_head;
    reaper_head = t;
    pthread_mutex_unlock(&reaper_lock);
}

static void* create_stack(size_t* out_size) {
    void* stack = mmap(NULL, STACK_SIZE, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    if (mprotect((char*)stack + PAGE, STACK_SIZE - PAGE, PROT_WRITE | PROT_READ) != 0) {
        perror("mprotect");
        munmap(stack, STACK_SIZE);
        return NULL;
    }
    *out_size = STACK_SIZE;
    return stack;
}

static int start_routine_wrapper(void* args) {
    mythread_t thread = (mythread_t) args;

    pthread_once(&key_once, make_key);
    pthread_setspecific(thread_key, thread);

    thread->env_ready = 1;
    if (setjmp(thread->env) == 0) {
        if (!thread->cancelled) {
            thread->retval = thread->start_routine(thread->args);
        }
    }

    thread->finished = 1;
    futex_wake(&thread->finished);

    if (thread->detached) {
        enqueue_for_reaper(thread);
    }
    return 0;
}

int mythread_create(mythread_t* thread,
                    void* (*start_routine)(void*),
                    void* args) {
    pthread_once(&key_once, make_key);
    ensure_reaper();

    mythread_t t = (mythread_t) calloc(1, sizeof(*t));
    if (!t) return -1;

    size_t stack_size = 0;
    void* stack_base = create_stack(&stack_size);
    if (!stack_base) { free(t); return -1; }

    t->start_routine = start_routine;
    t->args          = args;
    t->retval        = NULL;
    t->detached      = 0;
    t->cancelled     = 0;
    t->finished      = 0;
    t->joined        = 0;
    t->stack_base    = stack_base;
    t->stack_size    = stack_size;
    t->child_tid     = 0;
    t->env_ready     = 0;
    t->next          = NULL;

    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                CLONE_THREAD | CLONE_SYSVSEM |
                CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;

    int tid = clone(
        start_routine_wrapper,
        (char*)stack_base + stack_size,
        flags,
        (void*) t,
        &t->child_tid,
        NULL,
        &t->child_tid
    );

    if (tid == -1) {
        perror("clone");
        munmap(stack_base, stack_size);
        free(t);
        return -1;
    }

    *thread = t;
    return 0;
}

int mythread_join(mythread_t thread, void** retval) {
    if (thread->detached) {
        fprintf(stderr, "Cannot join detached thread\n");
        return -2;
    }
    if (thread->joined) {
        fprintf(stderr, "Thread already joined\n");
        return -2;
    }
    thread->joined = 1;

    while (!thread->finished) {
        futex_wait(&thread->finished, 0);
    }

    if (retval) *retval = thread->retval;

    if (thread->stack_base) {
        munmap(thread->stack_base, thread->stack_size);
    }
    free(thread);
    return 0;
}

int mythread_detach(mythread_t thread) {
    if (thread->detached) {
        fprintf(stderr, "Already detached\n");
        return -1;
    }
    thread->detached = 1;

    if (thread->finished) {
        enqueue_for_reaper(thread);
    }
    return 0;
}

int mythread_cancel(mythread_t thread) {
    thread->cancelled = 1;
    return 0;
}

void mythread_testcancel(void) {
    pthread_once(&key_once, make_key);
    mythread_t thread = (mythread_t) pthread_getspecific(thread_key);
    if (!thread) return;
    if (!thread->cancelled) return;
    if (!thread->env_ready) return;
    longjmp(thread->env, 1);
}

mythread_t mythread_self(void) {
    pthread_once(&key_once, make_key);
    return (mythread_t) pthread_getspecific(thread_key);
}

void mythread_exit(void* retval) {
    pthread_once(&key_once, make_key);
    mythread_t thread = (mythread_t) pthread_getspecific(thread_key);
    thread->retval = retval;
    longjmp(thread->env, 1);
}