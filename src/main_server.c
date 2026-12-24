/* S1. Clients only talk to this server. It keeps .c files and passes the other
   types to S2 (.pdf), S3 (.txt) and S4 (.zip). */
#define _GNU_SOURCE
#include "common.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CONNECT_TRIES 8
#define MAX_LINKS 128          /* open connections to each storage server */
#define SMALL_FILE 65536       /* read fully before a storage server is needed */
#define UNAVAILABLE "storage server unavailable"

/* A storage server and its shared connections. Reusing them is faster than
   opening one per request, and it limits how much work reaches the server at once. */
typedef struct {
    const char *ext, *archive, *host;
    int port;
    pthread_mutex_t lock;
    pthread_cond_t returned;
    int idle[MAX_LINKS], idle_count, open_count;
} Backend;

static Backend backends[] = {
    {.ext = ".pdf", .archive = "pdfs.tar", .host = "127.0.0.1", .port = 5002, .lock = PTHREAD_MUTEX_INITIALIZER, .returned = PTHREAD_COND_INITIALIZER},
    {.ext = ".txt", .archive = "textiles.tar", .host = "127.0.0.1", .port = 5003, .lock = PTHREAD_MUTEX_INITIALIZER, .returned = PTHREAD_COND_INITIALIZER},
    {.ext = ".zip", .archive = NULL, .host = "127.0.0.1", .port = 5004, .lock = PTHREAD_MUTEX_INITIALIZER, .returned = PTHREAD_COND_INITIALIZER},
};
static char root[PATH_SIZE];

static Backend *backend_for(const char *ext)
{
    for (size_t i = 0; i < sizeof backends / sizeof *backends; i++)
        if (strcmp(backends[i].ext, ext) == 0)
            return &backends[i];
    return NULL;
}

/* Turns "~S1/folder/file" into "folder/file". Returns NULL if it is not allowed. */
static const char *inside_s1(const char *path)
{
    if (!path || strncmp(path, "~S1", 3) != 0 || (path[3] != '/' && path[3] != '\0'))
        return NULL;
    path += 3;
    path += strspn(path, "/");
    return safe_path(path) ? path : NULL;
}

/* ---------- shared connections ---------- */

static void drop_link(Backend *b, int fd)
{
    if (fd >= 0)
        close(fd);
    pthread_mutex_lock(&b->lock);
    b->open_count--;
    pthread_cond_signal(&b->returned);
    pthread_mutex_unlock(&b->lock);
}

static void return_link(Backend *b, int fd)
{
    pthread_mutex_lock(&b->lock);
    b->idle[b->idle_count++] = fd;
    pthread_cond_signal(&b->returned);
    pthread_mutex_unlock(&b->lock);
}

static int still_open(int fd)
{
    char byte;
    return recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
}

static int take_link(Backend *b)
{
    for (;;) {
        pthread_mutex_lock(&b->lock);
        while (b->idle_count == 0 && b->open_count >= MAX_LINKS)
            pthread_cond_wait(&b->returned, &b->lock);
        int fd = b->idle_count > 0 ? b->idle[--b->idle_count] : -1;
        if (fd < 0)
            b->open_count++;
        pthread_mutex_unlock(&b->lock);
        if (fd < 0) {
            fd = connect_to(b->host, b->port, CONNECT_TRIES);
            if (fd < 0)
                drop_link(b, -1);
            return fd;
        }
        if (still_open(fd))
            return fd;
        drop_link(b, fd);  /* The storage server restarted or closed it. */
    }
}

/* Sends one request and reads the first line of the answer. If the server restarts
   at that moment, it asks once more. The caller gives the connection back. */
static int ask(Backend *b, Conn *c, char *answer, size_t size, const char *command, const char *path)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        int fd = take_link(b);
        if (fd < 0)
            return -1;
        conn_init(c, fd);
        if (send_line(fd, "%s|%s", command, path) == 0 && conn_line(c, answer, size) == 0)
            return 0;
        drop_link(b, fd);
    }
    return -1;
}

/* ---------- uploadf ---------- */

static int read_block(Conn *c, char *block, size_t size)
{
    while (size > 0) {
        ssize_t got = conn_read(c, block, size);
        if (got <= 0)
            return -1;
        block += got;
        size -= (size_t)got;
    }
    return 0;
}

/* Sends a file to its storage server. The first part is read from the client before a
   connection is taken, so slow clients with small files never hold one up. */
static const char *upload_remote(Conn *client, Backend *b, const char *dir, const char *name, unsigned long long size, int *gone)
{
    size_t first = size < SMALL_FILE ? (size_t)size : SMALL_FILE;
    unsigned long long rest = size - first;
    char *block = malloc(first ? first : 1), answer[LINE_SIZE];
    const char *problem = UNAVAILABLE;
    if (!block || read_block(client, block, first) != 0) {
        free(block);
        *gone = 1;
        return problem;
    }
    /* A whole small file is still in memory, so it can be sent again after a restart. */
    for (int attempt = 0; attempt < (rest == 0 ? 2 : 1); attempt++) {
        int fd = take_link(b), failed = 0;
        if (fd < 0)
            break;
        if (send_line(fd, "STORE|%s|%s|%llu", *dir ? dir : ".", name, size) != 0 || send_all(fd, block, first) != 0)
            failed = 1;
        /* If the client leaves early, the storage server sees a short file and throws it away. */
        *gone = rest > 0 && conn_relay(client, fd, rest, &failed) != 0;
        rest = 0;
        Conn c;
        conn_init(&c, fd);
        if (*gone || failed || conn_line(&c, answer, sizeof answer) != 0) {
            drop_link(b, fd);
            if (*gone)
                break;
            continue;
        }
        return_link(b, fd);
        problem = strcmp(answer, "OK") == 0 ? NULL : "disk error";
        break;
    }
    if (rest > 0)
        *gone = conn_skip(client, rest) != 0;
    free(block);
    return problem;
}

/* Returns NULL when the file is stored, or the reason it was not.
   Sets *gone when the client can no longer be used. */
static const char *upload_one(Conn *client, const char *dir, const char *name, unsigned long long size, int *gone)
{
    const char *ext = file_ext(name ? name : "");
    if (!safe_name(name) || !*ext) {
        *gone = conn_skip(client, size) != 0;
        return safe_name(name) ? "unsupported file type" : "bad file name";
    }
    if (strcmp(ext, ".c") != 0)
        return upload_remote(client, backend_for(ext), dir, name, size, gone);
    int result = store_file(client, root, dir, name, size);
    *gone = result < 0;
    return result == 0 ? NULL : "disk error";
}

static int upload(Conn *client, char **save)
{
    char *count_text = strtok_r(NULL, "|", save), *path = strtok_r(NULL, "|", save);
    int count = count_text ? atoi(count_text) : 0;
    const char *dir = inside_s1(path);
    if (count < 1 || count > 3) {
        send_line(client->fd, "ERR|bad upload header");
        return -1;
    }
    char errors[1024] = "";
    for (int i = 0; i < count; i++) {
        char meta[LINE_SIZE], *inner = NULL;
        unsigned long long size;
        if (conn_line(client, meta, sizeof meta) != 0)
            return -1;
        char *tag = strtok_r(meta, "|", &inner), *name = strtok_r(NULL, "|", &inner);
        if (!tag || strcmp(tag, "FILEMETA") != 0 || parse_size(strtok_r(NULL, "|", &inner), &size) != 0) {
            send_line(client->fd, "ERR|bad file header");
            return -1;
        }
        int gone = 0;
        const char *reason;
        if (dir)
            reason = upload_one(client, dir, name, size, &gone);
        else {
            gone = conn_skip(client, size) != 0;
            reason = "bad path";
        }
        if (gone)
            return -1;
        if (reason) {
            size_t used = strlen(errors);
            snprintf(errors + used, sizeof errors - used, "%s%.200s: %s", used ? ", " : "", safe_name(name) ? name : "file", reason);
        }
    }
    return *errors ? send_line(client->fd, "ERR|not stored: %s", errors) : send_line(client->fd, "OK");
}

/* ---------- downlf, downltar ---------- */

static int send_local(int fd, int file, const char *name, unsigned long long size)
{
    int result = send_line(fd, "FILERESP|%s|%llu", name, size) == 0 ? send_open_file(fd, file, size) : -1;
    close(file);
    return result;
}

/* Returns 0 when sent, 1 when the file is missing, 2 when the server is down, -1 when the client must be dropped. */
static int send_remote(int fd, Backend *b, const char *command, const char *path, const char *name)
{
    Conn c;
    char answer[LINE_SIZE];
    unsigned long long size;
    if (ask(b, &c, answer, sizeof answer, command, path) != 0)
        return 2;
    int result = 1;
    if (strncmp(answer, "OK|", 3) == 0 && parse_size(answer + 3, &size) == 0) {
        int failed = send_line(fd, "FILERESP|%s|%llu", name, size) != 0;
        if (conn_relay(&c, fd, size, &failed) != 0) {
            drop_link(b, c.fd);
            return -1;
        }
        result = failed ? -1 : 0;
    }
    return_link(b, c.fd);
    return result;
}

static int download(Conn *client, char **save)
{
    char *count_text = strtok_r(NULL, "|", save);
    int count = count_text ? atoi(count_text) : 0;
    if (count < 1 || count > 2)
        return send_line(client->fd, "ERR|bad downlf header");
    for (int i = 0; i < count; i++) {
        char *asked = strtok_r(NULL, "|", save);
        const char *path = inside_s1(asked), *ext = path ? file_ext(path) : "";
        const char *slash = path ? strrchr(path, '/') : NULL, *name = slash ? slash + 1 : path;
        unsigned long long size;
        int result = 1;
        if (strcmp(ext, ".c") == 0) {
            int file = open_stored(root, path, &size);
            if (file >= 0)
                result = send_local(client->fd, file, name, size);
        } else if (*ext)
            result = send_remote(client->fd, backend_for(ext), "FETCH", path, name);
        if (result < 0)
            return -1;
        if (result > 0 && send_line(client->fd, "FILENOTFOUND|%s%s", asked ? asked : "", result == 2 ? "|" UNAVAILABLE : "") != 0)
            return -1;
    }
    return send_line(client->fd, "DONE");
}

static int archive(Conn *client, char **save)
{
    char *type = strtok_r(NULL, "|", save);
    Backend *b = type ? backend_for(type) : NULL;
    if (type && strcmp(type, ".c") == 0) {
        unsigned long long size;
        int file = make_archive(root, ".c", &size);
        return file < 0 ? send_line(client->fd, "ERR|no .c files") : send_local(client->fd, file, "cfiles.tar", size);
    }
    if (!b || !b->archive)
        return send_line(client->fd, "ERR|unsupported type");
    int result = send_remote(client->fd, b, "TAR", "", b->archive);
    return result <= 0 ? result : send_line(client->fd, result == 2 ? "ERR|" UNAVAILABLE : "ERR|no %s files", type);
}

/* ---------- removef, dispfnames ---------- */

static int removef(Conn *client, char **save)
{
    char *count_text = strtok_r(NULL, "|", save);
    int count = count_text ? atoi(count_text) : 0;
    if (count < 1 || count > 2)
        return send_line(client->fd, "ERR|bad removef header");
    for (int i = 0; i < count; i++) {
        char *asked = strtok_r(NULL, "|", save), answer[LINE_SIZE];
        const char *path = inside_s1(asked), *ext = path ? file_ext(path) : "", *problem = NULL;
        Conn c;
        if (!path)
            problem = "bad path";
        else if (!*ext)
            problem = "unsupported file type";
        else if (strcmp(ext, ".c") == 0)
            problem = delete_stored(root, path) == 0 ? NULL : "not found";
        else if (ask(backend_for(ext), &c, answer, sizeof answer, "DELETE", path) != 0)
            problem = UNAVAILABLE;
        else {
            return_link(backend_for(ext), c.fd);
            problem = strcmp(answer, "OK") == 0 ? NULL : "not found";
        }
        int sent = problem ? send_line(client->fd, "REMERR|%s|%s", asked ? asked : "", problem) : send_line(client->fd, "REMOK|%s", asked);
        if (sent != 0)
            return -1;
    }
    return 0;
}

static int list(Conn *client, char **save)
{
    const char *dir = inside_s1(strtok_r(NULL, "|", save));
    if (!dir)
        return send_line(client->fd, "ERR|bad path");
    if (send_line(client->fd, "LISTBEGIN") != 0 || send_names(client->fd, root, dir, ".c", "NAME|.c|") != 0)
        return -1;
    for (size_t i = 0; i < sizeof backends / sizeof *backends; i++) {
        Backend *b = &backends[i];
        Conn c;
        char answer[LINE_SIZE];
        int result = 0, more = ask(b, &c, answer, sizeof answer, "LIST", dir) == 0;
        if (!more)
            result = send_line(client->fd, "NOTE|%s files are not listed: %s", b->ext, UNAVAILABLE);
        else {
            while (result == 0 && strncmp(answer, "NAME|", 5) == 0) {
                result = send_line(client->fd, "NAME|%s|%s", b->ext, answer + 5);
                if (conn_line(&c, answer, sizeof answer) != 0)
                    answer[0] = '\0';
            }
            if (strcmp(answer, "END") == 0)
                return_link(b, c.fd);
            else {
                drop_link(b, c.fd);
                if (result == 0)
                    result = send_line(client->fd, "NOTE|%s files may be missing: %s", b->ext, UNAVAILABLE);
            }
        }
        if (result != 0)
            return -1;
    }
    return send_line(client->fd, "LISTEND");
}

static void handle(int fd)
{
    Conn client;
    char line[LINE_SIZE];
    int result = 0;
    conn_init(&client, fd);
    while (result == 0 && conn_line(&client, line, sizeof line) == 0) {
        char *save = NULL, *command = strtok_r(line, "|", &save);
        if (!command)
            result = send_line(fd, "ERR|empty command");
        else if (strcmp(command, "UPLOADF") == 0)
            result = upload(&client, &save);
        else if (strcmp(command, "DOWNLF") == 0)
            result = download(&client, &save);
        else if (strcmp(command, "REMOVEF") == 0)
            result = removef(&client, &save);
        else if (strcmp(command, "DOWNTAR") == 0)
            result = archive(&client, &save);
        else if (strcmp(command, "DISP") == 0)
            result = list(&client, &save);
        else
            result = send_line(fd, strcmp(command, "PING") == 0 ? "OK" : "ERR|unknown command");
    }
}

int main(int argc, char **argv)
{
    for (int i = 0; i < 3; i++)
        if (argc > 3 + 2 * i) {
            backends[i].host = argv[2 + 2 * i];
            backends[i].port = atoi(argv[3 + 2 * i]);
        }
    if (storage_root("S1", root, sizeof root) != 0) {
        fprintf(stderr, "[S1] cannot create the storage folder\n");
        return 1;
    }
    return run_server("S1", argc > 1 ? atoi(argv[1]) : 5001, handle);
}
