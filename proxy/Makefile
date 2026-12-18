CC      ?= gcc
CFLAGS  = -std=gnu11 -O2 -g -Wall -Wextra -pedantic -D_GNU_SOURCE -pthread
SRC     = src/main.c src/http.c src/cache.c src/fetcher.c src/client.c
HDR     = $(wildcard src/*.h)
BIN     = proxy

all: $(BIN)

$(BIN): $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(SRC) -o $@

clean:
	rm -f $(BIN)

.PHONY: all clean
