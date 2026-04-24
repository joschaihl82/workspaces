/*
 * Compact multithreaded HTTP proxy server with simple on-disk cache
 * - Runs on localhost:8080
 * - Hand-rolled HTTP scanner/parser
 * - Thread pool with fixed-size task queue
 * - CONNECT tunneling and direct proxying support
 * - Bidirectional data forwarding via select
 * - Simple GET response cache on disk (bounded)
 *
 * This version adds debug logging for cache operations to help diagnose
 * why files may not appear in ./cache.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdint.h>
#include <time.h>

/* ===== Configuration ===== */
#define LISTEN_PORT 8080
#define MAX_QUEUE 64
#define NUM_WORKERS 8
#define MAX_BUFFER 8192
#define MAX_URL 2048
#define MAX_HEADER_LINE 4096

/* Cache configuration */
#define CACHE_DIR "./cache"
#define MAX_CACHE_OBJECT (10 * 1024 * 1024) /* 10 MB */
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* ===== Data Structures ===== */

typedef struct {
    char method[16];
    char url[MAX_URL];
    char version[16];
    char host[256];
    int port;
    int is_connect;
} http_message_t;

typedef struct {
    int client_fd;
} task_t;

typedef struct {
    task_t tasks[MAX_QUEUE];
    int head;
    int tail;
    int count;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int shutdown;
} task_queue_t;

/* ===== Global State ===== */
static task_queue_t queue;
static int listen_fd = -1;

/* ===== Utility: simple FNV-1a 64-bit hash for filenames ===== */
static void fnv1a_hash_hex(const char *s, char *out, size_t outlen) {
    uint64_t hash = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        hash ^= (uint64_t)(*p++);
        hash *= 1099511628211ULL;
    }
    /* hex encode 64-bit */
    char tmp[17];
    snprintf(tmp, sizeof(tmp), "%016llx", (unsigned long long)hash);
    if (outlen > 0) {
        strncpy(out, tmp, outlen - 1);
        out[outlen - 1] = '\0';
    }
}

/* ===== Cache helpers (with debug logging) ===== */

/* Ensure cache directory exists */
static void cache_init(void) {
    struct stat st;
    if (stat(CACHE_DIR, &st) != 0) {
        if (mkdir(CACHE_DIR, 0755) == 0) {
            fprintf(stderr, "[cache] created directory %s\n", CACHE_DIR);
        } else {
            fprintf(stderr, "[cache] failed to create directory %s: %s\n", CACHE_DIR, strerror(errno));
        }
    } else {
        if (!S_ISDIR(st.st_mode)) {
            fprintf(stderr, "[cache] path %s exists but is not a directory, attempting to replace\n", CACHE_DIR);
            unlink(CACHE_DIR);
            if (mkdir(CACHE_DIR, 0755) == 0) {
                fprintf(stderr, "[cache] created directory %s\n", CACHE_DIR);
            } else {
                fprintf(stderr, "[cache] failed to create directory %s: %s\n", CACHE_DIR, strerror(errno));
            }
        } else {
            fprintf(stderr, "[cache] using existing directory %s\n", CACHE_DIR);
        }
    }
}

/* Create a safe filename for a resource using FNV-1a(host:port:url) */
static void cache_key(const char *host, int port, const char *url, char *out, size_t outlen) {
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s:%d:%s", host ? host : "", port, url ? url : "");
    char hex[32];
    fnv1a_hash_hex(buf, hex, sizeof(hex));
    snprintf(out, outlen, "%s/%s.cache", CACHE_DIR, hex);
    /* debug */
    fprintf(stderr, "[cache] key for %s:%d %s -> %s\n", host ? host : "(null)", port, url ? url : "(null)", out);
}

/* Check if cached file exists and return fd (or -1) */
static int cache_lookup_fd(const char *host, int port, const char *url) {
    char path[512];
    cache_key(host, port, url, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (errno != ENOENT) {
            fprintf(stderr, "[cache] open '%s' failed: %s\n", path, strerror(errno));
        } else {
            fprintf(stderr, "[cache] miss for '%s'\n", path);
        }
    } else {
        fprintf(stderr, "[cache] hit for '%s'\n", path);
    }
    return fd; /* -1 if not found */
}

/* Store a buffer to cache atomically */
static int cache_store_buffer(const char *host, int port, const char *url, const char *data, size_t len) {
    char path[512];
    char tmp[512];
    cache_key(host, port, url, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    pthread_mutex_lock(&cache_lock);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "[cache] open tmp '%s' failed: %s\n", tmp, strerror(errno));
        pthread_mutex_unlock(&cache_lock);
        return -1;
    }
    ssize_t written = 0;
    while (written < (ssize_t)len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w <= 0) {
            fprintf(stderr, "[cache] write failed to '%s': %s\n", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            pthread_mutex_unlock(&cache_lock);
            return -1;
        }
        written += w;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "[cache] rename '%s' -> '%s' failed: %s\n", tmp, path, strerror(errno));
        /* attempt fallback copy if rename fails due to cross-device */
        int rfd = open(tmp, O_RDONLY);
        if (rfd >= 0) {
            int wfd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (wfd >= 0) {
                char buf[4096];
                ssize_t rr;
                while ((rr = read(rfd, buf, sizeof(buf))) > 0) {
                    ssize_t ww = write(wfd, buf, rr);
                    if (ww <= 0) break;
                }
                fsync(wfd);
                close(wfd);
            } else {
                fprintf(stderr, "[cache] fallback open '%s' failed: %s\n", path, strerror(errno));
            }
            close(rfd);
            unlink(tmp);
        }
        pthread_mutex_unlock(&cache_lock);
        return -1;
    } else {
        fprintf(stderr, "[cache] cached '%s' (%zu bytes)\n", path, len);
    }
    pthread_mutex_unlock(&cache_lock);
    return 0;
}

/* ===== HTTP Parser ===== */

/* Simple scanner: extract tokens from buffer */
static int scan_token(const char *buf, int start, int buflen,
                      char *token, int toklen) {
    int i = start;
    int j = 0;

    /* skip whitespace */
    while (i < buflen && (buf[i] == ' ' || buf[i] == '\t')) i++;

    /* collect token */
    while (i < buflen && j < toklen - 1 &&
           buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\r' && buf[i] != '\n') {
        token[j++] = buf[i++];
    }
    token[j] = '\0';

    return i;
}

/* Extract host:port from URL (handles http://host[:port]/path) */
static int parse_url(const char *url, http_message_t *msg) {
    const char *host_start = url;
    const char *host_end;
    const char *port_start;
    int port = 80;

    /* skip http:// or https:// */
    if (strncmp(url, "http://", 7) == 0) {
        host_start = url + 7;
        port = 80;
    } else if (strncmp(url, "https://", 8) == 0) {
        host_start = url + 8;
        port = 443;
    } else if (url[0] == '/') {
        /* relative path, use host from Host header (already set) */
        return 0;
    } else {
        /* authority form for CONNECT */
        host_start = url;
    }

    /* find end of host (before : or / or \0) */
    host_end = host_start;
    while (*host_end && *host_end != ':' && *host_end != '/') {
        host_end++;
    }

    int host_len = host_end - host_start;
    if (host_len > 0 && host_len < 256) {
        strncpy(msg->host, host_start, host_len);
        msg->host[host_len] = '\0';
    }

    /* extract port if present */
    if (*host_end == ':') {
        port_start = host_end + 1;
        port = atoi(port_start);
        if (port <= 0 || port > 65535) port = (strstr(url, "https") ? 443 : 80);
    }

    msg->port = port;
    return 0;
}

/* Parse first line and headers from request */
static int parse_request(const char *buf, int buflen, http_message_t *msg) {
    int line_end;
    char line[MAX_HEADER_LINE];

    memset(msg, 0, sizeof(*msg));
    msg->port = 80;

    /* Parse request line: METHOD URL VERSION */
    line_end = 0;
    while (line_end < buflen && buf[line_end] != '\n') line_end++;

    if (line_end > MAX_HEADER_LINE - 1 || line_end <= 0) return -1;
    strncpy(line, buf, line_end);
    line[line_end] = '\0';

    /* remove trailing \r if present */
    if (line_end > 0 && line[line_end - 1] == '\r') {
        line[line_end - 1] = '\0';
    }

    int pos = 0;
    pos = scan_token(line, pos, strlen(line), msg->method, sizeof(msg->method));
    pos = scan_token(line, pos, strlen(line), msg->url, sizeof(msg->url));
    pos = scan_token(line, pos, strlen(line), msg->version, sizeof(msg->version));

    if (!msg->method[0] || !msg->url[0]) return -1;

    msg->is_connect = (strcmp(msg->method, "CONNECT") == 0);

    /* Parse headers to find Host */
    pos = line_end + 1;
    while (pos < buflen) {
        line_end = pos;
        while (line_end < buflen && buf[line_end] != '\n') line_end++;

        if (line_end == pos) break; /* empty line = end of headers */

        int len = line_end - pos;
        if (len > MAX_HEADER_LINE - 1) break;
        strncpy(line, buf + pos, len);
        line[len] = '\0';

        if (line[len - 1] == '\r') line[len - 1] = '\0';

        if (strncasecmp(line, "host:", 5) == 0) {
            const char *host_val = line + 5;
            while (*host_val == ' ' || *host_val == '\t') host_val++;

            const char *host_end = host_val;
            while (*host_end && *host_end != ':' && *host_end != ' ') host_end++;

            int hlen = host_end - host_val;
            if (hlen > 0 && hlen < 256) {
                strncpy(msg->host, host_val, hlen);
                msg->host[hlen] = '\0';
            }

            if (*host_end == ':') {
                msg->port = atoi(host_end + 1);
            }
        }

        pos = line_end + 1;
    }

    /* If no Host header, parse from URL */
    if (!msg->host[0]) {
        parse_url(msg->url, msg);
    }

    return 0;
}

/* ===== Socket Helpers ===== */

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int set_block(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

/* Connect to remote host, trying all addrinfo results */
static int connect_to_host(const char *host, int port) {
    struct addrinfo hints, *res, *ai;
    char port_str[16];
    int sock = -1;
    int ret;

    if (!host || port <= 0 || port > 65535) return -1;

    snprintf(port_str, sizeof(port_str), "%d", port);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    ret = getaddrinfo(host, port_str, &hints, &res);
    if (ret != 0) {
        fprintf(stderr, "getaddrinfo(%s:%d): %s\n", host, port, gai_strerror(ret));
        return -1;
    }

    /* Try each result */
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) continue;

        if (connect(sock, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(sock);
        sock = -1;
    }

    freeaddrinfo(res);
    return sock;
}

/* ===== Proxy Logic ===== */

/* Handle CONNECT tunnel (e.g., HTTPS) */
static void handle_connect_tunnel(int client_fd, int target_fd) {
    fd_set readfds;
    int maxfd = (client_fd > target_fd) ? client_fd : target_fd;
    char buf[MAX_BUFFER];
    ssize_t n;

    set_nonblock(client_fd);
    set_nonblock(target_fd);

    /* Send 200 Connection Established */
    const char *response = "HTTP/1.1 200 Connection Established\r\n\r\n";
    send(client_fd, response, strlen(response), 0);

    while (1) {
        FD_ZERO(&readfds);
        FD_SET(client_fd, &readfds);
        FD_SET(target_fd, &readfds);

        struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
        int sel = select(maxfd + 1, &readfds, NULL, NULL, &tv);

        if (sel <= 0) break;

        if (FD_ISSET(client_fd, &readfds)) {
            n = recv(client_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(target_fd, buf, n, 0) <= 0) break;
        }

        if (FD_ISSET(target_fd, &readfds)) {
            n = recv(target_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(client_fd, buf, n, 0) <= 0) break;
        }
    }

    set_block(client_fd);
    set_block(target_fd);
}

/* Handle regular HTTP proxy (GET, POST, etc.) with caching for GET */
static void handle_http_request(int client_fd, int target_fd,
                                 http_message_t *msg, const char *reqbuf, int reqlen) {
    fd_set readfds;
    char buf[MAX_BUFFER];
    ssize_t n;
    int maxfd = (client_fd > target_fd) ? client_fd : target_fd;
    int headers_sent = 0;

    set_nonblock(client_fd);
    set_nonblock(target_fd);

    /* Send modified request line to target */
    if (msg->url[0] == '/') {
        dprintf(target_fd, "%s %s %s\r\n", msg->method, msg->url, msg->version);
    } else {
        const char *path = msg->url;
        if (strncmp(path, "http://", 7) == 0) {
            path = strchr(path + 7, '/');
            if (!path) path = "/";
        }
        dprintf(target_fd, "%s %s %s\r\n", msg->method, path, msg->version);
    }
    /* Forward remaining headers and body from the original client buffer */
    if (reqlen > 0) {
        send(target_fd, reqbuf, reqlen, 0);
    }
    headers_sent = 1;

    /* We'll attempt to capture the response into a buffer for caching */
    char *resp_buf = NULL;
    size_t resp_cap = 0;
    size_t resp_len = 0;
    int can_cache = 0;
    ssize_t content_length = -1;
    int saw_status = 0;
    char status_line[128] = {0};
    int header_parsed = 0;
    size_t header_bytes = 0;

    while (1) {
        FD_ZERO(&readfds);
        FD_SET(client_fd, &readfds);
        FD_SET(target_fd, &readfds);

        struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
        int sel = select(maxfd + 1, &readfds, NULL, NULL, &tv);

        if (sel <= 0) break;

        if (FD_ISSET(client_fd, &readfds)) {
            n = recv(client_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(target_fd, buf, n, 0) <= 0) break;
        }

        if (FD_ISSET(target_fd, &readfds)) {
            n = recv(target_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;

            /* Forward to client */
            if (send(client_fd, buf, n, 0) <= 0) break;

            /* If we haven't parsed response headers yet, try to parse them */
            if (!header_parsed) {
                /* Append to resp buffer for header parsing */
                if (resp_len + n > resp_cap) {
                    size_t newcap = resp_cap ? resp_cap * 2 : 8192;
                    while (newcap < resp_len + n) newcap *= 2;
                    if (newcap > MAX_CACHE_OBJECT) newcap = MAX_CACHE_OBJECT;
                    char *tmp = realloc(resp_buf, newcap);
                    if (!tmp) { /* can't allocate, stop caching attempt */ resp_cap = 0; free(resp_buf); resp_buf = NULL; resp_len = 0; }
                    else { resp_buf = tmp; resp_cap = newcap; }
                }
                if (resp_buf && resp_len + n <= resp_cap) {
                    memcpy(resp_buf + resp_len, buf, n);
                    resp_len += n;
                }

                /* Try to find end of headers (\r\n\r\n) */
                char *hdr_end = NULL;
                if (resp_buf) hdr_end = strstr(resp_buf, "\r\n\r\n");
                if (hdr_end) {
                    header_parsed = 1;
                    header_bytes = (hdr_end - resp_buf) + 4;
                    /* Extract status line */
                    char *line_end = strstr(resp_buf, "\r\n");
                    if (line_end) {
                        size_t slen = line_end - resp_buf;
                        if (slen < sizeof(status_line)) {
                            memcpy(status_line, resp_buf, slen);
                            status_line[slen] = '\0';
                            saw_status = 1;
                        }
                    }
                    /* Inspect headers for Content-Length and Transfer-Encoding */
                    char *h = resp_buf;
                    while (h < resp_buf + header_bytes) {
                        char *ln = strstr(h, "\r\n");
                        if (!ln) break;
                        size_t llen = ln - h;
                        if (llen == 0) break;
                        if (strncasecmp(h, "Content-Length:", 15) == 0) {
                            content_length = atoll(h + 15);
                        } else if (strncasecmp(h, "Transfer-Encoding:", 18) == 0) {
                            if (strcasestr(h + 18, "chunked")) {
                                content_length = -2; /* chunked, don't cache */
                            }
                        }
                        h = ln + 2;
                    }
                    /* Decide caching eligibility */
                    if (saw_status && strstr(status_line, "200") && content_length >= 0 && content_length <= MAX_CACHE_OBJECT) {
                        can_cache = 1;
                        /* Ensure resp_buf capacity can hold header + content_length */
                        size_t needed = header_bytes + (size_t)content_length;
                        if (needed > resp_cap) {
                            char *tmp = realloc(resp_buf, needed);
                            if (!tmp) { can_cache = 0; }
                            else { resp_buf = tmp; resp_cap = needed; }
                        }
                        if (can_cache) {
                            fprintf(stderr, "[cache] eligible: status='%s' content_length=%zd\n", status_line, content_length);
                        }
                    } else {
                        /* Not cacheable */
                        fprintf(stderr, "[cache] not cacheable: status='%s' content_length=%zd\n", status_line, content_length);
                        can_cache = 0;
                        free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                    }
                }
            } else {
                /* headers already parsed; if caching, append body bytes */
                if (can_cache && resp_buf && resp_len + n <= resp_cap) {
                    memcpy(resp_buf + resp_len, buf, n);
                    resp_len += n;
                } else if (can_cache) {
                    /* overflow or allocation failed; stop caching */
                    fprintf(stderr, "[cache] caching aborted due to overflow or alloc failure\n");
                    can_cache = 0;
                    free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                }
            }

            /* If caching and we've collected full response, store it */
            if (can_cache && content_length >= 0 && header_parsed) {
                size_t have_body = resp_len - header_bytes;
                if (have_body >= (size_t)content_length) {
                    /* store to disk */
                    if (cache_store_buffer(msg->host, msg->port, msg->url, resp_buf, resp_len) == 0) {
                        fprintf(stderr, "[cache] stored object for %s%s\n", msg->host, msg->url);
                    } else {
                        fprintf(stderr, "[cache] failed to store object for %s%s\n", msg->host, msg->url);
                    }
                    free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                    can_cache = 0; /* done */
                }
            }
        }
    }

    set_block(client_fd);
    set_block(target_fd);
}

/* Main worker function: process one client */
static void process_client(int client_fd) {
    char buf[MAX_BUFFER];
    ssize_t n;
    http_message_t msg;
    int target_fd = -1;

    /* Read initial request */
    n = recv(client_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        close(client_fd);
        return;
    }
    buf[n] = '\0';

    /* Parse HTTP request */
    if (parse_request(buf, n, &msg) < 0) {
        const char *err = "HTTP/1.1 400 Bad Request\r\n\r\n";
        send(client_fd, err, strlen(err), 0);
        close(client_fd);
        return;
    }

    /* Validate host/port */
    if (!msg.host[0] || msg.port <= 0) {
        const char *err = "HTTP/1.1 400 Bad Request\r\n\r\n";
        send(client_fd, err, strlen(err), 0);
        close(client_fd);
        return;
    }

    /* Only cache GET requests (skip CONNECT and others) */
    if (!msg.is_connect && strcmp(msg.method, "GET") == 0) {
        int cfd = cache_lookup_fd(msg.host, msg.port, msg.url);
        if (cfd >= 0) {
            /* Serve cached file directly */
            char sendbuf[4096];
            ssize_t r;
            fprintf(stderr, "[cache] serving cached response for %s%s\n", msg.host, msg.url);
            while ((r = read(cfd, sendbuf, sizeof(sendbuf))) > 0) {
                ssize_t s = send(client_fd, sendbuf, r, 0);
                if (s <= 0) break;
            }
            close(cfd);
            close(client_fd);
            return;
        }
    }

    /* Connect to target server */
    target_fd = connect_to_host(msg.host, msg.port);
    if (target_fd < 0) {
        const char *err = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
        send(client_fd, err, strlen(err), 0);
        close(client_fd);
        return;
    }

    fprintf(stderr, "[proxy] %s %s -> %s:%d\n", msg.method, msg.url, msg.host, msg.port);

    /* Handle CONNECT vs regular HTTP */
    if (msg.is_connect) {
        handle_connect_tunnel(client_fd, target_fd);
    } else {
        handle_http_request(client_fd, target_fd, &msg, buf, n);
    }

    close(client_fd);
    close(target_fd);
}

/* ===== Thread Pool ===== */

static void *worker_thread(void *arg) {
    (void)arg;

    while (1) {
        pthread_mutex_lock(&queue.lock);

        /* Wait for work */
        while (queue.count == 0 && !queue.shutdown) {
            pthread_cond_wait(&queue.cond, &queue.lock);
        }

        if (queue.shutdown && queue.count == 0) {
            pthread_mutex_unlock(&queue.lock);
            break;
        }

        /* Dequeue task */
        if (queue.count > 0) {
            task_t task = queue.tasks[queue.head];
            queue.head = (queue.head + 1) % MAX_QUEUE;
            queue.count--;
            pthread_mutex_unlock(&queue.lock);

            /* Process client */
            process_client(task.client_fd);
        } else {
            pthread_mutex_unlock(&queue.lock);
        }
    }

    return NULL;
}

static void queue_init(void) {
    memset(&queue, 0, sizeof(queue));
    pthread_mutex_init(&queue.lock, NULL);
    pthread_cond_init(&queue.cond, NULL);
}

static void queue_shutdown(void) {
    pthread_mutex_lock(&queue.lock);
    queue.shutdown = 1;
    pthread_cond_broadcast(&queue.cond);
    pthread_mutex_unlock(&queue.lock);
}

static int queue_push(int client_fd) {
    pthread_mutex_lock(&queue.lock);

    if (queue.count >= MAX_QUEUE) {
        pthread_mutex_unlock(&queue.lock);
        return -1; /* Queue full */
    }

    queue.tasks[queue.tail].client_fd = client_fd;
    queue.tail = (queue.tail + 1) % MAX_QUEUE;
    queue.count++;

    pthread_cond_signal(&queue.cond);
    pthread_mutex_unlock(&queue.lock);
    return 0;
}

/* ===== Server ===== */

static void setup_server(void) {
    struct sockaddr_in addr;
    int reuse = 1;

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        exit(1);
    }

    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        perror("setsockopt");
        exit(1);
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    /* inet_aton returns nonzero on success; use loopback if it fails */
    if (inet_aton("127.0.0.1", &addr.sin_addr) == 0) {
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    addr.sin_port = htons(LISTEN_PORT);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        exit(1);
    }

    if (listen(listen_fd, 128) < 0) {
        perror("listen");
        exit(1);
    }

    printf("HTTP proxy listening on http://127.0.0.1:%d\n", LISTEN_PORT);
}

static void signal_handler(int sig) {
    (void)sig;
    fprintf(stderr, "Shutting down...\n");
    if (listen_fd >= 0) close(listen_fd);
    queue_shutdown();
}

/* ===== Browser Launcher (Optional) ===== */

static void launch_browser(void) {
    pid_t pid = fork();
    if (pid == 0) {
        /* Child process */
        const char *proxy_arg = "--proxy-server=http://127.0.0.1:8080";
        execlp("chromium-browser", "chromium-browser", proxy_arg,
               "https://example.com", NULL);
        exit(1);
    }
}

/* ===== Main ===== */

int main(int argc, char *argv[]) {
    pthread_t workers[NUM_WORKERS];
    struct sockaddr_in client_addr;
    socklen_t client_addr_len;
    int client_fd;
    int i;

    queue_init();
    cache_init();
    setup_server();

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* Spawn worker threads */
    for (i = 0; i < NUM_WORKERS; i++) {
        pthread_create(&workers[i], NULL, worker_thread, NULL);
    }

    /* Launch Chromium with proxy (optional) */
    launch_browser();

    /* Accept client connections */
    while (1) {
        client_addr_len = sizeof(client_addr);
        client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_addr_len);

        if (client_fd < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Queue client for processing */
        if (queue_push(client_fd) < 0) {
            const char *err = "HTTP/1.1 503 Service Unavailable\r\n\r\n";
            send(client_fd, err, strlen(err), 0);
            close(client_fd);
        }
    }

    /* Wait for workers */
    for (i = 0; i < NUM_WORKERS; i++) {
        pthread_join(workers[i], NULL);
    }

    return 0;
}
