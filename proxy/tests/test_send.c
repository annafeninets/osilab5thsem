#define _GNU_SOURCE
#include "common.h"
#include <sys/socket.h>

#define TEST_BYTES (1024U * 1024U)

typedef struct {
    int fd;
    unsigned char *received;
    size_t expected;
    int result;
} reader_arg_t;

static void *reader_main(void *arg)
{
    reader_arg_t *a = arg;
    size_t off = 0;
    while (off < a->expected) {
        ssize_t n = recv(a->fd, a->received + off, a->expected - off, 0);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else { a->result = -1; return NULL; }
    }
    a->result = 0;
    return NULL;
}

int main(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        return 1;
    }
    int small = 1024;
    if (setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) != 0) {
        perror("setsockopt(SO_SNDBUF)");
        return 1;
    }
    unsigned char *sent = malloc(TEST_BYTES);
    unsigned char *received = malloc(TEST_BYTES);
    if (!sent || !received) return 1;
    for (size_t i = 0; i < TEST_BYTES; ++i)
        sent[i] = (unsigned char)((i * 31U + 7U) & 0xffU);

    reader_arg_t arg = { .fd = sv[1], .received = received,
                         .expected = TEST_BYTES, .result = -1 };
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, reader_main, &arg);
    if (rc != 0) { errno = rc; perror("pthread_create"); return 1; }
    if (proxy_send_all(sv[0], sent, TEST_BYTES) != 0) {
        perror("proxy_send_all");
        return 1;
    }
    pthread_join(tid, NULL);
    if (arg.result != 0 || memcmp(sent, received, TEST_BYTES) != 0) {
        fprintf(stderr, "FAIL: partial-send loop corrupted or lost data\n");
        return 1;
    }
    close(sv[0]); close(sv[1]);

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
    close(sv[1]);
    errno = 0;
    if (proxy_send_all(sv[0], "x", 1) == 0 || errno != EPIPE) {
        fprintf(stderr, "FAIL: closed peer must return EPIPE without SIGPIPE\n");
        return 1;
    }
    close(sv[0]);
    free(sent); free(received);
    puts("PASS: partial writes are completed; closed peer returns EPIPE without SIGPIPE");
    return 0;
}
