/* S2, S3 and S4. The Makefile builds this file three times, once per file type.
   Only S1 talks to these servers. */
#define _GNU_SOURCE
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SERVER_NAME
#define SERVER_NAME "S2"
#define FILE_EXT ".pdf"
#define DEFAULT_PORT 5002
#endif

static char root[PATH_SIZE];

/* Returns -1 when the connection can no longer be used. */
static int store(Conn *c, char *rest)
{
    char *save = NULL;
    char *dir = strtok_r(rest, "|", &save), *name = strtok_r(NULL, "|", &save);
    unsigned long long size;
    if (parse_size(strtok_r(NULL, "|", &save), &size) != 0)
        return -1;
    if (!safe_path(dir) || !safe_name(name) || strcmp(file_ext(name), FILE_EXT) != 0)
        return conn_skip(c, size) == 0 ? send_line(c->fd, "ERR|bad path") : -1;
    int result = store_file(c, root, dir, name, size);
    return result < 0 ? -1 : send_line(c->fd, result == 0 ? "OK" : "ERR|disk error");
}

/* "size" is a pointer because the caller opens the file in the same call, and C may
   work out the arguments in any order. Passing the value sent empty files on Linux. */
static int send_open(int fd, int file, const unsigned long long *size)
{
    if (file < 0)
        return send_line(fd, "ERR|not found");
    int result = send_line(fd, "OK|%llu", *size) == 0 ? send_open_file(fd, file, *size) : -1;
    close(file);
    return result;
}

static void handle(int fd)
{
    Conn c;
    char line[LINE_SIZE];
    unsigned long long size = 0;
    int result = 0;
    conn_init(&c, fd);
    while (result == 0 && conn_line(&c, line, sizeof line) == 0) {
        char *rest = strchr(line, '|');
        if (rest)
            *rest++ = '\0';
        else
            rest = line + strlen(line);
        int allowed = safe_path(rest) && strcmp(file_ext(rest), FILE_EXT) == 0;
        if (strcmp(line, "STORE") == 0)
            result = store(&c, rest);
        else if (strcmp(line, "FETCH") == 0)
            result = send_open(fd, allowed ? open_stored(root, rest, &size) : -1, &size);
        else if (strcmp(line, "DELETE") == 0)
            result = send_line(fd, allowed && delete_stored(root, rest) == 0 ? "OK" : "ERR|not found");
        else if (strcmp(line, "TAR") == 0)
            result = send_open(fd, make_archive(root, FILE_EXT, &size), &size);
        else if (strcmp(line, "LIST") == 0) {
            if (safe_path(rest))
                result = send_names(fd, root, rest, FILE_EXT, "NAME|");
            if (result == 0)
                result = send_line(fd, "END");
        } else
            result = send_line(fd, strcmp(line, "PING") == 0 ? "OK" : "ERR|unknown command");
    }
}

int main(int argc, char **argv)
{
    if (storage_root(SERVER_NAME, root, sizeof root) != 0) {
        fprintf(stderr, "[%s] cannot create the storage folder\n", SERVER_NAME);
        return 1;
    }
    return run_server(SERVER_NAME, argc > 1 ? atoi(argv[1]) : DEFAULT_PORT, handle);
}
