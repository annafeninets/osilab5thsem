#define _GNU_SOURCE
#include <stdio.h>
#include <pthread.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdlib.h>

typedef struct {
        int integer;
        char* str;
} mystruct;

void *mythread(void *arg){
        mystruct *structure = arg;
        printf("mythread [%d %d %d]: Hello from mythread!\nstruct vals: %d; %s\n", getpid(), getppid(), gettid(), structure->integer, structure->str);
	//free(structure);
        return NULL;
}

int main(){
        mystruct *structure=malloc(sizeof(mystruct));
	if(!structure){
		perror("malloc error");
		return -1;
	}
	structure->integer=55;
	structure->str="hello";
        printf("main: struct initialized with %d,%s\n", structure->integer, structure->str);
        pthread_t tid;
	pthread_attr_t attr;
        int err;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
        err = pthread_create(&tid,&attr,mythread,structure);
        if(err){
                printf("main: pthread_create() failed: %s\n", strerror(err));
		free(structure);
                return -1;
        }
        err = pthread_attr_destroy(&attr);
        if(err){
                printf("main: ptread_attr_destroy() failed: %s\n", strerror(err));
                return -1;
        }
	free(structure);
        return 0;
}
