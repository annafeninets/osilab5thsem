#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

const int THREADS_NUMBER   = 3;
const int BLOCK_ALL_THREAD = 0;
const int SIGINT_THREAD    = 1;
const int SIGQUIT_THREAD   = 2;

void* thread_block_all(void* args){
    sigset_t set;
    if (sigfillset(&set) != 0) {
        printf("failed sigfillset(): %s\n", strerror(errno));
        pthread_exit(NULL);
    }
    int err = pthread_sigmask(SIG_BLOCK, &set, NULL);
    if (err != 0) {
        printf("failed pthread_sigmask: %s\n", strerror(err));
        pthread_exit(NULL);
    }
    printf("thread BLOCK_ALL: %lu, all signals blocked\n",
           (unsigned long)pthread_self());
    while (1) sleep(1);
    pthread_exit(NULL);
}

void sigint_handler(int signo){
    char buf[64];
    int n = snprintf(buf, sizeof(buf),
                     "SIGINT HANDLER: tid=%lu, sig=%d\n",
                     (unsigned long)pthread_self(), signo);
    if (n > 0) {
        ssize_t r = write(STDOUT_FILENO, buf, (size_t)n);
        (void)r;
    }
}

void* mythread_sigint(void *args){
    printf("thread SIGINT: %lu\n", (unsigned long)pthread_self());

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    if (sigaction(SIGINT, &sa, NULL) == -1) {
        printf("thread SIGINT: sigaction failed: %s\n", strerror(errno));
        return NULL;
    }

    printf("thread SIGINT: waiting for SIGINT\n");
    while (1) sleep(1);
    pthread_exit(NULL);
}

void *mythread_sigquit(void *args){
    printf("thread SIGQUIT: %lu\n", (unsigned long)pthread_self());

    sigset_t set;
    int signal_code;
    int err;

    if (sigemptyset(&set) != 0) {
        printf("thread SIGQUIT: sigemptyset: %s\n", strerror(errno));
        return NULL;
    }
    if (sigaddset(&set, SIGQUIT) != 0) {
        printf("thread SIGQUIT: sigaddset: %s\n", strerror(errno));
        return NULL;
    }

    err = pthread_sigmask(SIG_BLOCK, &set, NULL);
    if (err != 0) {
        printf("thread SIGQUIT: failed blocking sigmask: %s\n", strerror(err));
        return NULL;
    }

    printf("thread SIGQUIT: waiting for SIGQUIT\n");
    while (1) {
        err = sigwait(&set, &signal_code);
        if (err != 0) {
            printf("thread SIGQUIT: sigwait error: %s\n", strerror(err));
            return NULL;
        }
        if (signal_code == SIGQUIT) {
            printf("thread SIGQUIT: caught SIGQUIT\n");
        }
    }
    pthread_exit(NULL);
}

int main(void){
    pthread_t threads[THREADS_NUMBER];
    int err;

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

    err = pthread_create(&threads[BLOCK_ALL_THREAD], NULL, thread_block_all, NULL);
    if (err) { printf("failed block_all: %s\n", strerror(err)); return -1; }

    err = pthread_create(&threads[SIGINT_THREAD], NULL, mythread_sigint, NULL);
    if (err) { printf("failed sigint: %s\n", strerror(err)); return -1; }

    err = pthread_create(&threads[SIGQUIT_THREAD], NULL, mythread_sigquit, NULL);
    if (err) { printf("failed sigquit: %s\n", strerror(err)); return -1; }

    sleep(2);

    printf("\n--- sending SIGINT to SIGINT thread ---\n");
    err = pthread_kill(threads[SIGINT_THREAD], SIGINT);
    if (err) { printf("pthread_kill SIGINT: %s\n", strerror(err)); return -1; }

    sleep(2);

    printf("\n--- sending SIGQUIT to process ---\n");
    if (kill(getpid(), SIGQUIT) == -1) {
        printf("kill(SIGQUIT) failed: %s\n", strerror(errno));
        return -1;
    }

    sleep(2);

    for (int i = 0; i < THREADS_NUMBER; i++) {
        void* retval;
        pthread_cancel(threads[i]);
        pthread_join(threads[i], &retval);
    }
    return 0;
}
