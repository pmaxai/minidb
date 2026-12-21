/* ./minidb serve PATH (SPEC stage 16): one database file for many clients
 * over a Unix socket and, with a token, TCP. The protocol is that of
 * --requests: one JSON object per line in each direction.
 *
 * Each connection has a thread and a session (hub.h) of its own; the main
 * thread only accepts connections and waits for SIGTERM or SIGINT. Then
 * it stops accepting, lets running statements finish, rolls open
 * transactions back and removes the socket file.
 *
 * Ownership: everything belongs to server_run, which returns the exit
 * code when all of it is gone. */
#ifndef MINIDB_SERVER_H
#define MINIDB_SERVER_H

typedef struct ServerOptions {
    const char *path;
    const char *socket;     /* NULL = PATH.sock */
    const char *listen;     /* HOST:PORT, NULL = no TCP */
    int max_connections;
} ServerOptions;

int server_run(const ServerOptions *opt);

#endif
