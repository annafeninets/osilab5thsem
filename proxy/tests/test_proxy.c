#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>

#define CLIENTS 8
#define RESPONSE_BODY "hello world"

static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static int clients_sent;
static atomic_int origin_requests;
static int origin_fd;
static int origin_port;
static int proxy_port;
static pid_t proxy_pid = -1;
static int failures;

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n", __FILE__, __LINE__, #x, errno, strerror(errno)); \
    failures++; goto cleanup; } } while (0)

static int make_listener(int *port_out)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 32) != 0) {
        close(fd); return -1;
    }
    socklen_t n = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &n) != 0) { close(fd); return -1; }
    *port_out = ntohs(a.sin_port);
    return fd;
}

static int send_all(int fd, const char *p, size_t n)
{
    size_t off = 0;
    while (off < n) {
        ssize_t r = send(fd, p + off, n - off, MSG_NOSIGNAL);
        if (r > 0) off += (size_t)r;
        else if (r < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

static void *origin_worker(void *unused)
{
    (void)unused;
    int fd = accept(origin_fd, NULL, NULL);
    if (fd < 0) return NULL;
    atomic_fetch_add(&origin_requests, 1);
    char req[4096];
    size_t used = 0;
    while (used < sizeof(req)) {
        ssize_t n = recv(fd, req + used, sizeof(req) - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        if (used >= 4 && memmem(req, used, "\r\n\r\n", 4)) break;
    }
    pthread_mutex_lock(&gate_mu);
    while (clients_sent < CLIENTS)
        pthread_cond_wait(&gate_cv, &gate_mu);
    pthread_mutex_unlock(&gate_mu);

    const char *wire =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: keep-alive\r\n\r\n"
        "5\r\nhello\r\n"
        "6\r\n world\r\n"
        "0\r\n\r\n";
    (void)send_all(fd, wire, strlen(wire));
    close(fd);
    return NULL;
}

typedef struct { int ok; } client_result;

static void *proxy_client(void *arg)
{
    client_result *result = arg;
    result->ok = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    struct timeval tv = { .tv_sec = 8, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)proxy_port);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return NULL; }

    char req[512];
    int rn = snprintf(req, sizeof(req),
        "GET http://127.0.0.1:%d/resource HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n\r\n",
        origin_port, origin_port);
    if (rn < 0 || send_all(fd, req, (size_t)rn) != 0) { close(fd); return NULL; }
    pthread_mutex_lock(&gate_mu);
    clients_sent++;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mu);

    char response[8192];
    size_t used = 0;
    while (used < sizeof(response) - 1) {
        ssize_t n = recv(fd, response + used, sizeof(response) - 1 - used, 0);
        if (n > 0) used += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else break;
    }
    close(fd);
    response[used] = 0;
    char *body = strstr(response, "\r\n\r\n");
    if (body) {
        body += 4;
        if (strncmp(response, "HTTP/1.0 200", 12) == 0 &&
            strstr(response, "Transfer-Encoding:") == NULL &&
            strcmp(body, RESPONSE_BODY) == 0)
            result->ok = 1;
    }
    return NULL;
}

static int wait_proxy_ready(void)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)proxy_port);
    for (int i = 0; i < 100; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
                close(fd);
                return 0;
            }
            close(fd);
        }
        (void)poll(NULL, 0, 20);
    }
    return -1;
}

int main(void)
{
    pthread_t origin_tid;
    pthread_t client_tids[CLIENTS];
    client_result results[CLIENTS];
    int clients_started = 0;
    int origin_started = 0;
    int rc = 1;

    origin_fd = make_listener(&origin_port);
    CHECK(origin_fd >= 0);
    int reserve_fd = make_listener(&proxy_port);
    CHECK(reserve_fd >= 0);
    close(reserve_fd);

    proxy_pid = fork();
    CHECK(proxy_pid >= 0);
    if (proxy_pid == 0) {
        char port_arg[16];
        snprintf(port_arg, sizeof(port_arg), "%d", proxy_port);
        execl("./proxy", "./proxy", "-p", port_arg, "-c", "1", (char *)NULL);
        _exit(127);
    }
    CHECK(wait_proxy_ready() == 0);

    CHECK(pthread_create(&origin_tid, NULL, origin_worker, NULL) == 0);
    origin_started = 1;
    for (int i = 0; i < CLIENTS; ++i) {
        results[i].ok = 0;
        CHECK(pthread_create(&client_tids[i], NULL, proxy_client, &results[i]) == 0);
        clients_started++;
    }
    for (int i = 0; i < clients_started; ++i)
        CHECK(pthread_join(client_tids[i], NULL) == 0);
    clients_started = 0;
    CHECK(pthread_join(origin_tid, NULL) == 0);
    origin_started = 0;
    for (int i = 0; i < CLIENTS; ++i)
        CHECK(results[i].ok == 1);
    CHECK(atomic_load(&origin_requests) == 1);

    /* A later request must be served from the retained completed cache entry. */
    client_result later = {0};
    pthread_t later_tid;
    CHECK(pthread_create(&later_tid, NULL, proxy_client, &later) == 0);
    CHECK(pthread_join(later_tid, NULL) == 0);
    CHECK(later.ok == 1);
    CHECK(atomic_load(&origin_requests) == 1);

    CHECK(kill(proxy_pid, SIGTERM) == 0);
    int status = 0;
    CHECK(waitpid(proxy_pid, &status, 0) == proxy_pid);
    proxy_pid = -1;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    rc = 0;
    fprintf(stderr, "PASS: %d concurrent clients shared one origin fetch; later cache hit; chunked body decoded\n", CLIENTS + 1);

cleanup:
    if (origin_started) {
        pthread_mutex_lock(&gate_mu);
        clients_sent = CLIENTS;
        pthread_cond_broadcast(&gate_cv);
        pthread_mutex_unlock(&gate_mu);
        pthread_join(origin_tid, NULL);
    }
    for (int i = 0; i < clients_started; ++i)
        pthread_join(client_tids[i], NULL);
    if (proxy_pid > 0) {
        kill(proxy_pid, SIGTERM);
        (void)waitpid(proxy_pid, NULL, 0);
    }
    if (origin_fd >= 0) close(origin_fd);
    return failures ? 1 : rc;
}
