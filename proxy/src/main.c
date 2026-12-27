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
static atomic_int shutdown_started = 0;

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
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		perror("clock_gettime(CLOCK_REALTIME)");
		UNLOCK(&thread_lock);
		return -1;
	}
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
	atomic_int exit_requested;
} SignalThreadArgs;

static void *signal_thread(void *arg)
{
    SignalThreadArgs *args = arg;
    int sig = 0;
    for (;;) {
        int err = sigwait(&args->signals, &sig);
        if (err != 0) {
            fprintf(stderr, "sigwait: %s\n", strerror(err));
            continue;
        }
        if (sig == SIGUSR1) {
            if (atomic_load(&args->exit_requested))
                break;
            fprintf(stderr, "ignoring unsolicited SIGUSR1\n");
            continue;
        }
        if (atomic_exchange(&shutdown_started, 1)) {
            fprintf(stderr, "second termination signal %d: forcing process exit\n", sig);
            _exit(128 + sig);
        }
        fprintf(stderr, "\nreceived signal %d, initiating shutdown; send it again to force exit\n", sig);
        atomic_store(&g_stop, 1);
    }
    return NULL;
}

static int stop_cache_and_join_gc(cache_t *cache, pthread_t gc_tid)
{
	atomic_store(&shutdown_started, 1);
	atomic_store(&g_stop, 1);
	cache_shutdown(cache);
	int err = pthread_join(gc_tid, NULL);
	if (err != 0) {
		fprintf(stderr, "pthread_join(gc): %s\n", strerror(err));
		return -1;
	}
	return 0;
}

static void close_listener(int *listener_fd)
{
	if (!listener_fd || *listener_fd < 0)
		return;
	if (close(*listener_fd) != 0 && errno != EINTR)
		fprintf(stderr, "close(listener): %s\n", strerror(errno));
	*listener_fd = -1;
}
/* 4. Объединено освобождение в одном месте */
static void destroy_quiescent_cache(cache_t **cache)
{
	if (cache && *cache) {
		cache_destroy(*cache);
		*cache = NULL;
	}
}

static void abort_startup(cache_t *cache, pthread_t gc_tid, int listener_fd)
{
	close_listener(&listener_fd);
	if (stop_cache_and_join_gc(cache, gc_tid) == 0)
		destroy_quiescent_cache(&cache);
	else
		fprintf(stderr, "cache intentionally not destroyed because GC join failed\n");
}

static int create_listener(int port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}

	const char *failed_operation = NULL;
	int one = 1;
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0) {
		failed_operation = "setsockopt(SO_REUSEADDR)";
		goto fail;
	}
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		failed_operation = "bind";
		goto fail;
	}
	if (listen(fd, LISTEN_BACKLOG) < 0) {
		failed_operation = "listen";
		goto fail;
	}
	return fd;

fail: {
	int saved_errno = errno;
	fprintf(stderr, "%s: %s\n", failed_operation, strerror(saved_errno));
	(void)close(fd);
	errno = saved_errno;
	return -1;
}
}

static int run_accept_loop(cache_t *cache, int lfd)
{
	while (!atomic_load(&g_stop)) {
		struct pollfd pfd = { .fd = lfd, .events = POLLIN };
		int ready = poll(&pfd, 1, LISTENER_POLL_INTERVAL_MS);
		if (ready < 0) {
			if (errno == EINTR) continue;
			perror("poll(listener)");
			return -1;
		}
		if (ready == 0) continue;
        if (atomic_load(&g_stop))
            break;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			if (!atomic_load(&g_stop)) fprintf(stderr, "listener poll error\n");
			return -1;
		}
		if (!(pfd.revents & POLLIN)) continue;
		struct sockaddr_in cli;
		socklen_t cl = sizeof(cli);
		int fd = accept(lfd, (struct sockaddr *)&cli, &cl);
		if (fd < 0) {
			if (errno == EINTR || atomic_load(&g_stop)) continue;
			if (errno == EMFILE || errno == ENFILE) {
            /* 2. При исчерпании файловых дескрипторов listener может
 			* оставаться готовым к accept(), хотя принять соединение
 			* невозможно.
 			* poll(NULL, 0, timeout) используется как ожидание таймаута.*/
				(void)poll(NULL, 0, EMFILE_BACKOFF_MS);
				continue;
			}
			perror("accept");
			return -1;
		}
		if (start_client(cache, fd) != 0) {
			int start_errno = errno;
			fprintf(stderr, "cannot start client worker: %s\n", strerror(start_errno));
			char buf[ERROR_RESPONSE_BUFFER_SIZE];
			size_t n = http_build_error(buf, sizeof(buf), 503, "too many connections");
			if (n && proxy_send_all(fd, buf, n) != 0)
				fprintf(stderr, "503 response send failed: %s\n", strerror(errno));
			close(fd);
		}
	}
	return 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [-p port] [-c cache_mb]\n"
	       "  -p, --port N       listen port (default %d)\n"
	       "  -c, --cache-mb N   cache size in MiB (default %d)\n"
	       "  -h, --help\n",
	       prog, DEFAULT_PORT, DEFAULT_CACHE_MB);
}

typedef struct {
    int port;
    size_t cache_mb;
} proxy_options_t;

static int parse_options(int argc, char **argv, proxy_options_t *options)
{
	options->port = DEFAULT_PORT;
	options->cache_mb = DEFAULT_CACHE_MB;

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
			if (errno || end == optarg || *end != '\0' || v < 1 || v > TCP_PORT_MAX) {
				fprintf(stderr, "invalid port\n");
				return 2;
			}
			options->port = (int)v;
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
			options->cache_mb = (size_t)v;
			break;
		}
		case 'h':
			usage(argv[0]);
			return 1;
		default:
			usage(argv[0]);
			return 2;
		}
	}

	return 0;
}
/* 1.декомпозиция main. Основная логика запуска и завершения прокси вынесена
 * в отдельные функции: создание listener, запуск потоков,
 * цикл accept и последовательное освобождение ресурсов.*/
static int run_proxy(int port, size_t cache_mb)
{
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

	cache_t *cache = cache_create(cache_mb * MIB);
	if (!cache) {
		fprintf(stderr, "cannot create cache\n");
		return 1;
	}

	pthread_t gc_tid;
	err = pthread_create(&gc_tid, NULL, gc_thread, cache);
	if (err != 0) {
		fprintf(stderr, "pthread_create(gc): %s\n", strerror(err));
		destroy_quiescent_cache(&cache);
		return 1;
	}

	int lfd = create_listener(port);
	if (lfd < 0) {
		abort_startup(cache, gc_tid, -1);
		return 1;
	}

	atomic_init(&signal_args.exit_requested, 0);
	pthread_t signal_tid;
	err = pthread_create(&signal_tid, NULL, signal_thread, &signal_args);
	if (err != 0) {
		fprintf(stderr, "pthread_create(signal): %s\n", strerror(err));
		abort_startup(cache, gc_tid, lfd);
		return 1;
	}

	fprintf(stderr, "proxy listening on port %d, cache %zu MiB\n", port, cache_mb);

	int accept_result = run_accept_loop(cache, lfd);
	close_listener(&lfd);
	if (accept_result != 0) {
		fprintf(stderr, "accept loop terminated with an error; shutting down\n");
	}

	fprintf(stderr, "shutting down cache and waiting for workers...\n");
	if (stop_cache_and_join_gc(cache, gc_tid) != 0) {
		fprintf(stderr, "shutdown incomplete; cache is intentionally not freed\n");
		return 1;
	}

	if (wait_for_threads(SHUTDOWN_TIMEOUT_SEC) != 0) {
		fprintf(stderr, "shutdown incomplete; cache memory is intentionally not freed\n");
		return 1;
	}

	atomic_store(&signal_args.exit_requested, 1);
	err = pthread_kill(signal_tid, SIGUSR1);
	if (err != 0 && err != ESRCH) {
		fprintf(stderr, "pthread_kill(signal thread): %s\n", strerror(err));
		return 1;
	}
	err = pthread_join(signal_tid, NULL);
	if (err != 0) {
		fprintf(stderr, "pthread_join(signal thread): %s\n", strerror(err));
		return 1;
	}
	destroy_quiescent_cache(&cache);
	fprintf(stderr, "proxy stopped cleanly\n");
	return accept_result == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    proxy_options_t options;
    int parse_result = parse_options(argc, argv, &options);
    if (parse_result == 1)
        return 0;
    if (parse_result != 0)
        return 2;
    return run_proxy(options.port, options.cache_mb);
}