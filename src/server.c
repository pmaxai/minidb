#include "server.h"

#include "embed.h"
#include "exec.h"
#include "hub.h"
#include "output.h"
#include "requests.h"
#include "strbuf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { MAX_LISTEN = 8, MAX_REFUSED = 32, REQUEST_MAX = 1 << 30 };
/* Deep expressions recurse as far on these threads as on the main one. */
#define STACK_BYTES ((size_t)16 << 20)

typedef struct Server Server;

typedef struct Conn {
    struct Conn *next;
    Server *srv;
    int fd;
    bool tcp;
    bool refused;    /* past --max-connections: gets the error only */
} Conn;

struct Server {
    Hub *hub;
    const char *token; /* NULL = none (no TCP then) */
    int max;
    int fds[MAX_LISTEN]; /* listening; fds[0] is the Unix socket */
    int nfds;
    char *sock_path;
    pthread_mutex_t mu;  /* conns, counts */
    pthread_cond_t gone; /* a connection ended */
    Conn *conns;
    int nconns, nrefused;
    bool stopping;       /* (atomic) */
};

/* ---- signals: written to a pipe the main thread polls ---- */

static int wake_fd = -1;

static void on_signal(int sig) {
    (void)sig;
    int e = errno;
    ssize_t r = write(wake_fd, "x", 1);
    (void)r;
    errno = e;
}

/* ---- one connection ---- */

static bool stopping(const Server *s) { return __atomic_load_n(&s->stopping, __ATOMIC_ACQUIRE); }

static bool send_all(int fd, StrBuf *out) {
    size_t off = 0;
    while (off < out->len) {
#ifdef MSG_NOSIGNAL
        ssize_t w = send(fd, out->buf + off, out->len - off, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, out->buf + off, out->len - off, 0);
#endif
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        off += (size_t)w;
    }
    sb_clear(out);
    return true;
}

/* Sends what is left and lets the client read it: closing at once, while
 * a request of the client is on its way, could throw the answer away. */
static void part(int fd, StrBuf *out) {
    if (!send_all(fd, out)) return;
    shutdown(fd, SHUT_WR);
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char buf[4096];
    for (int i = 0; i < 1000 && read(fd, buf, sizeof buf) > 0; i++) {
    }
}

typedef struct Auth {
    const char *token;
    bool ok;
} Auth;

/* (The time taken does not tell how much of the token was right.) */
static bool check_token(void *ud, const char *token, size_t n) {
    Auth *a = ud;
    size_t want = a->token ? strlen(a->token) : 0;
    unsigned char diff = n != want || !a->token;
    for (size_t i = 0; i < n; i++) diff |= (unsigned char)(token[i] ^ (want ? a->token[i % want] : 0));
    a->ok = !diff;
    return a->ok;
}

/* Reads requests until the client leaves or the server stops. Answers
 * to requests that arrived together are sent together, but never kept
 * back while something that may take time runs. */
static void serve(Conn *c, Db *db) {
    StrBuf in, out;
    sb_init(&in);
    sb_init(&out);
    Output o;
    out_init_buf(&o, &out);
    Req *req = requests_open(db, &o);
    Auth auth = {c->srv->token, false};
    if (c->tcp) requests_auth(req, check_token, &auth);
    bool must_auth = c->tcp;
    size_t start = 0, seen = 0; /* no newline in in[start .. seen) */
    while (!stopping(c->srv)) {
        if (seen < start) seen = start;
        char *nl = seen < in.len ? memchr(in.buf + seen, '\n', in.len - seen) : NULL;
        if (!nl) {
            seen = in.len;
            if (start) {
                memmove(in.buf, in.buf + start, in.len - start);
                in.len -= start;
                seen -= start;
                start = 0;
            }
            if (out.len && !send_all(c->fd, &out)) break;
            db_idle(db, c->fd);
            if (in.len > REQUEST_MAX) {
                requests_refuse(&o, "too_complex", "the request is too long", "a request is one line of at most 1 GB");
                part(c->fd, &out);
                break;
            }
            sb_reserve(&in, 1 << 16);
            ssize_t got = read(c->fd, in.buf + in.len, 1 << 16);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            in.len += (size_t)got;
            continue;
        }
        const char *line = in.buf + start;
        size_t n = (size_t)(nl - line);
        start += n + 1;
        if (out.len && (out.len > 1 << 16 || !requests_quick(req, line, n)) && !send_all(c->fd, &out)) break;
        if (must_auth) {
            static const char key[] = "\"auth\"";
            bool is_auth = false;
            for (size_t i = 0; i + sizeof key - 1 <= n && !is_auth; i++) is_auth = memcmp(line + i, key, sizeof key - 1) == 0;
            if (is_auth) {
                requests_line(req, line, n);
            } else {
                requests_refuse(&o, "not_authorized", "the first request must be {\"auth\": \"<token>\"}",
                                "send the server's MINIDB_TOKEN first");
            }
            if (!auth.ok) {
                part(c->fd, &out);
                break;
            }
            must_auth = false;
            continue;
        }
        hub_settle(db);
        const size_t from = out.len;
        requests_line(req, line, n);
        hub_answer(db, c->fd, &out, from); /* (a commit: whoever writes it may send the answer) */
    }
    hub_settle(db);
    if (out.len) send_all(c->fd, &out);
    requests_close(req);
    out_free(&o);
    sb_free(&in);
    sb_free(&out);
}

static void *conn_main(void *arg) {
    Conn *c = arg;
    Server *s = c->srv;
    if (c->refused) {
        StrBuf out;
        Output o;
        sb_init(&out);
        out_init_buf(&o, &out);
        requests_refuse(&o, "too_many_connections", "the server has no free connection",
                        "try again later, or start the server with a larger --max-connections");
        part(c->fd, &out);
        out_free(&o);
        sb_free(&out);
    } else {
        Db *db = hub_session(s->hub);
        serve(c, db);
        hub_session_close(db);
    }
    pthread_mutex_lock(&s->mu);
    Conn **p = &s->conns;
    while (*p != c) p = &(*p)->next;
    *p = c->next;
    if (c->refused) s->nrefused--;
    else s->nconns--;
    close(c->fd); /* (with the lock: the main thread may be shutting it down) */
    pthread_cond_signal(&s->gone);
    pthread_mutex_unlock(&s->mu);
    free(c);
    return NULL;
}

static void accept_one(Server *s, int k) {
    int fd = accept(s->fds[k], NULL, NULL);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) usleep(10000);
        return;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    Conn *c = xcalloc(1, sizeof *c);
    c->srv = s;
    c->fd = fd;
    c->tcp = k > 0;
    if (c->tcp) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    }
    pthread_mutex_lock(&s->mu);
    c->refused = s->nconns >= s->max;
    bool drop = c->refused && s->nrefused >= MAX_REFUSED;
    if (!drop) {
        if (c->refused) s->nrefused++;
        else s->nconns++;
        c->next = s->conns;
        s->conns = c;
    }
    pthread_mutex_unlock(&s->mu);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, STACK_BYTES);
    if (!drop && pthread_create(&th, &at, conn_main, c) != 0) {
        pthread_mutex_lock(&s->mu);
        s->conns = c->next; /* (only this thread adds connections) */
        if (c->refused) s->nrefused--;
        else s->nconns--;
        pthread_mutex_unlock(&s->mu);
        drop = true;
    }
    pthread_attr_destroy(&at);
    if (drop) {
        close(fd);
        free(c);
    }
}

/* ---- listening ---- */

static bool fail(const char *what, const char *where, const char *why) {
    fprintf(stderr, "minidb: cannot %s %s: %s\n", what, where, why);
    return false;
}

/* A socket file nobody answers on is left over from a killed server. */
static bool remove_stale(const struct sockaddr_un *a) {
    struct stat st;
    if (lstat(a->sun_path, &st) != 0) return true;
    if (!S_ISSOCK(st.st_mode)) return fail("listen on", a->sun_path, "the file exists and is not a socket");
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    bool alive = fd >= 0 && connect(fd, (const struct sockaddr *)a, sizeof *a) == 0;
    if (fd >= 0) close(fd);
    if (alive) return fail("listen on", a->sun_path, "another server uses it");
    unlink(a->sun_path);
    return true;
}

static bool listen_unix(Server *s) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(s->sock_path) >= sizeof a.sun_path) {
        return fail("listen on", s->sock_path, "the path is too long for a socket (see --socket)");
    }
    strcpy(a.sun_path, s->sock_path);
    if (!remove_stale(&a)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return fail("listen on", s->sock_path, strerror(errno));
    mode_t old = umask(0177); /* (never open to others, not even for a moment) */
    bool ok = bind(fd, (const struct sockaddr *)&a, sizeof a) == 0;
    umask(old);
    if (!ok || chmod(s->sock_path, 0600) != 0 || listen(fd, 128) != 0) {
        fail("listen on", s->sock_path, strerror(errno));
        close(fd);
        return false;
    }
    s->fds[s->nfds++] = fd;
    return true;
}

/* HOST:PORT, [IPv6]:PORT; the address with the port really used (PORT 0:
 * a free one) goes to shown. */
static bool listen_tcp(Server *s, const char *where, StrBuf *shown) {
    const char *colon = strrchr(where, ':');
    if (!colon || colon == where || !colon[1]) return fail("listen on", where, "expected HOST:PORT");
    const char *h = where, *he = colon;
    if (*h == '[' && he[-1] == ']') h++, he--;
    char *host = xstrndup(h, (size_t)(he - h));
    struct addrinfo hint = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE}, *list = NULL;
    int e = getaddrinfo(host, colon + 1, &hint, &list);
    free(host);
    if (e != 0) return fail("listen on", where, gai_strerror(e));
    const char *why = "no address";
    int before = s->nfds, port = 0;
    for (const struct addrinfo *ai = list; ai && s->nfds < MAX_LISTEN; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol), one = 1;
        if (fd < 0) {
            why = strerror(errno);
            continue;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef IPV6_V6ONLY
        if (ai->ai_family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one);
#endif
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || listen(fd, 128) != 0) {
            why = strerror(errno);
            close(fd);
            continue;
        }
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        if (!port && getsockname(fd, (struct sockaddr *)&ss, &sl) == 0) {
            port = ntohs(ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port
                                                  : ((struct sockaddr_in *)&ss)->sin_port);
        }
        s->fds[s->nfds++] = fd;
        if (strcmp(colon + 1, "0") == 0) break; /* (each address would get another port) */
    }
    freeaddrinfo(list);
    if (s->nfds == before) return fail("listen on", where, why);
    sb_append(shown, where, (size_t)(colon - where));
    sb_printf(shown, ":%d", port);
    return true;
}

/* ---- the end ---- */

/* Wakes every connection that waits for its client; one that runs a
 * statement goes on to the end of it. */
static void stop_all(Server *s) {
    __atomic_store_n(&s->stopping, true, __ATOMIC_RELEASE);
    pthread_mutex_lock(&s->mu);
    for (const Conn *c = s->conns; c; c = c->next) shutdown(c->fd, SHUT_RD);
    for (int waited = 0; s->conns; waited++) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec++;
        pthread_cond_timedwait(&s->gone, &s->mu, &ts);
        /* a client that does not read its answer holds its thread up */
        if (waited < 2) continue;
        for (const Conn *c = s->conns; c; c = c->next) shutdown(c->fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&s->mu);
}

int server_run(const ServerOptions *opt) {
    Server s = {.max = opt->max_connections};
    const char *token = getenv("MINIDB_TOKEN");
    if (token && *token) s.token = token;
    if (opt->listen && !s.token) {
        fprintf(stderr, "minidb: --listen needs a token for its clients in the environment variable MINIDB_TOKEN\n");
        return 2;
    }
    char errbuf[256] = "";
    s.hub = hub_open(opt->path, errbuf, sizeof errbuf);
    if (!s.hub) {
        fprintf(stderr, "minidb: %s\n", errbuf);
        return 1;
    }
    pthread_mutex_init(&s.mu, NULL);
    pthread_cond_init(&s.gone, NULL);
    StrBuf path, tcp;
    sb_init(&path);
    sb_init(&tcp);
    if (opt->socket) sb_puts(&path, opt->socket);
    else sb_printf(&path, "%s.sock", opt->path);
    s.sock_path = path.buf;
    int pipes[2] = {-1, -1};
    bool made = false;
    bool ok = pipe(pipes) == 0;
    if (ok) {
        wake_fd = pipes[1];
        fcntl(pipes[1], F_SETFL, O_NONBLOCK);
        struct sigaction sa = {.sa_handler = on_signal};
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
        ok = made = listen_unix(&s);
        ok = ok && (!opt->listen || listen_tcp(&s, opt->listen, &tcp));
    }
    if (ok) {
        StrBuf line;
        sb_init(&line);
        sb_puts(&line, "{\"ok\": true, \"listening\": [");
        sb_json_string(&line, s.sock_path, strlen(s.sock_path));
        if (tcp.len) {
            sb_puts(&line, ", ");
            sb_json_string(&line, tcp.buf, tcp.len);
        }
        sb_puts(&line, "]}\n");
        fputs(line.buf, stdout);
        fflush(stdout);
        sb_free(&line);
        struct pollfd pf[MAX_LISTEN + 1];
        for (int i = 0; i < s.nfds; i++) pf[i] = (struct pollfd){.fd = s.fds[i], .events = POLLIN};
        pf[s.nfds] = (struct pollfd){.fd = pipes[0], .events = POLLIN};
        for (;;) {
            int n = poll(pf, (nfds_t)s.nfds + 1, -1);
            if (n < 0 && errno != EINTR) break;
            if (n > 0 && pf[s.nfds].revents) break;
            for (int i = 0; n > 0 && i < s.nfds; i++) {
                if (pf[i].revents) accept_one(&s, i);
            }
        }
    }
    for (int i = 0; i < s.nfds; i++) close(s.fds[i]);
    if (made) unlink(s.sock_path);
    stop_all(&s);
    hub_close(s.hub);
    embed_shutdown();
    if (pipes[0] >= 0) close(pipes[0]), close(pipes[1]);
    sb_free(&path);
    sb_free(&tcp);
    pthread_mutex_destroy(&s.mu);
    pthread_cond_destroy(&s.gone);
    return ok ? 0 : 1;
}
