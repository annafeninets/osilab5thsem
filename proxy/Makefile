CC ?= gcc
CFLAGS ?= -std=gnu11 -O2 -g -Wall -Wextra -Wpedantic -pthread
CPPFLAGS ?= -Isrc
LDFLAGS ?= -pthread

SRC = src/main.c src/http.c src/cache.c src/fetcher.c src/client.c
BIN = proxy
TEST_CACHE = tests/test_cache
TEST_HTTP = tests/test_http
TEST_PROXY = tests/test_proxy
TEST_SIGNALS = tests/test_signals
TEST_SEND = tests/test_send

all: $(BIN)

$(BIN): $(SRC) $(wildcard src/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SRC) -o $@ $(LDFLAGS)

$(TEST_CACHE): tests/test_cache.c src/cache.c src/cache.h src/common.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/test_cache.c src/cache.c -o $@ $(LDFLAGS) -Wl,--wrap=malloc

$(TEST_HTTP): tests/test_http.c src/http.c src/http.h src/common.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/test_http.c src/http.c -o $@ $(LDFLAGS)

$(TEST_PROXY): tests/test_proxy.c
	$(CC) $(CFLAGS) tests/test_proxy.c -o $@ $(LDFLAGS)

$(TEST_SIGNALS): tests/test_signals.c
	$(CC) $(CFLAGS) tests/test_signals.c -o $@ $(LDFLAGS)

$(TEST_SEND): tests/test_send.c src/common.h
	$(CC) $(CPPFLAGS) $(CFLAGS) tests/test_send.c -o $@ $(LDFLAGS)

test: $(BIN) $(TEST_CACHE) $(TEST_HTTP) $(TEST_PROXY) $(TEST_SIGNALS) $(TEST_SEND)
	./$(TEST_CACHE)
	./$(TEST_HTTP)
	./$(TEST_PROXY)
	./$(TEST_SIGNALS)
	./$(TEST_SEND)

clean:
	rm -f $(BIN) $(TEST_CACHE) $(TEST_HTTP) $(TEST_PROXY) $(TEST_SIGNALS) $(TEST_SEND)

.PHONY: all test clean