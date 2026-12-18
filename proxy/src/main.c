#include "common.h"
#include "cache.h"
#include "http.h"
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <getopt.h>

/* из client.c */
int start_client(cache_t *cache, int fd);

static volatile sig_atomic_t stop_flag = 0;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void usage(const char *prog)
{
	printf("Usage: %s [-p port]\n"
	       "  -p, --port N   listen port (default %d)\n"
	       "  -h, --help\n",
	       prog, DEFAULT_PORT);
}

int main(int argc, char **argv)
{
	int port = DEFAULT_PORT;

	static const struct option lo[] = {
		{"port", required_argument, 0, 'p'},
		{"help", no_argument,       0, 'h'},
		{0, 0, 0, 0}
	};
	int o;
	while ((o = getopt_long(argc, argv, "p:h", lo, NULL)) != -1) {
		switch (o) {
		case 'p':
			port = atoi(optarg);
			if (port < 1 || port > 65535) {
				fprintf(stderr, "invalid port\n");
				return 2;
			}
			break;
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 2;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	cache_t *cache = cache_create();
	if (!cache) {
		fprintf(stderr, "cannot create cache\n");
		return 1;
	}

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		cache_destroy(cache);
		return 1;
	}

	int one = 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);

	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(lfd);
		cache_destroy(cache);
		return 1;
	}
	if (listen(lfd, LISTEN_BACKLOG) < 0) {
		perror("listen");
		close(lfd);
		cache_destroy(cache);
		return 1;
	}

	fprintf(stderr, "proxy listening on port %d\n", port);

	while (!stop_flag) {
		struct sockaddr_in cli;
		socklen_t cl = sizeof(cli);
		int fd = accept(lfd, (struct sockaddr *)&cli, &cl);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			perror("accept");
			break;
		}
		if (start_client(cache, fd) != 0) {
			/* не смогли создать поток — отвечаем 503 и закрываем */
			char buf[256];
			size_t n = http_build_error(buf, sizeof(buf), 503, "too many connections");
			(void)send(fd, buf, n, MSG_NOSIGNAL);
			close(fd);
		}
	}

	close(lfd);
	/* даём потокам немного времени завершиться; в учебной версии
	   полноценный graceful shutdown не обязателен */
	sleep(1);
	cache_destroy(cache);
	return 0;
}
