#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>

int THREAD_NUM=5;


void *mythread(void *arg){
	sleep(100);
        printf("mythread [%d %d %d]: Hello from mythread!\n", getpid(), getppid(), gettid());
        return NULL;
}

int main(){
        pthread_t tid[THREAD_NUM];
        int err;

        printf("main [%d %d %d]: Hello from main!\n", getpid(), getppid(), gettid());
        //printf("*******************************************\n");
        for(int i=0; i<THREAD_NUM;i++){
                err = pthread_create(&tid[i], NULL, mythread, NULL);
                if(err){
                        for(int j=0; j<i;j++){
                                pthread_join(tid[j], NULL);
                        }
                        printf("main: pthread_create() failed: %s\n", strerror(err));
                        return -1;
                }
        }
        //printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n");
        for(int i=0; i<THREAD_NUM; i++){
                err=pthread_join(tid[i],NULL);
                if (err){
                        printf("main: pthread_join() failed: %s\n", strerror(err));
                        return -1;
                }
        }
        return 0;
}
