#include "mythread.h"
#include <stdio.h>
#include <unistd.h>

void* test_detach(void* arg) {
    mythread_detach(mythread_self());
    printf("Hello from detached thread\n");
    sleep(3);
    printf("Exiting detached thread\n");
    mythread_exit(NULL);
}

int main() {
    mythread_t tid_detached;
    for(int i=0;i<100;i++) {
    mythread_create(&tid_detached, test_detach, NULL);
    }
    sleep(10);
    return 0;
}
