CC      = gcc
CFLAGS  = -Wall -Wextra -g -O0 -pthread
LDFLAGS = -pthread

TARGETS = queue-example queue-threads

all: $(TARGETS)

queue-example: queue.c queue-example.c queue.h
	$(CC) $(CFLAGS) queue.c queue-example.c -o $@ $(LDFLAGS)

queue-threads: queue.c queue-threads.c queue.h
	$(CC) $(CFLAGS) queue.c queue-threads.c -o $@ $(LDFLAGS)

clean:
	rm -f $(TARGETS) *.o

.PHONY: all clean
