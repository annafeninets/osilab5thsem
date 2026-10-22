#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>

void *mythread(void *arg){
	printf("mythread [%d %d %d]: Hello from mythread!\n", getpid(), getppid(), gettid());
	return NULL;
}

int main(){
	pthread_t tid;
	int err;
	printf("main [%d %d %d]: Hello from main!\n", getpid(), getppid(), gettid());
	printf("*******************************************\n");
	err = pthread_create(&tid, NULL, mythread, NULL);
	if(err){
		printf("main: pthread_create() failed: %s\n", strerror(err));
		return -1;
	}
	printf("@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@\n");
	err=pthread_join(tid,NULL);
	if (err){
		printf("main: pthread_join() failed: %s\n", strerror(err));
		return -1;
	}
	return 0;
}

