#define _GNU_SOURCE
#include <malloc.h>
#include <pthread.h>
#include <sys/types.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <unistd.h>
#include <limits.h>

void clean_mem(void *args){
	printf("cleaning memory...\n");
	free(args);
}

void *mythread(void *args){
	char* hello_str= (char*) malloc(sizeof(char)*strlen("hello world! ")+1);
	strcpy(hello_str, "hello world!");
	pthread_cleanup_push(clean_mem,(void*) hello_str);
	while(1){
		printf("%s\n", hello_str);
		sleep(1);
	}
	pthread_cleanup_pop(0);
    return NULL;
}

int main(){
	pthread_t tid;
	int err=pthread_create(&tid, NULL, mythread, NULL);
	if(err){
		printf("pthread_create error: %s",strerror(err));
		return -1;
	}
	
	sleep(3);

	err=pthread_cancel(tid);
	if(err){
		printf("pthread_cancel failed: %s",strerror(err));
		return -1;
	}

	void* retval;
	err=pthread_join(tid,&retval);
	if(err){
		printf("pthread_join failed: %s",strerror(err));
		return -1;
	}

	if(retval==PTHREAD_CANCELED){
		printf("thread was canceled");
	}else{
		printf("thread wasn't canceled");
	}

	return 0;
}
