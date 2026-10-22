#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdbool.h>

void *mythread(void *args){
	while(1){
		printf("tosi bosi tosi bosi\n");
		sleep(1);
	}
}

int main(){
	pthread_t tid;
	int err;

	err=pthread_create(&tid, NULL, mythread, NULL);
	if(err){
		printf("pthread_create failed: %s\n", strerror(err));
		return -1;
	}

	sleep(5);
	
	err=pthread_cancel(tid);
	if(err){
		printf("pthread_cancel failed: %s\n", strerror(err));
		return -1;
	}

	void* cancel_state;

	err=pthread_join(tid,&cancel_state);
	if(err){
		printf("pthread_join failed: %s\n", strerror(err));
		return -1;
	}
	if(cancel_state == PTHREAD_CANCELED){
		printf("thread was canceled\n");
	} else{
		printf("thread wasn't canceled\n");
	}
	
	return 0;
}

