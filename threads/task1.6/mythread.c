#define _GNU_SOURCE
#include <stdbool.h>
#include "mythread.h"
#include <sys/mman.h>
#include <stdio.h>
#include <sched.h>
#include <ucontext.h>
#include <unistd.h>
#include <setjmp.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <stdint.h>

#define STACK_SIZE (4096 * 2 * 1024)
#define PAGE 4096

static pthread_key_t thread_key;
static pthread_once_t key_once = PTHREAD_ONCE_INIT;

static void make_key(void) {
    pthread_key_create(&thread_key, NULL);
}

static int futex_wait(volatile int* addr, int val) {
    return syscall(SYS_futex, addr, FUTEX_WAIT, val, NULL, NULL, 0);
}

static int futex_wake(volatile int* addr) {
    return syscall(SYS_futex, addr, FUTEX_WAKE, 1, NULL, NULL, 0);
}

static void free_detached_thread(int lo, int hi) {
    uintptr_t ptr = ((uintptr_t)(unsigned int)hi << 32) | (unsigned int)lo;
    mythread_t thread = (mythread_t) ptr;

    if (thread->stack_base) {
        munmap(thread->stack_base, thread->stack_size);
    }
}

static int start_routine_wrapper(void* args) {
    mythread_t thread = (mythread_t) args;

    pthread_once(&key_once, make_key);
    pthread_setspecific(thread_key, thread);

    getcontext(&thread->before_start_routine);

    if (!thread->cancelled && !setjmp(thread->env)) {
        thread->retval = thread->start_routine(thread->args);
    }

    thread->finished = 1;
    futex_wake(&thread->finished);

    if (thread->detached) {
        ucontext_t new_context;
        getcontext(&new_context);

        char* new_stack = malloc(PAGE);
        if (!new_stack) return 0;

        new_context.uc_stack.ss_sp = new_stack;
        new_context.uc_stack.ss_size = PAGE;
        new_context.uc_stack.ss_flags = 0;
        new_context.uc_link = NULL;

        uintptr_t ptr = (uintptr_t) thread;
        int lo = (int)(ptr & 0xFFFFFFFF);
        int hi = (int)(ptr >> 32);

        makecontext(&new_context, (void (*)(void)) free_detached_thread, 2, lo, hi);
        setcontext(&new_context);
    }

    return 0;
}

static void* create_stack(size_t* out_size) {
    void* stack = mmap(NULL, STACK_SIZE, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        perror("mmap");
        return NULL;
    }
    if (mprotect(stack + PAGE, STACK_SIZE - PAGE, PROT_WRITE | PROT_READ) != 0) {
        perror("mprotect");
        munmap(stack, STACK_SIZE);
        return NULL;
    }
    *out_size = STACK_SIZE;
    return stack;
}

int mythread_create(mythread_t* thread,
                    void* (*start_routine)(void*),
                    void* args) {
    pthread_once(&key_once, make_key);

    size_t stack_size = 0;
    void* stack_base = create_stack(&stack_size);
    if (!stack_base) return -1;

    *thread = (mythread_t)((char*)stack_base + stack_size - sizeof(mythread_struct));

    (*thread)->start_routine = start_routine;
    (*thread)->args = args;
    (*thread)->retval = NULL;
    (*thread)->detached = 0;
    (*thread)->cancelled = 0;
    (*thread)->finished = 0;
    (*thread)->joined = 0;
    (*thread)->stack_base = stack_base;
    (*thread)->stack_size = stack_size;
    (*thread)->child_tid = 0;

    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                CLONE_THREAD | CLONE_SYSVSEM |
                CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;

    int tid = clone(
        start_routine_wrapper,
        (char*)stack_base + stack_size,
        flags,
        (void*) *thread,
        &(*thread)->child_tid,
        NULL,
        &(*thread)->child_tid
    );

    if (tid == -1) {
        perror("clone");
        munmap(stack_base, stack_size);
        return -1;
    }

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

    if (retval != NULL) {
        *retval = thread->retval;
    }

    munmap(thread->stack_base, thread->stack_size);
    return 0;
}

int mythread_detach(mythread_t thread) {
    if (thread->detached) {
        fprintf(stderr, "Already detached\n");
        return -1;
    }
    thread->detached = 1;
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

    setcontext(&thread->before_start_routine);
}

mythread_t mythread_self(void) {
    pthread_once(&key_once, make_key);
    return (mythread_t) pthread_getspecific(thread_key);
}

[[noreturn]] void mythread_exit(void* retval) {
    pthread_once(&key_once, make_key);
    mythread_t thread = (mythread_t) pthread_getspecific(thread_key);
    thread->retval = retval;
    longjmp(thread->env, 1);
}
