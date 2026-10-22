#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* mode 0: без точек отмены (отмена НЕ сработает)
   mode 1: с pthread_testcancel() (сработает)
   mode 2: асинхронная отмена (сработает без точек отмены) */
static volatile unsigned long long counter = 0;
static int mode = 0;

void *mythread(void *args) {
    if (mode == 2) {
        int err = pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, NULL);
        if (err) { printf("setcanceltype failed: %s\n", strerror(err)); return NULL; }
    }
    while (1) {
        counter++;
        if (mode == 1)
            pthread_testcancel();
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) mode = atoi(argv[1]);

    pthread_t tid;
    int err = pthread_create(&tid, NULL, mythread, NULL);
    if (err) { printf("pthread_create failed: %s\n", strerror(err)); return -1; }

    sleep(2);

    err = pthread_cancel(tid);
    if (err) { printf("pthread_cancel failed: %s\n", strerror(err)); return -1; }

    void *retval;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;                                  /* ждём не бесконечно */
    err = pthread_timedjoin_np(tid, &retval, &ts);
    if (err) {
        printf("join: %s -> поток НЕ прерван, counter=%llu\n", strerror(err), counter);
        return 1;
    }
    printf(retval == PTHREAD_CANCELED ? "thread was canceled\n" : "thread wasn't canceled\n");
    return 0;
}
