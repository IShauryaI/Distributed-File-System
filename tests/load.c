/* Load tester. Every client is a thread that connects, uploads its own file,
   connects again, downloads it and compares the bytes.
     load PORT CLIENTS BYTES burst   all clients start at the same moment
     load PORT CLIENTS BYTES steady  all connections stay open for five seconds, and each client
                                     uploads and downloads five times at random moments */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int port, clients, steady;
#define TURNS 5
static size_t bytes;
static double *times; /* one slot for every upload and download */
static int *done;
static char *result; /* 'k' ok, 'c' connect failed, 'u' upload failed, 'd' download failed, 'x' wrong bytes */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t open_gate = PTHREAD_COND_INITIALIZER;
static int waiting = 0, phase = 0;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static void gate(void)
{
    pthread_mutex_lock(&lock);
    int mine = phase;
    if (++waiting == clients) {
        waiting = 0;
        phase++;
        pthread_cond_broadcast(&open_gate);
    } else
        while (mine == phase)
            pthread_cond_wait(&open_gate, &lock);
    pthread_mutex_unlock(&lock);
}

static int dial(void)
{
    struct sockaddr_in a = {0};
    struct timeval limit = {20, 0};
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int all(int fd, char *data, size_t size, int sending)
{
    while (size > 0) {
        ssize_t n = sending ? write(fd, data, size) : read(fd, data, size);
        if (n <= 0)
            return -1;
        data += n;
        size -= (size_t)n;
    }
    return 0;
}

static int line(int fd, char *out)
{
    for (int i = 0; i < 255; i++) {
        if (read(fd, out + i, 1) != 1)
            return -1;
        if (out[i] == '\n') {
            out[i] = '\0';
            return 0;
        }
    }
    return -1;
}

static void *client(void *argument)
{
    int id = (int)(size_t)argument;
    const char *ext[] = {"c", "pdf", "txt", "zip"};
    char head[256], *sent = malloc(bytes), *back = malloc(bytes);
    for (size_t i = 0; i < bytes; i++)
        sent[i] = (char)(id * 31 + i * 7 + i / 251);
    unsigned seed = (unsigned)id + 1;
    int turns = steady ? TURNS : 1;
    gate();
    double start = now();
    int fd = dial();
    result[id] = 'c';
    if (steady)
        gate(); /* Nobody starts until every connection is open. */
    for (int turn = 0; fd >= 0 && turn < turns; turn++) {
        if (steady) {
            struct timespec pause = {0, (long)(rand_r(&seed) % 1000) * 1000000L};
            nanosleep(&pause, NULL);
            start = now();
        }
        sent[0] = (char)turn;
        result[id] = 'u';
        int size = snprintf(head, sizeof head, "UPLOADF|1|~S1/load/%d/\nFILEMETA|same.%s|%zu\n", id, ext[id % 4], bytes);
        if (all(fd, head, (size_t)size, 1) != 0 || all(fd, sent, bytes, 1) != 0 || line(fd, head) != 0 || strcmp(head, "OK") != 0)
            break;
        times[(id * TURNS + turn) * 2] = now() - start;
        result[id] = 'd';
        start = now();
        if (!steady) {
            close(fd);
            fd = dial();
        }
        size_t got = 0;
        size = snprintf(head, sizeof head, "DOWNLF|1|~S1/load/%d/same.%s\n", id, ext[id % 4]);
        if (fd < 0 || all(fd, head, (size_t)size, 1) != 0 || line(fd, head) != 0 || sscanf(head, "FILERESP|%*[^|]|%zu", &got) != 1 ||
            got != bytes || all(fd, back, bytes, 0) != 0 || line(fd, head) != 0)
            break;
        times[(id * TURNS + turn) * 2 + 1] = now() - start;
        result[id] = memcmp(sent, back, bytes) == 0 ? 'k' : 'x';
        if (result[id] != 'k')
            break;
        done[id]++;
    }
    if (fd >= 0)
        close(fd);
    free(sent);
    free(back);
    return NULL;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    if (argc != 5)
        return 2;
    signal(SIGPIPE, SIG_IGN);
    port = atoi(argv[1]);
    clients = atoi(argv[2]);
    bytes = (size_t)atol(argv[3]);
    steady = strcmp(argv[4], "steady") == 0;
    struct rlimit files;
    getrlimit(RLIMIT_NOFILE, &files);
    if (files.rlim_cur < 4096) {
        files.rlim_cur = 4096;
        setrlimit(RLIMIT_NOFILE, &files);
    }
    size_t slots = (size_t)clients * TURNS * 2, n = 0;
    times = calloc(slots, sizeof *times);
    done = calloc((size_t)clients, sizeof *done);
    result = calloc((size_t)clients, 1);
    pthread_t *threads = calloc((size_t)clients, sizeof *threads);
    pthread_attr_t settings;
    pthread_attr_init(&settings);
    pthread_attr_setstacksize(&settings, 256 * 1024);
    for (int i = 0; i < clients; i++)
        if (pthread_create(&threads[i], &settings, client, (void *)(size_t)i) != 0)
            return 1;
    for (int i = 0; i < clients; i++)
        pthread_join(threads[i], NULL);
    int count[128] = {0}, finished = 0;
    for (int i = 0; i < clients; i++) {
        count[(int)result[i]]++;
        finished += done[i];
    }
    for (size_t i = 0; i < slots; i++)
        if (times[i] > 0)
            times[n++] = times[i];
    qsort(times, n, sizeof *times, compare);
    printf("{\"clients\":%d,\"asked\":%d,\"ok\":%d,\"connect_failed\":%d,\"upload_failed\":%d,\"download_failed\":%d,\"wrong_bytes\":%d,"
           "\"typical_ms\":%.1f,\"p95_ms\":%.1f,\"max_ms\":%.1f}\n",
           clients, clients * (steady ? TURNS : 1), finished, count['c'], count['u'], count['d'], count['x'],
           n ? times[n / 2] : 0, n ? times[n * 95 / 100] : 0, n ? times[n - 1] : 0);
    return count['k'] == clients ? 0 : 1;
}
