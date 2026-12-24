#define _GNU_SOURCE
#include "common.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define COPY_SIZE 65536
#define MAX_CLIENTS 1024
#define THREAD_STACK (256 * 1024)
#define IDLE_SECONDS 60

extern char **environ;

/* ---------- sockets ---------- */

void conn_init(Conn *c, int fd)
{
    c->fd = fd;
    c->start = c->end = 0;
}

static ssize_t read_some(int fd, void *out, size_t size)
{
    ssize_t got;
    do got = read(fd, out, size); while (got < 0 && errno == EINTR);
    return got;
}

ssize_t conn_read(Conn *c, void *out, size_t size)
{
    size_t ready = c->end - c->start;
    if (ready == 0)
        return read_some(c->fd, out, size);
    if (ready > size)
        ready = size;
    memcpy(out, c->data + c->start, ready);
    c->start += ready;
    return (ssize_t)ready;
}

int conn_line(Conn *c, char *out, size_t size)
{
    size_t used = 0;
    for (;;) {
        if (c->start == c->end) {
            ssize_t got = read_some(c->fd, c->data, sizeof c->data);
            if (got <= 0)
                return -1;
            c->start = 0;
            c->end = (size_t)got;
        }
        char letter = c->data[c->start++];
        if (letter == '\n') {
            out[used] = '\0';
            return 0;
        }
        if (used + 1 >= size)
            return -1;
        out[used++] = letter;
    }
}

int send_all(int fd, const void *data, size_t size)
{
    const char *next = data;
    while (size > 0) {
        ssize_t sent = write(fd, next, size);
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent <= 0)
            return -1;
        next += sent;
        size -= (size_t)sent;
    }
    return 0;
}

int send_line(int fd, const char *format, ...)
{
    char line[LINE_SIZE];
    va_list args;
    va_start(args, format);
    int size = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (size < 0 || (size_t)size + 1 >= sizeof line)
        return -1;
    line[size++] = '\n';
    return send_all(fd, line, (size_t)size);
}

/* Moves size bytes from a client to a file or another server. If writing fails, the
   rest is still read, so the client can finish sending and then see the error. */
int conn_relay(Conn *from, int to, unsigned long long size, int *write_failed)
{
    char *block = malloc(COPY_SIZE);
    if (!block)
        return -1;
    while (size > 0) {
        size_t want = size < COPY_SIZE ? (size_t)size : COPY_SIZE;
        ssize_t got = conn_read(from, block, want);
        if (got <= 0) {
            free(block);
            return -1;
        }
        if (!*write_failed && send_all(to, block, (size_t)got) != 0)
            *write_failed = 1;
        size -= (unsigned long long)got;
    }
    free(block);
    return 0;
}

int conn_skip(Conn *c, unsigned long long size)
{
    int failed = 1;
    return conn_relay(c, -1, size, &failed);
}

/* ---------- names and paths ---------- */

const char *file_ext(const char *name)
{
    static const char *known[] = {".c", ".pdf", ".txt", ".zip"};
    const char *dot = strrchr(name, '.');
    for (size_t i = 0; dot && i < sizeof known / sizeof *known; i++)
        if (strcasecmp(dot, known[i]) == 0)
            return known[i];
    return "";
}

int safe_path(const char *path)
{
    if (!path || strlen(path) > 1024)
        return 0;
    for (const char *p = path; *p; p++)
        if ((unsigned char)*p < 32 || *p == '|' || *p == 127)
            return 0;
    for (const char *part = path; *part; ) {
        size_t size = strcspn(part, "/");
        if ((size == 2 && strncmp(part, "..", 2) == 0) || strncmp(part, ".tmp", 4) == 0)
            return 0;
        part += size;
        part += strspn(part, "/");
    }
    return 1;
}

int safe_name(const char *name)
{
    return name && *name && strlen(name) < 256 && !strchr(name, '/') && strcmp(name, ".") != 0 && safe_path(name);
}

int parse_size(const char *text, unsigned long long *size)
{
    /* Ten digits are enough for the largest file, so the number can never overflow. */
    size_t digits = text ? strspn(text, "0123456789") : 0;
    if (digits == 0 || digits > 10 || text[digits] != '\0')
        return -1;
    *size = strtoull(text, NULL, 10);
    return *size > MAX_FILE_BYTES ? -1 : 0;
}

static int join(char *out, size_t size, const char *a, const char *b)
{
    int used = snprintf(out, size, "%s/%s", a, b);
    return used < 0 || (size_t)used >= size ? -1 : 0;
}

/* ---------- storage ---------- */

static int make_folders(char *path)
{
    for (char *p = path + 1; ; p++) {
        if (*p != '/' && *p != '\0')
            continue;
        char saved = *p;
        *p = '\0';
        int failed = mkdir(path, 0700) != 0 && errno != EEXIST;
        *p = saved;
        if (failed)
            return -1;
        if (saved == '\0')
            return 0;
    }
}

int storage_root(const char *server, char *root, size_t size)
{
    char temporary[PATH_SIZE];
    const char *home = getenv("HOME");
    if (!home || join(root, size, home, server) != 0 || join(temporary, sizeof temporary, root, ".tmp") != 0)
        return -1;
    return make_folders(temporary);
}

static int open_temporary(const char *root, char *path, size_t size)
{
    if (join(path, size, root, ".tmp/file_XXXXXX") != 0)
        return -1;
    return mkstemp(path);
}

/* Returns 0 when stored, 1 when the disk refused, -1 when the client went away. */
int store_file(Conn *c, const char *root, const char *dir, const char *name, unsigned long long size)
{
    char temporary[PATH_SIZE], folder[PATH_SIZE], final[PATH_SIZE];
    int file = open_temporary(root, temporary, sizeof temporary);
    if (file < 0)
        return conn_skip(c, size) == 0 ? 1 : -1;
    int failed = 0;
    int gone = conn_relay(c, file, size, &failed) != 0;
    if (close(file) != 0)
        failed = 1;
    if (!gone && !failed)
        failed = join(folder, sizeof folder, root, dir) != 0 || make_folders(folder) != 0 ||
                 join(final, sizeof final, folder, name) != 0 || rename(temporary, final) != 0;
    if (gone || failed)
        unlink(temporary);
    return gone ? -1 : failed;
}

int open_stored(const char *root, const char *path, unsigned long long *size)
{
    char full[PATH_SIZE];
    struct stat info;
    if (join(full, sizeof full, root, path) != 0)
        return -1;
    int file = open(full, O_RDONLY | O_NOFOLLOW);
    if (file < 0)
        return -1;
    if (fstat(file, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(file);
        return -1;
    }
    *size = (unsigned long long)info.st_size;
    return file;
}

int send_open_file(int socket, int file, unsigned long long size)
{
    char *block = malloc(COPY_SIZE);
    if (!block)
        return -1;
    int result = 0;
    while (size > 0 && result == 0) {
        ssize_t got = read_some(file, block, size < COPY_SIZE ? (size_t)size : COPY_SIZE);
        if (got <= 0 || send_all(socket, block, (size_t)got) != 0)
            result = -1;
        else
            size -= (unsigned long long)got;
    }
    free(block);
    return result;
}

int delete_stored(const char *root, const char *path)
{
    char full[PATH_SIZE];
    return join(full, sizeof full, root, path) == 0 ? unlink(full) : -1;
}

static int is_plain_file(const char *path)
{
    struct stat info;
    return lstat(path, &info) == 0 && S_ISREG(info.st_mode);
}

int send_names(int socket, const char *root, const char *dir, const char *ext, const char *prefix)
{
    char folder[PATH_SIZE], full[PATH_SIZE];
    struct dirent **entries = NULL;
    if (join(folder, sizeof folder, root, dir) != 0)
        return 0;
    int count = scandir(folder, &entries, NULL, alphasort);
    int result = 0;
    for (int i = 0; i < count; i++) {
        const char *name = entries[i]->d_name;
        if (result == 0 && strcmp(file_ext(name), ext) == 0 && join(full, sizeof full, folder, name) == 0 && is_plain_file(full))
            result = send_line(socket, "%s%s", prefix, name);
        free(entries[i]);
    }
    free(entries);
    return result;
}

/* Lists matching files below "path", which is one shared buffer that grows and shrinks.
   Deep folders therefore use very little of a thread's small stack. */
static int list_for_archive(FILE *list, char *path, size_t root_size, const char *ext, int depth)
{
    DIR *folder = depth > 200 ? NULL : opendir(path);
    if (!folder)
        return 0;
    size_t size = strlen(path);
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(folder))) {
        const char *name = entry->d_name;
        struct stat info;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strncmp(name, ".tmp", 4) == 0 || strchr(name, '\n') ||
            size + strlen(name) + 2 > PATH_SIZE)
            continue;
        snprintf(path + size, PATH_SIZE - size, "/%s", name);
        if (lstat(path, &info) == 0) {
            if (S_ISDIR(info.st_mode))
                found += list_for_archive(list, path, root_size, ext, depth + 1);
            else if (S_ISREG(info.st_mode) && strcmp(file_ext(name), ext) == 0) {
                fprintf(list, ".%s\n", path + root_size);
                found++;
            }
        }
        path[size] = '\0';
    }
    closedir(folder);
    return found;
}

/* Builds a tar without a shell, so file names can never run as commands. */
int make_archive(const char *root, const char *ext, unsigned long long *size)
{
    char list_path[PATH_SIZE], tar_path[PATH_SIZE];
    int list_file = open_temporary(root, list_path, sizeof list_path);
    if (list_file < 0)
        return -1;
    int tar_file = open_temporary(root, tar_path, sizeof tar_path);
    FILE *list = fdopen(list_file, "w");
    char path[PATH_SIZE];
    snprintf(path, sizeof path, "%s", root);
    int found = list ? list_for_archive(list, path, strlen(root), ext, 0) : 0;
    int ready = list && fclose(list) == 0 && tar_file >= 0 && found > 0;
    if (ready) {
        char *command[] = {"tar", "-cf", tar_path, "-C", (char *)root, "-T", list_path, NULL};
        pid_t child;
        int status = 1;
        ready = posix_spawnp(&child, "tar", NULL, NULL, command, environ) == 0;
        if (ready) {
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) { }
            ready = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
    }
    struct stat info;
    if (ready && fstat(tar_file, &info) == 0)
        *size = (unsigned long long)info.st_size;
    else
        ready = 0;
    unlink(list_path);
    unlink(tar_path);  /* The open file stays readable until it is closed. */
    if (!ready && tar_file >= 0)
        close(tar_file);
    return ready ? tar_file : -1;
}

/* ---------- running a server ---------- */

static void prepare_socket(int fd)
{
    struct timeval limit = {IDLE_SECONDS, 0};
    int yes = 1;
    /* Send small messages at once. Otherwise Linux can hold them for 40 ms. */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
}

/* Tries again for a short time, so a server that is restarting is not reported as down. */
int connect_to(const char *host, int port, int tries)
{
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1)
        return -1;
    for (int i = 0; i < tries; i++) {
        if (i > 0) {
            struct timespec pause = {0, 250000000};
            nanosleep(&pause, NULL);
        }
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            continue;
        if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0) {
            prepare_socket(fd);
            return fd;
        }
        close(fd);
    }
    return -1;
}

typedef struct {
    int fd;
    void (*handle)(int fd);
} Job;

static pthread_mutex_t clients_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t client_left = PTHREAD_COND_INITIALIZER;
static int clients = 0;

static void leave(void)
{
    pthread_mutex_lock(&clients_lock);
    clients--;
    pthread_cond_signal(&client_left);
    pthread_mutex_unlock(&clients_lock);
}

static void *client_thread(void *argument)
{
    Job job = *(Job *)argument;
    free(argument);
    prepare_socket(job.fd);
    job.handle(job.fd);
    close(job.fd);
    leave();
    return NULL;
}

/* The main thread only accepts clients. Each client gets its own POSIX thread.
   At the limit, new clients wait in line until another one leaves. */
int run_server(const char *name, int port, void (*handle)(int fd))
{
    signal(SIGPIPE, SIG_IGN);
    struct rlimit files;
    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 4096) {
        files.rlim_cur = files.rlim_max == RLIM_INFINITY || files.rlim_max > 4096 ? 4096 : files.rlim_max;
        setrlimit(RLIMIT_NOFILE, &files);
    }

    const char *host = getenv("DFS_BIND") ? getenv("DFS_BIND") : "127.0.0.1";
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons((uint16_t)port);
    int yes = 1, listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0 || inet_pton(AF_INET, host, &address.sin_addr) != 1 ||
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) != 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) != 0 || listen(listener, SOMAXCONN) != 0) {
        fprintf(stderr, "[%s] cannot listen on %s:%d: %s\n", name, host, port, strerror(errno));
        return 1;
    }
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    fprintf(stderr, "[%s] listening on %s:%d\n", name, host, port);

    pthread_attr_t settings;
    pthread_attr_init(&settings);
    pthread_attr_setdetachstate(&settings, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&settings, THREAD_STACK);
    for (;;) {
        pthread_mutex_lock(&clients_lock);
        while (clients >= MAX_CLIENTS)
            pthread_cond_wait(&client_left, &clients_lock);
        clients++;
        pthread_mutex_unlock(&clients_lock);

        int fd = accept(listener, NULL, NULL);
        Job *job = fd >= 0 ? malloc(sizeof *job) : NULL;
        pthread_t thread;
        if (job) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            job->fd = fd;
            job->handle = handle;
            if (pthread_create(&thread, &settings, client_thread, job) == 0)
                continue;
            free(job);
        }
        if (fd >= 0)
            close(fd);
        leave();
    }
}
