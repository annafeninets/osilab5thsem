#define _GNU_SOURCE
#include "mythread.h"

#include <sys/mman.h>
#include <stdio.h>
#include <sched.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <stdint.h>
#include <limits.h>
#include <time.h>

#define STACK_SIZE (4096 * 2 * 1024)
#define PAGE 4096

#define MAX_THREADS 512

static mythread_t thr_map[MAX_THREADS];
static int thr_tids[MAX_THREADS];
static volatile int map_lock = 0;

static void map_acquire(void) {
    while (__sync_lock_test_and_set(&map_lock, 1));
}
static void map_release(void) {
    __sync_lock_release(&map_lock);
}

static pid_t get_tid(void) {
    return (pid_t)syscall(SYS_gettid);
}

static int register_thread(mythread_t t) {
    pid_t tid = get_tid();
    int ok = 0;
    map_acquire();
    for (int i = 0; i < MAX_THREADS; i++) {
        if (thr_tids[i] == 0) {
            thr_tids[i] = (int)tid;
            thr_map[i] = t;
            t->task_id = (int)tid;
            ok = 1;
            break;
        }
    }
    map_release();
    return ok;
}

static void unregister_thread(mythread_t t) {
    map_acquire();
    for (int i = 0; i < MAX_THREADS; i++) {
        if (thr_map[i] == t) {
            thr_map[i] = NULL;
            thr_tids[i] = 0;
            break;
        }
    }
    map_release();
}

static volatile int reaper_lock = 0;
static void lock_acquire(volatile int* l) {
    while (__sync_lock_test_and_set(l, 1)) ;
}
static void lock_release(volatile int* l) {
    __sync_lock_release(l);
}

static mythread_t reaper_head = NULL;
static int reaper_started = 0;

static int futex_wait(volatile int* addr, int val) {
    return syscall(SYS_futex, addr, FUTEX_WAIT, val, NULL, NULL, 0);
}
static int futex_wake(volatile int* addr) {
    return syscall(SYS_futex, addr, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

static int reaper_main(void* arg) {
    (void)arg;
    for (;;) {
        lock_acquire(&reaper_lock);
        mythread_t list = reaper_head;
        reaper_head = NULL;
        lock_release(&reaper_lock);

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
    return 0;
}

static void ensure_reaper(void) {
    if (!reaper_started) {
        void* stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
        if (stack == MAP_FAILED) return;
        int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                    CLONE_THREAD | CLONE_SYSVSEM;
        int tid = clone(reaper_main, (char*)stack + STACK_SIZE, flags, NULL);
        if (tid == -1) {
            munmap(stack, STACK_SIZE);
            return;
        }
        reaper_started = 1;
    }
}

static void enqueue_for_reaper(mythread_t t) {
    lock_acquire(&reaper_lock);
    if (t->reaper_queued) {
        lock_release(&reaper_lock);
        return;
    }
    t->reaper_queued = 1;
    t->next = reaper_head;
    reaper_head = t;
    lock_release(&reaper_lock);
}

static void* create_stack(size_t* out_size) {
    void* stack = mmap(NULL, STACK_SIZE, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) return NULL;
    if (mprotect((char*)stack + PAGE, STACK_SIZE - PAGE,
                 PROT_WRITE | PROT_READ) != 0) {
        munmap(stack, STACK_SIZE);
        return NULL;
    }
    *out_size = STACK_SIZE;
    return stack;
}

static int start_routine_wrapper(void* args) {
    mythread_t thread = (mythread_t) args;

    if (!register_thread(thread)) {
        fprintf(stderr, "register_thread: MAX_THREADS (%d) exceeded\n", MAX_THREADS);
        thread->finished = 1;
        futex_wake(&thread->finished);
        if (thread->detached)
            enqueue_for_reaper(thread);
        return 0;
    }

    thread->env_ready = 1;
    if (setjmp(thread->env) == 0) {
        if (!thread->cancelled) {
            thread->retval = thread->start_routine(thread->args);
        }
    }

    thread->finished = 1;
    futex_wake(&thread->finished);

    unregister_thread(thread);

    if (thread->detached) {
        enqueue_for_reaper(thread);
    }
    return 0;
}

int mythread_create(mythread_t* thread,
                    void* (*start_routine)(void*),
                    void* args) {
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
    if (thread->task_id != 0 && thread->task_id == (int)get_tid()) {
        fprintf(stderr, "Cannot join self\n");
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
    mythread_t thread = mythread_self();
    if (!thread) return;
    if (!thread->cancelled) return;
    if (!thread->env_ready) return;
    longjmp(thread->env, 1);
}

mythread_t mythread_self(void) {
    pid_t tid = get_tid();
    mythread_t res = NULL;
    map_acquire();
    for (int i = 0; i < MAX_THREADS; i++) {
        if (thr_tids[i] == (int)tid) {
            res = thr_map[i];
            break;
        }
    }
    map_release();
    return res;
}

void mythread_exit(void* retval) {
    mythread_t thread = mythread_self();
    if (!thread) {
        _exit(0);
    }
    thread->retval = retval;
    longjmp(thread->env, 1);
}