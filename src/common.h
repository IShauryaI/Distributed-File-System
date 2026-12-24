#ifndef DFS_COMMON_H
#define DFS_COMMON_H

#include <stddef.h>
#include <sys/types.h>

#define LINE_SIZE 4096
#define PATH_SIZE 4096
#define MAX_FILE_BYTES (4ULL * 1024 * 1024 * 1024)

/* A socket with a read buffer, so reading a line does not need one call per letter. */
typedef struct {
    int fd;
    size_t start, end;
    char data[16384];
} Conn;

void conn_init(Conn *c, int fd);
ssize_t conn_read(Conn *c, void *out, size_t size);     /* reads what is ready, up to size */
int conn_line(Conn *c, char *out, size_t size);         /* 0 on success, -1 if closed or too long */
int conn_skip(Conn *c, unsigned long long size);        /* reads and ignores size bytes */
int conn_relay(Conn *from, int to, unsigned long long size, int *write_failed);

int send_all(int fd, const void *data, size_t size);
int send_line(int fd, const char *format, ...);

const char *file_ext(const char *name);
int safe_path(const char *path);                        /* no "..", no control characters */
int safe_name(const char *name);                        /* a safe path with no slash in it */
int parse_size(const char *text, unsigned long long *size);

/* Storage. Every file is written to a temporary name first and then renamed,
   so other clients see either the whole file or nothing. */
int storage_root(const char *server, char *root, size_t size);
int store_file(Conn *c, const char *root, const char *dir, const char *name, unsigned long long size);
int open_stored(const char *root, const char *path, unsigned long long *size);
int send_open_file(int socket, int file, unsigned long long size);
int delete_stored(const char *root, const char *path);
int send_names(int socket, const char *root, const char *dir, const char *ext, const char *prefix);
int make_archive(const char *root, const char *ext, unsigned long long *size); /* open file, or -1 */

int connect_to(const char *host, int port, int tries);
int run_server(const char *name, int port, void (*handle)(int fd));

#endif
