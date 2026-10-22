#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>

int THREAD_NUM=5;
int GLOBAL_VALUE=55;

void *mythread(void *arg){
        //pthread_t self_id=pthread_self();

        //printf("mythread: PID: %d PPID: %d TID: %d\n", getpid(), getppid(), gettid());
        //printf("mythread: pthread_self() = %lu\n", self_id);

        static int static_thread = 34753;
        const int const_thread= 96708;
        int local_thread = 18649;

        printf("thread_static= %p\n", &static_thread);
        printf("thread_const= %p\n", &const_thread);
        printf("thread_local= %p\n", &local_thread);
        printf("thread_global= %p\n", &GLOBAL_VALUE);
	printf("before: local_thread= %d GLOBAL_VALUE= %d\n", local_thread, GLOBAL_VALUE);

	static_thread++;
	local_thread++;
	GLOBAL_VALUE++;
	//sleep(10);
	printf("after: local_thread= %d GLOBAL_VALUE= %d\n",local_thread, GLOBAL_VALUE);

        /*pthread_t *pass_id= (pthread_t *)arg;
        sleep(10);

        if(pass_id!=NULL){
                if(pthread_equal(*pass_id, self_id)){
                        printf("Matches passed ID\n");
                } else {
                        printf("Differs from passed ID\n");
                }
        }*/
        //printf("mythread [%d %d %d]: Hello from mythread!\n", getpid(), getppid(), gettid());
        return NULL;
}

int main(){
        pthread_t tid[THREAD_NUM];
        int err;

        printf("main [%d %d %d]: Hello from main!\n", getpid(), getppid(), gettid());
        //printf("*******************************************");
        for(int i=0; i<THREAD_NUM;i++){
		sleep(5);
                err = pthread_create(&tid[i], NULL, mythread, NULL);
                if(err){
                        for(int j=0; j<i;j++){
                                pthread_join(tid[j], NULL);
                        }
                        printf("main: pthread_create() failed: %s\n", strerror(err));
                        return -1;
                }
                printf("%d - tid(from main)= %ld\n",i,tid[i]);
        }
        //printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@");
        for(int i=0; i<THREAD_NUM; i++){
                err=pthread_join(tid[i],NULL);
                if (err){
                        printf("main: pthread_join() failed: %s\n", strerror(err));
                        return -1;
                }
        }
        return 0;
}
