#!/bin/bash

gcc -c mythread.c -o mythread.o
ar r libmythread.a mythread.o
gcc test_join.c -g -L. -lmythread -lpthread -o join
gcc test_detach.c -g -L. -lmythread -lpthread -o detach
gcc test_cancel.c -g -L. -lmythread -lpthread -o cancel
