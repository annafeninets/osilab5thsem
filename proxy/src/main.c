#include "common.h"
#include "cache.h"
#include "http.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <getopt.h>
#include <poll.h>

int start_client(cache_t *cache, int fd);

atomic_int g_stop = 0;

static pthread_mutex_t thread_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  all_done = PTHREAD_COND_INITIALIZER;
static int total_active_threads = 0;

void thread_started(void)
{
	LOCK(&thread_lock);
	total_active_threads++;
	UNLOCK(&thread_lock);
}

void thread_finished(void)
{
	LOCK(&thread_lock);
	total_active_threads--;
	if (total_active_threads == 0)
		CHK(pthread_cond_signal(&all_done));
	UNLOCK(&thread_lock);
}

int wait_for_threads(int timeout_sec)
{
	LOCK(&thread_lock);
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += timeout_sec;

	while (total_active_threads > 0) {
		int err = pthread_cond_timedwait(&all_done, &thread_lock, &ts);
		if (err != 0 && total_active_threads > 0) {
			fprintf(stderr, "threads did not finish in time (%d still active): %s\n",
			        total_active_threads, strerror(err));
			UNLOCK(&thread_lock);
			return -1;
		}
	}
	UNLOCK(&thread_lock);
	return 0;
}

typedef struct {
	sigset_t signals;
	cache_t *cache;
} SignalThreadArgs;

static void *signal_thread(void *arg)
{
    SignalThreadArgs *args = arg;
    int sig = 0;
    int stopping = 0;
    for (;;) {
        int err = sigwait(&args->signals, &sig);
        if (err != 0) {
            fprintf(stderr, "sigwait: %s\n", strerror(err));
            continue;
        }
        if (sig == SIGUSR1)
            break;
        if (stopping) {
            fprintf(stderr, "second termination signal %d: forcing process exit\n", sig);
            _exit(128 + sig);
        }
        stopping = 1;
        fprintf(stderr, "\nreceived signal %d, initiating shutdown; send it again to force exit\n", sig);
        atomic_store(&g_stop, 1);
        cache_shutdown(args->cache);
    }
    return NULL;
}

static void usage(const char *prog)
{
	printf("Usage: %s [-p port] [-c cache_mb]\n"
	       "  -p, --port N       listen port (default %d)\n"
	       "  -c, --cache-mb N   cache size in MiB (default %d)\n"
	       "  -h, --help\n",
	       prog, DEFAULT_PORT, DEFAULT_CACHE_MB);
}

int main(int argc, char **argv)
{
	int port = DEFAULT_PORT;
	size_t cache_mb = DEFAULT_CACHE_MB;

	static const struct option lo[] = {
		{"port",     required_argument, 0, 'p'},
		{"cache-mb", required_argument, 0, 'c'},
		{"help",     no_argument,       0, 'h'},
		{0, 0, 0, 0}
	};
	int o;
	while ((o = getopt_long(argc, argv, "p:c:h", lo, NULL)) != -1) {
		switch (o) {
		case 'p': {
			char *end = NULL;
			errno = 0;
			long v = strtol(optarg, &end, 10);
			if (errno || end == optarg || *end != '\0' || v < 1 || v > 65535) {
				fprintf(stderr, "invalid port\n");
				return 2;
			}
			port = (int)v;
			break;
		}
		case 'c': {
			char *end = NULL;
			errno = 0;
			unsigned long long v = strtoull(optarg, &end, 10);
			if (errno || end == optarg || *end != '\0' || v == 0 || v > SIZE_MAX / MIB) {
				fprintf(stderr, "invalid cache size\n");
				return 2;
			}
			cache_mb = (size_t)v;
			break;
		}
		case 'h':
			usage(argv[0]);
			return 0;
		default:
			usage(argv[0]);
			return 2;
		}
	}

	SignalThreadArgs signal_args;
	sigemptyset(&signal_args.signals);
	sigaddset(&signal_args.signals, SIGINT);
	sigaddset(&signal_args.signals, SIGTERM);
	sigaddset(&signal_args.signals, SIGUSR1);
	int err = pthread_sigmask(SIG_BLOCK, &signal_args.signals, NULL);
	if (err != 0) {
		fprintf(stderr, "pthread_sigmask: %s\n", strerror(err));
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);

	cache_t *cache = cache_create(cache_mb * MIB);
	if (!cache) {
		fprintf(stderr, "cannot create cache\n");
		return 1;
	}

	pthread_t gc_tid;
	err = pthread_create(&gc_tid, NULL, gc_thread, cache);
	if (err != 0) {
		fprintf(stderr, "pthread_create(gc): %s\n", strerror(err));
		cache_destroy(cache);
		return 1;
	}

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		cache_shutdown(cache);
		pthread_join(gc_tid, NULL);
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
		cache_shutdown(cache);
		pthread_join(gc_tid, NULL);
		cache_destroy(cache);
		return 1;
	}
	if (listen(lfd, LISTEN_BACKLOG) < 0) {
		perror("listen");
		close(lfd);
		cache_shutdown(cache);
		pthread_join(gc_tid, NULL);
		cache_destroy(cache);
		return 1;
	}

	signal_args.cache = cache;
	pthread_t signal_tid;
	err = pthread_create(&signal_tid, NULL, signal_thread, &signal_args);
	if (err != 0) {
		fprintf(stderr, "pthread_create(signal): %s\n", strerror(err));
		close(lfd);
		cache_shutdown(cache);
		pthread_join(gc_tid, NULL);
		cache_destroy(cache);
		return 1;
	}

	fprintf(stderr, "proxy listening on port %d, cache %zu MiB\n", port, cache_mb);

    while (!atomic_load(&g_stop)) {
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int ready = poll(&pfd, 1, 250);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("poll(listener)");
            break;
        }
        if (ready == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (!atomic_load(&g_stop)) fprintf(stderr, "listener poll error\n");
            break;
        }
        if (!(pfd.revents & POLLIN)) continue;
        struct sockaddr_in cli;
        socklen_t cl = sizeof(cli);
        int fd = accept(lfd, (struct sockaddr *)&cli, &cl);
        if (fd < 0) {
            if (errno == EINTR || atomic_load(&g_stop)) continue;
            if (errno == EMFILE || errno == ENFILE) {
                (void)poll(NULL, 0, 250);
                continue;
            }
            perror("accept");
            break;
        }
        if (start_client(cache, fd) != 0) {
            char buf[256];
            size_t n = http_build_error(buf, sizeof(buf), 503, "too many connections");
            (void)send(fd, buf, n, MSG_NOSIGNAL);
            close(fd);
        }
    }

	close(lfd);

	fprintf(stderr, "shutting down cache and waiting for workers...\n");
	cache_shutdown(cache);
	pthread_join(gc_tid, NULL);

	if (wait_for_threads(SHUTDOWN_TIMEOUT_SEC) != 0) {
		fprintf(stderr, "shutdown incomplete; cache memory is intentionally not freed\n");
		return 1;
	}

	pthread_kill(signal_tid, SIGUSR1);
	pthread_join(signal_tid, NULL);
	cache_destroy(cache);
	fprintf(stderr, "proxy stopped cleanly\n");
	return 0;
}