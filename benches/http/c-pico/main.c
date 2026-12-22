// Minimal epoll + SO_REUSEPORT HTTP/1.1 server and in-process parse+route driver
// built on upstream h2o/picohttpparser (unchecked tier baseline).
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "picohttpparser.h"

#define FNV_OFFSET 14695981039346656037ULL
#define FNV_PRIME  1099511628211ULL
#define MAX_HEADERS 32
#define MAX_EVENTS  512
#define RX_CAP      8192
#define TX_CAP      16384

static const char *DAYS[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

typedef struct {
    time_t sec;
    char line[40]; // "Date: Sat, 19 Dec 2026 00:00:00 GMT\r\n" (37 bytes)
    char plain_ka[160];
    size_t plain_ka_len;
    size_t plain_ka_head_len;
    char plain_cl[160];
    size_t plain_cl_len;
    size_t plain_cl_head_len;
} date_cache_t;

static void date_cache_update(date_cache_t *dc) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (ts.tv_sec == dc->sec && dc->plain_ka_len > 0) return;
    dc->sec = ts.tv_sec;
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(dc->line, sizeof(dc->line),
             "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n",
             DAYS[tm.tm_wday], tm.tm_mday, MONTHS[tm.tm_mon],
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    int h_ka = snprintf(dc->plain_ka, sizeof(dc->plain_ka),
                        "HTTP/1.1 200 OK\r\nServer: c-pico\r\nContent-Type: text/plain\r\n"
                        "Content-Length: 13\r\n%sConnection: keep-alive\r\n\r\n",
                        dc->line);
    dc->plain_ka_head_len = (size_t)h_ka;
    memcpy(dc->plain_ka + h_ka, "Hello, World!", 13);
    dc->plain_ka_len = (size_t)h_ka + 13;

    int h_cl = snprintf(dc->plain_cl, sizeof(dc->plain_cl),
                        "HTTP/1.1 200 OK\r\nServer: c-pico\r\nContent-Type: text/plain\r\n"
                        "Content-Length: 13\r\n%sConnection: close\r\n\r\n",
                        dc->line);
    dc->plain_cl_head_len = (size_t)h_cl;
    memcpy(dc->plain_cl + h_cl, "Hello, World!", 13);
    dc->plain_cl_len = (size_t)h_cl + 13;
}

static size_t json_escape_str(char *dst, size_t cap, const char *s, size_t len) {
    static const char hex[] = "0123456789abcdef";
    size_t out = 0;
    if (out + 1 >= cap) return 0;
    dst[out++] = '"';
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            if (out + 2 >= cap) return 0;
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c < 0x20) {
            if (out + 6 >= cap) return 0;
            dst[out++] = '\\';
            switch (c) {
                case '\b': dst[out++] = 'b'; break;
                case '\f': dst[out++] = 'f'; break;
                case '\n': dst[out++] = 'n'; break;
                case '\r': dst[out++] = 'r'; break;
                case '\t': dst[out++] = 't'; break;
                default:
                    dst[out++] = 'u';
                    dst[out++] = '0';
                    dst[out++] = '0';
                    dst[out++] = hex[c >> 4];
                    dst[out++] = hex[c & 0xf];
                    break;
            }
        } else {
            if (out + 1 >= cap) return 0;
            dst[out++] = (char)c;
        }
    }
    if (out + 1 >= cap) return 0;
    dst[out++] = '"';
    return out;
}

// Route codes: 0=/plaintext, 1=/json, 2=/users/{id}/posts/{pid}, -1=404, -2=405
static inline int match_route(const char *method, size_t mlen,
                              const char *path, size_t plen,
                              const char **id, size_t *id_len,
                              const char **pid, size_t *pid_len,
                              bool *head_only) {
    bool is_get = (mlen == 3 && memcmp(method, "GET", 3) == 0);
    bool is_head = (mlen == 4 && memcmp(method, "HEAD", 4) == 0);
    *head_only = is_head;

    // Strip query string if present.
    const char *q = memchr(path, '?', plen);
    if (q) plen = (size_t)(q - path);

    int route = -1;
    if (plen == 10 && memcmp(path, "/plaintext", 10) == 0) {
        route = 0;
    } else if (plen == 5 && memcmp(path, "/json", 5) == 0) {
        route = 1;
    } else if (plen > 14 && memcmp(path, "/users/", 7) == 0) {
        const char *p = path + 7;
        const char *end = path + plen;
        const char *s1 = memchr(p, '/', (size_t)(end - p));
        if (s1 && s1 > p && (size_t)(end - s1) > 7 && memcmp(s1, "/posts/", 7) == 0) {
            const char *p2 = s1 + 7;
            if (p2 < end && memchr(p2, '/', (size_t)(end - p2)) == NULL) {
                *id = p;
                *id_len = (size_t)(s1 - p);
                *pid = p2;
                *pid_len = (size_t)(end - p2);
                route = 2;
            }
        }
    }
    if (route >= 0 && !is_get && !is_head) return -2;
    return route;
}

typedef struct {
    int fd;
    size_t rx_len;
    size_t rx_prev;
    size_t tx_len;
    size_t tx_sent;
    bool close_after;
    char rx[RX_CAP];
    char tx[TX_CAP];
} conn_t;

static inline void conn_append(conn_t *c, const char *p, size_t n) {
    if (c->tx_len + n <= TX_CAP) {
        memcpy(c->tx + c->tx_len, p, n);
        c->tx_len += n;
    }
}

static bool wants_close(int minor, struct phr_header *hdrs, size_t nh) {
    bool close = (minor == 0);
    for (size_t i = 0; i < nh; i++) {
        if (hdrs[i].name_len == 10 && strncasecmp(hdrs[i].name, "connection", 10) == 0) {
            if (hdrs[i].value_len == 5 && strncasecmp(hdrs[i].value, "close", 5) == 0) {
                return true;
            }
            if (hdrs[i].value_len == 10 && strncasecmp(hdrs[i].value, "keep-alive", 10) == 0) {
                close = false;
            }
        }
    }
    return close;
}

static int make_listener(uint16_t port, bool reuseport) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (reuseport) setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    if (listen(fd, 1024) < 0) { close(fd); return -1; }
    return fd;
}

typedef struct {
    int lfd;
    int max_conns;
} worker_arg_t;

static void close_conn(int ep, conn_t **slots, conn_t *c) {
    epoll_ctl(ep, EPOLL_CTL_DEL, c->fd, NULL);
    slots[c->fd] = NULL;
    close(c->fd);
    free(c);
}

static void *worker_main(void *arg) {
    worker_arg_t *wa = (worker_arg_t *)arg;
    int lfd = wa->lfd;
    int max_fd = wa->max_conns + 1024;
    conn_t **slots = calloc((size_t)max_fd, sizeof(conn_t *));
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = lfd };
    epoll_ctl(ep, EPOLL_CTL_ADD, lfd, &ev);

    struct epoll_event events[MAX_EVENTS];
    date_cache_t dc = {0};
    struct phr_header hdrs[MAX_HEADERS];

    for (;;) {
        int n = epoll_wait(ep, events, MAX_EVENTS, 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        date_cache_update(&dc);
        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == lfd) {
                for (;;) {
                    int cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    if (cfd >= max_fd) { close(cfd); continue; }
                    int one = 1;
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    conn_t *c = calloc(1, sizeof(conn_t));
                    c->fd = cfd;
                    slots[cfd] = c;
                    struct epoll_event cev = { .events = EPOLLIN, .data.fd = cfd };
                    epoll_ctl(ep, EPOLL_CTL_ADD, cfd, &cev);
                }
                continue;
            }
            conn_t *c = (fd >= 0 && fd < max_fd) ? slots[fd] : NULL;
            if (!c) continue;
            if (events[i].events & (EPOLLERR | EPOLLHUP)) {
                close_conn(ep, slots, c);
                continue;
            }
            if (events[i].events & EPOLLIN) {
                ssize_t r = recv(fd, c->rx + c->rx_len, RX_CAP - c->rx_len, 0);
                if (r <= 0) {
                    if (r < 0 && (errno == EAGAIN || errno == EINTR)) goto flush;
                    close_conn(ep, slots, c);
                    continue;
                }
                c->rx_len += (size_t)r;
                size_t off = 0;
                while (off < c->rx_len && c->tx_len + 512 <= TX_CAP) {
                    const char *method = NULL, *path = NULL;
                    size_t mlen = 0, plen = 0, nh = MAX_HEADERS;
                    int minor = 1;
                    int pret = phr_parse_request(c->rx + off, c->rx_len - off,
                                                 &method, &mlen, &path, &plen,
                                                 &minor, hdrs, &nh, 0);
                    if (pret == -2) break;
                    if (pret == -1) {
                        const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                        conn_append(c, bad, strlen(bad));
                        c->close_after = true;
                        off = c->rx_len;
                        break;
                    }
                    bool close_req = wants_close(minor, hdrs, nh);
                    const char *id = NULL, *pid = NULL;
                    size_t id_len = 0, pid_len = 0;
                    bool head_only = false;
                    int route = match_route(method, mlen, path, plen, &id, &id_len, &pid, &pid_len, &head_only);
                    if (route == 0) {
                        if (close_req) {
                            conn_append(c, dc.plain_cl, head_only ? dc.plain_cl_head_len : dc.plain_cl_len);
                        } else {
                            conn_append(c, dc.plain_ka, head_only ? dc.plain_ka_head_len : dc.plain_ka_len);
                        }
                    } else if (route == 1) {
                        char body[128];
                        size_t bl = 0;
                        memcpy(body + bl, "{\"message\":", 11); bl += 11;
                        bl += json_escape_str(body + bl, sizeof(body) - bl, "Hello, World!", 13);
                        body[bl++] = '}';
                        char hbuf[256];
                        int hl = snprintf(hbuf, sizeof(hbuf),
                                          "HTTP/1.1 200 OK\r\n%sServer: c-pico\r\nContent-Type: application/json\r\n%sContent-Length: %zu\r\n\r\n",
                                          dc.line, close_req ? "Connection: close\r\n" : "", bl);
                        conn_append(c, hbuf, (size_t)hl);
                        if (!head_only) conn_append(c, body, bl);
                    } else if (route == 2) {
                        char body[512];
                        size_t bl = 0;
                        memcpy(body + bl, "{\"user\":", 8); bl += 8;
                        size_t e1 = json_escape_str(body + bl, sizeof(body) - bl - 16, id, id_len);
                        bl += e1;
                        memcpy(body + bl, ",\"post\":", 8); bl += 8;
                        size_t e2 = json_escape_str(body + bl, sizeof(body) - bl - 2, pid, pid_len);
                        bl += e2;
                        body[bl++] = '}';
                        char hbuf[256];
                        int hl = snprintf(hbuf, sizeof(hbuf),
                                          "HTTP/1.1 200 OK\r\n%sServer: c-pico\r\nContent-Type: application/json\r\n%sContent-Length: %zu\r\n\r\n",
                                          dc.line, close_req ? "Connection: close\r\n" : "", bl);
                        conn_append(c, hbuf, (size_t)hl);
                        if (!head_only) conn_append(c, body, bl);
                    } else if (route == -2) {
                        char hbuf[256];
                        int hl = snprintf(hbuf, sizeof(hbuf),
                                          "HTTP/1.1 405 Method Not Allowed\r\n%sServer: c-pico\r\nAllow: GET, HEAD\r\n%sContent-Length: 0\r\n\r\n",
                                          dc.line, close_req ? "Connection: close\r\n" : "");
                        conn_append(c, hbuf, (size_t)hl);
                    } else {
                        char hbuf[256];
                        int hl = snprintf(hbuf, sizeof(hbuf),
                                          "HTTP/1.1 404 Not Found\r\n%sServer: c-pico\r\n%sContent-Length: 0\r\n\r\n",
                                          dc.line, close_req ? "Connection: close\r\n" : "");
                        conn_append(c, hbuf, (size_t)hl);
                    }
                    off += (size_t)pret;
                    if (close_req) { c->close_after = true; break; }
                }
                if (off > 0) {
                    if (off < c->rx_len) memmove(c->rx, c->rx + off, c->rx_len - off);
                    c->rx_len -= off;
                }
            }
flush:
            if (c->tx_sent < c->tx_len) {
                ssize_t w = send(fd, c->tx + c->tx_sent, c->tx_len - c->tx_sent, MSG_NOSIGNAL);
                if (w > 0) {
                    c->tx_sent += (size_t)w;
                    if (c->tx_sent == c->tx_len) {
                        c->tx_sent = c->tx_len = 0;
                        if (c->close_after) {
                            close_conn(ep, slots, c);
                            continue;
                        }
                        if (events[i].events & EPOLLOUT) {
                            struct epoll_event cev = { .events = EPOLLIN, .data.fd = fd };
                            epoll_ctl(ep, EPOLL_CTL_MOD, fd, &cev);
                        }
                    } else {
                        struct epoll_event cev = { .events = EPOLLIN | EPOLLOUT, .data.fd = fd };
                        epoll_ctl(ep, EPOLL_CTL_MOD, fd, &cev);
                    }
                } else if (w < 0 && errno != EAGAIN && errno != EINTR) {
                    close_conn(ep, slots, c);
                }
            }
        }
    }
    return NULL;
}

static int cmd_serve(int argc, char **argv) {
    uint16_t port = (argc >= 3) ? (uint16_t)atoi(argv[2]) : 18080;
    int shards = (argc >= 4) ? atoi(argv[3]) : 1;
    int max_conns = (argc >= 5) ? atoi(argv[4]) : 10000;
    if (shards < 1) shards = 1;
    signal(SIGPIPE, SIG_IGN);

    worker_arg_t *args = calloc((size_t)shards, sizeof(worker_arg_t));
    pthread_t *threads = calloc((size_t)shards, sizeof(pthread_t));
    for (int i = 0; i < shards; i++) {
        args[i].lfd = make_listener(port, shards > 1);
        if (args[i].lfd < 0) { perror("listen"); return 1; }
        args[i].max_conns = max_conns;
    }
    for (int i = 1; i < shards; i++) {
        if (pthread_create(&threads[i], NULL, worker_main, &args[i]) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    worker_main(&args[0]);
    for (int i = 1; i < shards; i++) pthread_join(threads[i], NULL);
    return 0;
}

static inline uint64_t fnv_bytes(uint64_t h, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)p[i]) * FNV_PRIME;
    return h;
}

static int cmd_parse(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: httpbench-cpico parse <corpus.bin> <iters>\n");
        return 2;
    }
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc((size_t)sz);
    if (!data || fread(data, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return 1; }
    fclose(f);
    size_t n = (size_t)sz;
    int iters = atoi(argv[3]);

    uint64_t ok_count = 0, r0 = 0, r1 = 0, r2 = 0, nf = 0, wm = 0, hdrs = 0;
    uint64_t hash = FNV_OFFSET;
    struct phr_header ph[MAX_HEADERS];

    for (int it = 0; it < iters; it++) {
        size_t pos = 0;
        while (pos + 4 <= n) {
            uint32_t rlen;
            memcpy(&rlen, data + pos, 4);
            pos += 4;
            if (pos + rlen > n) break;
            const char *buf = (const char *)(data + pos);
            pos += rlen;
            const char *method = NULL, *path = NULL;
            size_t mlen = 0, plen = 0, nh = MAX_HEADERS;
            int minor = 1;
            int pret = phr_parse_request(buf, rlen, &method, &mlen, &path, &plen, &minor, ph, &nh, 0);
            if (pret <= 0) continue;
            ok_count++;
            hdrs += nh;
            const char *id = NULL, *pid = NULL;
            size_t id_len = 0, pid_len = 0;
            bool head_only = false;
            int route = match_route(method, mlen, path, plen, &id, &id_len, &pid, &pid_len, &head_only);
            if (route == 0) r0++;
            else if (route == 1) r1++;
            else if (route == 2) {
                r2++;
                hash = fnv_bytes(hash, id, id_len);
                hash = (hash ^ (uint8_t)'/') * FNV_PRIME;
                hash = fnv_bytes(hash, pid, pid_len);
                hash = (hash ^ (uint8_t)'\n') * FNV_PRIME;
            } else if (route == -2) wm++;
            else nf++;
        }
    }
    free(data);
    printf("ok=%llu r0=%llu r1=%llu r2=%llu nf=%llu wm=%llu hdrs=%llu hash=%016llx\n",
           (unsigned long long)ok_count, (unsigned long long)r0,
           (unsigned long long)r1, (unsigned long long)r2,
           (unsigned long long)nf, (unsigned long long)wm,
           (unsigned long long)hdrs, (unsigned long long)hash);
    return 0;
}

int main(int argc, char **argv) {
    const char *sub = (argc >= 2) ? argv[1] : "serve";
    if (strcmp(sub, "serve") == 0) return cmd_serve(argc, argv);
    if (strcmp(sub, "parse") == 0) return cmd_parse(argc, argv);
    fprintf(stderr, "usage: httpbench-cpico <serve [port] [shards] [max_conns] | parse <corpus> <iters>>\n");
    return 2;
}