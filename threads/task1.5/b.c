#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <pthread.h>
#include <sys/types.h>
#include <stdbool.h>
#include <signal.h>
#include <errno.h>

static volatile sig_atomic_t last_handler_id = 0;

void sigalrm_handler(int s) {
    (void)s;
    last_handler_id = 1;
    const char msg[] = "Caught SIGALRM (handler from thread_SIGALRM)\n";
    ssize_t r = write(STDOUT_FILENO, msg, sizeof(msg) - 1);
    (void)r;
}

void sigabrt_handler(int s) {
    (void)s;
    last_handler_id = 2;
    const char msg[] = "Caught SIGABRT (handler from thread_SIGABRT)\n";
    ssize_t r = write(STDOUT_FILENO, msg, sizeof(msg) - 1);
    (void)r;
}

void sigabrt_handler_sigusr2(int s) {
    (void)s;
    const char msg[] = "Caught SIGUSR2 (handler from thread_SIGABRT)\n";
    ssize_t r = write(STDOUT_FILENO, msg, sizeof(msg) - 1);
    (void)r;
}

void* thread_SIGALRM(void* args) {
    (void)args;

    struct sigaction act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = sigalrm_handler;
    sigemptyset(&act.sa_mask);
    act.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR1, &act, NULL) == -1) {
        printf("Failed 'sigaction()': %s\n", strerror(errno));
        pthread_exit(NULL);
    }

    printf("thread_SIGALRM: installed handler for SIGUSR1\n");

    sleep(1);

    while (true) sleep(1);
    pthread_exit(NULL);
}

void* thread_SIGABRT(void* args) {
    (void)args;

    struct sigaction act;
    memset(&act, 0, sizeof(act));
    act.sa_handler = sigabrt_handler;
    sigemptyset(&act.sa_mask);
    act.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR1, &act, NULL) == -1) {
        printf("Failed 'sigaction()': %s\n", strerror(errno));
        pthread_exit(NULL);
    }
    printf("thread_SIGABRT: overwrote handler for SIGUSR1\n");

    struct sigaction act2;
    memset(&act2, 0, sizeof(act2));
    act2.sa_handler = sigabrt_handler_sigusr2;
    sigemptyset(&act2.sa_mask);
    act2.sa_flags = SA_RESTART;

    if (sigaction(SIGUSR2, &act2, NULL) == -1) {
        printf("Failed 'sigaction()': %s\n", strerror(errno));
        pthread_exit(NULL);
    }

    while (true) sleep(1);
    pthread_exit(NULL);
}

int main(void) {
    int err;
    pthread_t tid_sigalrm;
    pthread_t tid_sigabrt;

    sigset_t qset;
    if (sigemptyset(&qset) != 0 || sigaddset(&qset, SIGQUIT) != 0) {
        perror("sigset setup");
        return -1;
    }
    err = pthread_sigmask(SIG_BLOCK, &qset, NULL);
    if (err != 0) {
        printf("pthread_sigmask(SIGQUIT) failed: %s\n", strerror(err));
        return -1;
    }

    err = pthread_create(&tid_sigalrm, NULL, thread_SIGALRM, NULL);
    if (err != 0) {
        printf("Failed to create sigalrm thread: %s\n", strerror(err));
        return -1;
    }

    err = pthread_create(&tid_sigabrt, NULL, thread_SIGABRT, NULL);
    if (err != 0) {
        printf("Failed to create sigabrt thread: %s\n", strerror(err));
        return -1;
    }

    sleep(2);

    printf("\n=== signal disposition is per-process ===\n");
    printf("Sending SIGUSR1 to sigalrm thread\n");
    err = pthread_kill(tid_sigalrm, SIGUSR1);
    if (err != 0) {
        printf("Failed sending SIGUSR1: %s\n", strerror(err));
        return -1;
    }
    sleep(1);

    printf("Sending SIGUSR1 to sigabrt thread\n");
    err = pthread_kill(tid_sigabrt, SIGUSR1);
    if (err != 0) {
        printf("Failed sending SIGUSR1: %s\n", strerror(err));
        return -1;
    }
    sleep(1);

    printf("\n=== SIGUSR2 handler (also per-process) ===\n");
    printf("Sending SIGUSR2 to sigalrm thread\n");
    err = pthread_kill(tid_sigalrm, SIGUSR2);
    if (err != 0) {
        printf("Failed sending SIGUSR2: %s\n", strerror(err));
        return -1;
    }
    sleep(1);

    printf("Sending SIGUSR2 to sigabrt thread\n");
    err = pthread_kill(tid_sigabrt, SIGUSR2);
    if (err != 0) {
        printf("Failed sending SIGUSR2: %s\n", strerror(err));
        return -1;
    }
    sleep(1);

    printf("\n=== sigwait in main (race-free) ===\n");
    printf("Sending SIGQUIT to process; it will be caught by sigwait\n");
    if (kill(getpid(), SIGQUIT) == -1) {
        printf("kill(SIGQUIT) failed: %s\n", strerror(errno));
        return -1;
    }
    int sig_code = 0;
    err = sigwait(&qset, &sig_code);
    if (err != 0) {
        printf("sigwait failed: %s\n", strerror(err));
        return -1;
    }
    printf("sigwait caught SIGQUIT (%d)\n", sig_code);

    void* retval;

    pthread_cancel(tid_sigalrm);
    pthread_cancel(tid_sigabrt);

    err = pthread_join(tid_sigalrm, &retval);
    if (err != 0) {
        printf("Failed joining sigalrm: %s\n", strerror(err));
        return -1;
    }

    err = pthread_join(tid_sigabrt, &retval);
    if (err != 0) {
        printf("Failed joining sigabrt: %s\n", strerror(err));
        return -1;
    }

    return 0;
}
