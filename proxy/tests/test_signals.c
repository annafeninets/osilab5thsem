#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n", __FILE__, __LINE__, #x, errno, strerror(errno)); \
    failures++; goto cleanup; } } while (0)

static int reserve_port(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return -1; }
    socklen_t n = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &n) != 0) { close(fd); return -1; }
    int port = ntohs(a.sin_port);
    close(fd);
    return port;
}

int main(void)
{
    int pipefd[2] = {-1, -1};
    int client = -1;
    pid_t pid = -1;
    int rc = 1;
    int port = reserve_port();
    CHECK(port > 0);
    CHECK(pipe(pipefd) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        char p[16];
        snprintf(p, sizeof(p), "%d", port);
        execl("./proxy", "./proxy", "-p", p, "-c", "1", (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]); pipefd[1] = -1;

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((unsigned short)port);
    for (int i = 0; i < 100; ++i) {
        client = socket(AF_INET, SOCK_STREAM, 0);
        if (client >= 0 && connect(client, (struct sockaddr *)&a, sizeof(a)) == 0)
            break;
        if (client >= 0) close(client);
        client = -1;
        (void)poll(NULL, 0, 20);
    }
    CHECK(client >= 0);
    const char *partial = "GET / HTTP/1.1\r\n";
    CHECK(send(client, partial, strlen(partial), 0) == (ssize_t)strlen(partial));

    CHECK(kill(pid, SIGUSR1) == 0); /* unrelated SIGUSR1 must not stop signal handling */
    (void)poll(NULL, 0, 50);
    CHECK(kill(pid, SIGTERM) == 0);
    char logbuf[4096];
    size_t used = 0;
    int saw_first = 0;
    while (used < sizeof(logbuf) - 1) {
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
        CHECK(poll(&pfd, 1, 2000) > 0);
        ssize_t n = read(pipefd[0], logbuf + used, sizeof(logbuf) - 1 - used);
        CHECK(n > 0);
        used += (size_t)n;
        logbuf[used] = 0;
        if (strstr(logbuf, "initiating shutdown")) { saw_first = 1; break; }
    }
    CHECK(saw_first);
    CHECK(kill(pid, SIGTERM) == 0);

    int status = 0;
    int exited = 0;
    for (int i = 0; i < 150; ++i) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) { exited = 1; break; }
        if (w < 0 && errno != EINTR) break;
        (void)poll(NULL, 0, 20);
    }
    CHECK(exited);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGTERM);
    pid = -1;
    rc = 0;
    fprintf(stderr, "PASS: first SIGTERM starts shutdown; second SIGTERM forces exit\n");

cleanup:
    if (client >= 0) close(client);
    if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, NULL, 0); }
    if (pipefd[0] >= 0) close(pipefd[0]);
    if (pipefd[1] >= 0) close(pipefd[1]);
    return failures ? 1 : rc;
}
