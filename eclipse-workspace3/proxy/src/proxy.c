#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netdb.h>
#include <signal.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <arpa/inet.h>
#include <netinet/in.h>

/* --- Architectural Limits --- */
#define THREAD_POOL_SIZE 16
#define QUEUE_SIZE 1024
#define RECV_BUF_MAX 65536
#define MAX_TOKEN_LEN 4096

/* --- Lexer Definitions --- */
typedef enum {
    TOK_ERROR, TOK_METHOD, TOK_URL, TOK_VERSION,
    TOK_HEADER_NAME, TOK_HEADER_VALUE, TOK_CRLF, TOK_END
} token_type_t;

typedef struct {
    token_type_t type;
    char text[MAX_TOKEN_LEN];
} token_t;

typedef struct {
    const char *source;
    size_t length;
    size_t cursor;
    int state; // State machine tracker
} scanner_t;

/* --- Parser & Data Structures --- */
typedef struct {
    char name[256];
    char value[MAX_TOKEN_LEN];
} header_field_t;

typedef struct {
    char method[16];
    char host[256];
    char port[8];
    char path[MAX_TOKEN_LEN];
    header_field_t headers[64];
    int header_count;
    bool is_connect;
} http_message_t;

/* --- Thread Pool Context --- */
typedef struct {
    int sockets[QUEUE_SIZE];
    int head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t cond_work;
} task_queue_t;

static struct {
    task_queue_t queue;
    bool running;
    int port;
} g_proxy;

/* --- [1] The Custom Scanner (Lexer) --- */

void scanner_init(scanner_t *s, const char *src, size_t len) {
    s->source = src;
    s->length = len;
    s->cursor = 0;
    s->state = 0;
}

token_t scanner_next(scanner_t *s) {
    token_t tok;
    tok.type = TOK_END;
    tok.text[0] = '\0';
    size_t i = 0;

    while (s->cursor < s->length && (s->source[s->cursor] == ' ' || s->source[s->cursor] == '\t')) s->cursor++;

    if (s->cursor >= s->length) return tok;

    char c = s->source[s->cursor];

    if (c == '\r' || c == '\n') {
        if (c == '\r' && s->cursor + 1 < s->length && s->source[s->cursor+1] == '\n') s->cursor += 2;
        else s->cursor++;
        tok.type = TOK_CRLF;
        strncpy(tok.text, "\r\n", sizeof(tok.text)-1);
        tok.text[sizeof(tok.text)-1] = '\0';
        return tok;
    }

    while (s->cursor < s->length && i < sizeof(tok.text)-1) {
        char cur = s->source[s->cursor];
        if (cur == ':' || cur == '\r' || cur == '\n' || isspace((unsigned char)cur)) break;
        tok.text[i++] = cur;
        s->cursor++;
    }
    tok.text[i] = '\0';

    if (s->state == 1 && s->cursor < s->length && s->source[s->cursor] == ':') {
        tok.type = TOK_HEADER_NAME;
        s->cursor++;
        if (s->cursor < s->length && s->source[s->cursor] == ' ') s->cursor++;
        return tok;
    }

    if (s->state == 1) {
        size_t j = strlen(tok.text);
        while (s->cursor < s->length && j < sizeof(tok.text)-1) {
            char cur = s->source[s->cursor];
            if (cur == '\r' || cur == '\n') break;
            tok.text[j++] = cur;
            s->cursor++;
        }
        while (j > 0 && (tok.text[j-1] == ' ' || tok.text[j-1] == '\t')) j--;
        tok.text[j] = '\0';
        tok.type = TOK_HEADER_VALUE;
        if (s->cursor < s->length && s->source[s->cursor] == '\r' && s->cursor + 1 < s->length && s->source[s->cursor+1] == '\n') s->cursor += 2;
        else if (s->cursor < s->length && (s->source[s->cursor] == '\r' || s->source[s->cursor] == '\n')) s->cursor++;
        return tok;
    }

    if (s->state == 0) {
        if (strstr(tok.text, "HTTP/")) tok.type = TOK_VERSION;
        else if (strstr(tok.text, "://") || tok.text[0] == '/' || strchr(tok.text, '.')) tok.type = TOK_URL;
        else tok.type = TOK_METHOD;
        while (s->cursor < s->length && isspace((unsigned char)s->source[s->cursor])) s->cursor++;
        return tok;
    }

    return tok;
}

/* --- [2] The Custom Parser --- */

int parse_http(const char *raw, size_t len, http_message_t *msg) {
    scanner_t s;
    scanner_init(&s, raw, len);
    memset(msg, 0, sizeof(http_message_t));
    msg->port[0] = '\0';
    msg->host[0] = '\0';
    msg->path[0] = '\0';
    msg->header_count = 0;
    msg->is_connect = false;

    s.state = 0;
    token_t t = scanner_next(&s);
    if (t.type != TOK_METHOD) return -1;
    strncpy(msg->method, t.text, sizeof(msg->method)-1);
    msg->method[sizeof(msg->method)-1] = '\0';

    t = scanner_next(&s);
    if (t.type != TOK_URL) return -1;
    char tmp[MAX_TOKEN_LEN];
    strncpy(tmp, t.text, sizeof(tmp)-1);
    tmp[sizeof(tmp)-1] = '\0';
    strncpy(msg->path, tmp, sizeof(msg->path)-1);
    msg->path[sizeof(msg->path)-1] = '\0';

    t = scanner_next(&s); // version token
    // consume rest of request line until CRLF
    while (true) {
        token_t cr = scanner_next(&s);
        if (cr.type == TOK_CRLF || cr.type == TOK_END) break;
    }

    s.state = 1;
    while (true) {
        t = scanner_next(&s);
        if (t.type == TOK_CRLF || t.type == TOK_END) break;
        if (t.type == TOK_HEADER_NAME) {
            if (msg->header_count < (int)(sizeof(msg->headers)/sizeof(msg->headers[0]))) {
                strncpy(msg->headers[msg->header_count].name, t.text, sizeof(msg->headers[msg->header_count].name)-1);
                msg->headers[msg->header_count].name[sizeof(msg->headers[msg->header_count].name)-1] = '\0';
                token_t v = scanner_next(&s);
                if (v.type == TOK_HEADER_VALUE) {
                    strncpy(msg->headers[msg->header_count].value, v.text, sizeof(msg->headers[msg->header_count].value)-1);
                    msg->headers[msg->header_count].value[sizeof(msg->headers[msg->header_count].value)-1] = '\0';
                } else {
                    msg->headers[msg->header_count].value[0] = '\0';
                }
                msg->header_count++;
            } else {
                (void)scanner_next(&s);
            }
        }
    }

    if (strcasecmp(msg->method, "CONNECT") == 0) {
        msg->is_connect = true;
        char hostbuf[MAX_TOKEN_LEN];
        strncpy(hostbuf, tmp, sizeof(hostbuf)-1);
        hostbuf[sizeof(hostbuf)-1] = '\0';
        char *colon = strchr(hostbuf, ':');
        if (colon) {
            *colon = '\0';
            strncpy(msg->host, hostbuf, sizeof(msg->host)-1);
            msg->host[sizeof(msg->host)-1] = '\0';
            strncpy(msg->port, colon + 1, sizeof(msg->port)-1);
            msg->port[sizeof(msg->port)-1] = '\0';
        } else {
            strncpy(msg->host, hostbuf, sizeof(msg->host)-1);
            msg->host[sizeof(msg->host)-1] = '\0';
            strncpy(msg->port, "443", sizeof(msg->port)-1);
            msg->port[sizeof(msg->port)-1] = '\0';
        }
    } else {
        char urlbuf[MAX_TOKEN_LEN];
        strncpy(urlbuf, tmp, sizeof(urlbuf)-1);
        urlbuf[sizeof(urlbuf)-1] = '\0';

        char *h = strstr(urlbuf, "://");
        h = h ? h + 3 : urlbuf;
        char *slash = strchr(h, '/');
        if (slash) {
            strncpy(msg->path, slash, sizeof(msg->path)-1);
            msg->path[sizeof(msg->path)-1] = '\0';
            *slash = '\0';
        } else {
            strncpy(msg->path, "/", sizeof(msg->path)-1);
            msg->path[sizeof(msg->path)-1] = '\0';
        }

        char hostbuf[MAX_TOKEN_LEN];
        strncpy(hostbuf, h, sizeof(hostbuf)-1);
        hostbuf[sizeof(hostbuf)-1] = '\0';
        char *c = strchr(hostbuf, ':');
        if (c) {
            *c = '\0';
            strncpy(msg->host, hostbuf, sizeof(msg->host)-1);
            msg->host[sizeof(msg->host)-1] = '\0';
            strncpy(msg->port, c + 1, sizeof(msg->port)-1);
            msg->port[sizeof(msg->port)-1] = '\0';
        } else {
            strncpy(msg->host, hostbuf, sizeof(msg->host)-1);
            msg->host[sizeof(msg->host)-1] = '\0';
            strncpy(msg->port, "80", sizeof(msg->port)-1);
            msg->port[sizeof(msg->port)-1] = '\0';
        }
    }

    if (msg->host[0] == '\0') {
        for (int i = 0; i < msg->header_count; ++i) {
            if (strcasecmp(msg->headers[i].name, "Host") == 0) {
                char hosthdr[MAX_TOKEN_LEN];
                strncpy(hosthdr, msg->headers[i].value, sizeof(hosthdr)-1);
                hosthdr[sizeof(hosthdr)-1] = '\0';
                char *c = strchr(hosthdr, ':');
                if (c) {
                    *c = '\0';
                    strncpy(msg->host, hosthdr, sizeof(msg->host)-1);
                    strncpy(msg->port, c + 1, sizeof(msg->port)-1);
                } else {
                    strncpy(msg->host, hosthdr, sizeof(msg->host)-1);
                }
                break;
            }
        }
    }

    return 0;
}

/* --- [3] The Network Reactor --- */

void bridge(int a, int b) {
    fd_set fds;
    char buf[RECV_BUF_MAX];
    while (g_proxy.running) {
        FD_ZERO(&fds);
        FD_SET(a, &fds); FD_SET(b, &fds);
        int maxfd = (a > b ? a : b) + 1;
        int sel = select(maxfd, &fds, NULL, NULL, NULL);
        if (sel <= 0) break;
        int in = FD_ISSET(a, &fds) ? a : b;
        int out = (in == a) ? b : a;
        ssize_t n = recv(in, buf, sizeof(buf), 0);
        if (n <= 0) break;
        ssize_t sent = 0;
        while (sent < n) {
            ssize_t s = send(out, buf + sent, n - sent, 0);
            if (s <= 0) { n = -1; break; }
            sent += s;
        }
        if (n <= 0) break;
    }
}

void *worker(void *arg) {
    (void)arg;
    while (g_proxy.running) {
        int c_fd = -1;
        pthread_mutex_lock(&g_proxy.queue.lock);
        while (g_proxy.queue.count == 0 && g_proxy.running) {
            pthread_cond_wait(&g_proxy.queue.cond_work, &g_proxy.queue.lock);
        }
        if (!g_proxy.running) {
            pthread_mutex_unlock(&g_proxy.queue.lock);
            break;
        }
        c_fd = g_proxy.queue.sockets[g_proxy.queue.head];
        g_proxy.queue.head = (g_proxy.queue.head + 1) % QUEUE_SIZE;
        g_proxy.queue.count--;
        pthread_mutex_unlock(&g_proxy.queue.lock);

        if (c_fd < 0) continue;

        char *buf = malloc(8192);
        if (!buf) { close(c_fd); continue; }

        ssize_t n = recv(c_fd, buf, 8191, 0);
        if (n <= 0) {
            free(buf); close(c_fd); continue;
        }
        buf[n] = '\0';

        http_message_t msg;
        if (parse_http(buf, (size_t)n, &msg) == 0) {
            struct addrinfo hints;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_protocol = IPPROTO_TCP;

            struct addrinfo *res = NULL;
            int gai = getaddrinfo(msg.host, msg.port, &hints, &res);
            if (gai == 0 && res != NULL) {
                struct addrinfo *rp;
                int r_fd = -1;
                for (rp = res; rp != NULL; rp = rp->ai_next) {
                    r_fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
                    if (r_fd < 0) continue;
                    if (connect(r_fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
                    close(r_fd);
                    r_fd = -1;
                }
                if (r_fd >= 0) {
                    if (msg.is_connect) {
                        const char *ok = "HTTP/1.1 200 Connection established\r\n\r\n";
                        send(c_fd, ok, strlen(ok), 0);
                    } else {
                        dprintf(r_fd, "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                                msg.method, msg.path, msg.host);
                    }
                    bridge(c_fd, r_fd);
                    close(r_fd);
                }
                freeaddrinfo(res);
            }
        }

        free(buf);
        close(c_fd);
    }
    return NULL;
}

/* --- [4] System Entry --- */

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    g_proxy.running = true;
    g_proxy.port = (argc > 1 && argv[1][0] != '-') ? atoi(argv[1]) : 8080;

    bool spawn_browser = true;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-browser") == 0) spawn_browser = false;
    }

    g_proxy.queue.head = g_proxy.queue.tail = g_proxy.queue.count = 0;
    pthread_mutex_init(&g_proxy.queue.lock, NULL);
    pthread_cond_init(&g_proxy.queue.cond_work, NULL);

    pthread_t pool[THREAD_POOL_SIZE];
    for (int i = 0; i < THREAD_POOL_SIZE; i++) {
        if (pthread_create(&pool[i], NULL, worker, NULL) != 0) {
            fprintf(stderr, "Failed to create worker %d\n", i);
        }
    }

    int l_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (l_fd < 0) { perror("socket"); return 1; }
    int opt = 1;
    setsockopt(l_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_proxy.port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(l_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); close(l_fd); return 1; }
    if (listen(l_fd, SOMAXCONN) < 0) { perror("listen"); close(l_fd); return 1; }

    printf("Hand-written Scanner/Parser Proxy Active on port %d\n", g_proxy.port);

    if (spawn_browser) {
        pid_t pid = fork();
        if (pid == 0) {
            char p_arg[64];
            snprintf(p_arg, sizeof(p_arg), "--proxy-server=127.0.0.1:%d", g_proxy.port);
            execlp("chromium", "chromium", p_arg, "--incognito", NULL);
            execlp("chromium-browser", "chromium-browser", p_arg, "--incognito", NULL);
            _exit(0);
        } else if (pid < 0) {
            perror("fork");
        } else {
            // parent continues
        }
    }

    while (g_proxy.running) {
        int c_fd = accept(l_fd, NULL, NULL);
        if (c_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        pthread_mutex_lock(&g_proxy.queue.lock);
        if (g_proxy.queue.count >= QUEUE_SIZE) {
            pthread_mutex_unlock(&g_proxy.queue.lock);
            const char *busy = "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            send(c_fd, busy, strlen(busy), 0);
            close(c_fd);
            continue;
        }
        g_proxy.queue.sockets[g_proxy.queue.tail] = c_fd;
        g_proxy.queue.tail = (g_proxy.queue.tail + 1) % QUEUE_SIZE;
        g_proxy.queue.count++;
        pthread_cond_signal(&g_proxy.queue.cond_work);
        pthread_mutex_unlock(&g_proxy.queue.lock);
    }

    g_proxy.running = false;
    pthread_cond_broadcast(&g_proxy.queue.cond_work);
    for (int i = 0; i < THREAD_POOL_SIZE; ++i) pthread_join(pool[i], NULL);
    close(l_fd);
    pthread_mutex_destroy(&g_proxy.queue.lock);
    pthread_cond_destroy(&g_proxy.queue.cond_work);

    return 0;
}
