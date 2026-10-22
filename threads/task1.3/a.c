#define _GNU_SOURCE
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

typedef struct {
	int integer;
	char* str;
} mystruct;

void *mythread(void *arg){
        mystruct *structure = arg;
        printf("mythread [%d %d %d]: Hello from mythread!\nstruct vals: %d; %s\n", getpid(), getppid(), gettid(), structure->integer, structure->str);
        return NULL;
}

int main(){
	mystruct structure = {55,"hello"};
	printf("main: struct initialized with %d,%s\n", structure.integer, structure.str);
        pthread_t tid;
        int err;
        err = pthread_create(&tid,NULL,mythread,&structure);
        if(err){
                printf("main: pthread_create() failed: %s\n", strerror(err));
                return -1;
        }
        err = pthread_join(tid, NULL);
   	if(err){
                printf("main: pthread_join() failed: %s\n", strerror(err));
                return -1;
        }
        return 0;
}

