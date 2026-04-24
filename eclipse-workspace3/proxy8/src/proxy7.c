/*
 * https_to_http_proxy.c
 *
 * Minimal HTTP proxy that fetches origin resources over HTTPS and serves them over HTTP.
 * - Listens on 0.0.0.0:8080
 * - For each incoming HTTP request, connects to origin via TLS, forwards request, streams response
 * - Caches GET responses that are status 200, have Content-Length, are not chunked, and <= MAX_CACHE_OBJECT
 *
 * Build:
 *   gcc -O2 -Wall -pthread -lssl -lcrypto -o https_to_http_proxy https_to_http_proxy.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <ctype.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <time.h>

#include <openssl/ssl.h>
#include <openssl/err.h>

#define LISTEN_PORT 8080
#define BACKLOG 128
#define MAX_BUF 8192
#define MAX_HEADER_LINE 8192
#define CACHE_DIR "./cache"
#define MAX_CACHE_OBJECT (10 * 1024 * 1024) /* 10 MB */

static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* Simple FNV-1a 64-bit hex */
static void fnv1a_hash_hex(const char *s, char *out, size_t outlen) {
    uint64_t hash = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        hash ^= (uint64_t)(*p++);
        hash *= 1099511628211ULL;
    }
    snprintf(out, outlen, "%016llx", (unsigned long long)hash);
}

/* Ensure cache directory exists */
static void ensure_cache_dir(void) {
    struct stat st;
    if (stat(CACHE_DIR, &st) != 0) {
        if (mkdir(CACHE_DIR, 0755) != 0) {
            fprintf(stderr, "warning: could not create cache dir %s: %s\n", CACHE_DIR, strerror(errno));
        }
    } else if (!S_ISDIR(st.st_mode)) {
        unlink(CACHE_DIR);
        mkdir(CACHE_DIR, 0755);
    }
}

/* Build cache path from host:port:url */
static void cache_path(const char *host, int port, const char *url, char *out, size_t outlen) {
    char key[4096];
    snprintf(key, sizeof(key), "%s:%d:%s", host ? host : "", port, url ? url : "");
    char hex[32];
    fnv1a_hash_hex(key, hex, sizeof(hex));
    snprintf(out, outlen, "%s/%s.cache", CACHE_DIR, hex);
}

/* Try to open cached file; return fd or -1 */
static int cache_open_if_exists(const char *host, int port, const char *url) {
    char path[512];
    cache_path(host, port, url, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    return fd;
}

/* Atomically write buffer to cache */
static int cache_store(const char *host, int port, const char *url, const char *data, size_t len) {
    char path[512], tmp[512];
    cache_path(host, port, url, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    pthread_mutex_lock(&cache_lock);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        pthread_mutex_unlock(&cache_lock);
        return -1;
    }
    ssize_t written = 0;
    while ((size_t)written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w <= 0) { close(fd); unlink(tmp); pthread_mutex_unlock(&cache_lock); return -1; }
        written += w;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        pthread_mutex_unlock(&cache_lock);
        return -1;
    }
    pthread_mutex_unlock(&cache_lock);
    return 0;
}

/* Trim leading/trailing whitespace */
static void trim(char *s) {
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len-1])) s[--len] = '\0';
}

/* HTTP request representation */
typedef struct {
    char method[16];
    char url[2048];
    char version[32];
    char host[256];
    int port;
    int is_connect;
} http_req_t;

/* Parse HTTP request headers (expects headers present in buf, returns header bytes consumed or -1) */
static int parse_http_request(const char *buf, int buflen, http_req_t *req) {
    memset(req, 0, sizeof(*req));
    req->port = 443; /* default to HTTPS origin */

    /* find end of request line */
    const char *p = buf;
    const char *line_end = memchr(p, '\n', buflen);
    if (!line_end) return -1;
    int line_len = (int)(line_end - p);
    if (line_len <= 0 || line_len >= MAX_HEADER_LINE) return -1;

    char line[MAX_HEADER_LINE];
    memcpy(line, p, line_len);
    line[line_len] = '\0';
    if (line_len > 0 && line[line_len-1] == '\r') line[line_len-1] = '\0';

    /* tokenize request line */
    int pos = 0, i = 0;
    while (line[pos] && !isspace((unsigned char)line[pos]) && i+1 < (int)sizeof(req->method)) req->method[i++] = line[pos++];
    req->method[i] = '\0';
    while (line[pos] && isspace((unsigned char)line[pos])) pos++;
    i = 0;
    while (line[pos] && !isspace((unsigned char)line[pos]) && i+1 < (int)sizeof(req->url)) req->url[i++] = line[pos++];
    req->url[i] = '\0';
    while (line[pos] && isspace((unsigned char)line[pos])) pos++;
    i = 0;
    while (line[pos] && !isspace((unsigned char)line[pos]) && i+1 < (int)sizeof(req->version)) req->version[i++] = line[pos++];
    req->version[i] = '\0';

    req->is_connect = (strcmp(req->method, "CONNECT") == 0);

    /* find end of headers (\r\n\r\n) */
    const char *end_hdrs = NULL;
    for (int j = 0; j + 3 < buflen; ++j) {
        if (buf[j] == '\r' && buf[j+1] == '\n' && buf[j+2] == '\r' && buf[j+3] == '\n') {
            end_hdrs = buf + j + 4;
            break;
        }
    }
    if (!end_hdrs) return -1;

    /* parse headers to find Host */
    const char *linep = line_end + 1;
    while (linep < end_hdrs) {
        const char *le = memchr(linep, '\n', end_hdrs - linep);
        if (!le) break;
        int llen = (int)(le - linep);
        if (llen <= 0) { linep = le + 1; continue; }
        char hline[MAX_HEADER_LINE];
        int copylen = llen < (int)sizeof(hline)-1 ? llen : (int)sizeof(hline)-1;
        memcpy(hline, linep, copylen);
        hline[copylen] = '\0';
        if (copylen > 0 && hline[copylen-1] == '\r') hline[copylen-1] = '\0';
        if (strncasecmp(hline, "Host:", 5) == 0) {
            char *hv = hline + 5;
            trim(hv);
            char *colon = strchr(hv, ':');
            if (colon) {
                *colon = '\0';
                strncpy(req->host, hv, sizeof(req->host)-1);
                req->port = atoi(colon+1);
                if (req->port <= 0) req->port = 443;
            } else {
                strncpy(req->host, hv, sizeof(req->host)-1);
                req->port = 443;
            }
        }
        linep = le + 1;
    }

    /* If no Host header and URL is absolute (http(s)://), parse host from URL */
    if (!req->host[0]) {
        if (strncmp(req->url, "http://", 7) == 0 || strncmp(req->url, "https://", 8) == 0) {
            const char *hstart = strstr(req->url, "://");
            if (hstart) hstart += 3;
            else hstart = req->url;
            const char *hend = hstart;
            while (*hend && *hend != '/' && *hend != ':' ) hend++;
            int hlen = hend - hstart;
            if (hlen > 0 && hlen < (int)sizeof(req->host)) {
                memcpy(req->host, hstart, hlen);
                req->host[hlen] = '\0';
            }
            if (*hend == ':') {
                req->port = atoi(hend + 1);
                if (req->port <= 0) req->port = 443;
            } else {
                req->port = (strncmp(req->url, "https://", 8) == 0) ? 443 : 80;
            }
        }
    }

    return (int)(end_hdrs - buf);
}

/* Connect to origin host:port (TCP), return socket fd or -1 */
static int connect_origin_tcp(const char *host, int port) {
    struct addrinfo hints, *res, *rp;
    char portstr[16];
    int sfd = -1;
    snprintf(portstr, sizeof(portstr), "%d", port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        sfd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sfd < 0) continue;
        if (connect(sfd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(sfd);
        sfd = -1;
    }
    freeaddrinfo(res);
    return sfd;
}

/* Global SSL_CTX for client connections to origin */
static SSL_CTX *global_client_ctx = NULL;

/* Initialize OpenSSL client context */
static int init_openssl(void) {
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
    global_client_ctx = SSL_CTX_new(TLS_client_method());
    if (!global_client_ctx) return -1;
    SSL_CTX_set_min_proto_version(global_client_ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(global_client_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_COMPRESSION);
    return 0;
}

/* Handle one client connection (runs in a thread) */
static void *client_worker(void *arg) {
    int client_fd = (int)(intptr_t)arg;
    char buf[MAX_BUF];
    ssize_t n = recv(client_fd, buf, sizeof(buf)-1, 0);
    if (n <= 0) { close(client_fd); return NULL; }
    buf[n] = '\0';

    http_req_t req;
    int hdr_bytes = parse_http_request(buf, n, &req);
    if (hdr_bytes < 0) {
        const char *bad = "HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n";
        send(client_fd, bad, strlen(bad), 0);
        close(client_fd);
        return NULL;
    }

    if (req.is_connect) {
        const char *resp = "HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\n";
        send(client_fd, resp, strlen(resp), 0);
        close(client_fd);
        return NULL;
    }

    /* Only cache GET */
    int try_cache = (strcasecmp(req.method, "GET") == 0);

    if (try_cache) {
        int cfd = cache_open_if_exists(req.host, req.port, req.url);
        if (cfd >= 0) {
            /* Serve cached file */
            char tmpbuf[4096];
            ssize_t r;
            while ((r = read(cfd, tmpbuf, sizeof(tmpbuf))) > 0) {
                if (send(client_fd, tmpbuf, r, 0) <= 0) break;
            }
            close(cfd);
            close(client_fd);
            return NULL;
        }
    }

    /* Connect to origin via TCP then TLS */
    int origin_tcp = connect_origin_tcp(req.host, req.port);
    if (origin_tcp < 0) {
        const char *bad = "HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\n";
        send(client_fd, bad, strlen(bad), 0);
        close(client_fd);
        return NULL;
    }

    SSL *ssl = SSL_new(global_client_ctx);
    if (!ssl) { close(origin_tcp); close(client_fd); return NULL; }
    SSL_set_fd(ssl, origin_tcp);
    if (SSL_connect(ssl) <= 0) {
        SSL_free(ssl);
        close(origin_tcp);
        const char *bad = "HTTP/1.1 502 Bad Gateway\r\nConnection: close\r\n\r\n";
        send(client_fd, bad, strlen(bad), 0);
        close(client_fd);
        return NULL;
    }

    /* Build request to origin: convert absolute URL to path if needed */
    char request_line[4096];
    const char *path = req.url;
    if (strncmp(req.url, "http://", 7) == 0 || strncmp(req.url, "https://", 8) == 0) {
        const char *p = strstr(req.url, "://");
        if (p) {
            p += 3;
            while (*p && *p != '/') p++;
            if (*p) path = p;
            else path = "/";
        }
    }
    snprintf(request_line, sizeof(request_line), "%s %s %s\r\n", req.method, path, req.version);

    /* Send request line */
    if (SSL_write(ssl, request_line, strlen(request_line)) <= 0) {
        SSL_shutdown(ssl); SSL_free(ssl); close(origin_tcp); close(client_fd); return NULL;
    }

    /* Send remaining headers/body from original buffer (skip original request line) */
    const char *first_crlf = strstr(buf, "\r\n");
    if (first_crlf) {
        const char *rest = first_crlf + 2;
        int rest_len = n - (int)(rest - buf);
        if (rest_len > 0) {
            if (SSL_write(ssl, rest, rest_len) <= 0) {
                SSL_shutdown(ssl); SSL_free(ssl); close(origin_tcp); close(client_fd); return NULL;
            }
        }
    }

    /* Now read response from origin (SSL) and forward to client (plain), buffering for cache */
    char *resp_buf = NULL;
    size_t resp_cap = 0, resp_len = 0;
    int header_parsed = 0;
    size_t header_bytes = 0;
    ssize_t content_length = -1;
    int saw_status200 = 0;
    int chunked = 0;
    int can_cache = 0;

    while (1) {
        int r = SSL_read(ssl, buf, sizeof(buf));
        if (r <= 0) break;
        /* forward to client */
        ssize_t s = send(client_fd, buf, r, 0);
        if (s <= 0) break;

        /* accumulate for header parsing / caching */
        if (!header_parsed) {
            if (resp_len + r > resp_cap) {
                size_t newcap = resp_cap ? resp_cap * 2 : 8192;
                while (newcap < resp_len + r) newcap *= 2;
                if (newcap > MAX_CACHE_OBJECT) newcap = MAX_CACHE_OBJECT;
                char *tmp = realloc(resp_buf, newcap);
                if (!tmp) { free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0; }
                else { resp_buf = tmp; resp_cap = newcap; }
            }
            if (resp_buf && resp_len + r <= resp_cap) {
                memcpy(resp_buf + resp_len, buf, r);
                resp_len += r;
            }

            /* try to find end of headers */
            if (resp_buf && resp_len >= 4) {
                char *hdr_end = NULL;
                for (size_t i = 0; i + 3 < resp_len; ++i) {
                    if (resp_buf[i] == '\r' && resp_buf[i+1] == '\n' && resp_buf[i+2] == '\r' && resp_buf[i+3] == '\n') {
                        hdr_end = resp_buf + i + 4;
                        break;
                    }
                }
                if (hdr_end) {
                    header_parsed = 1;
                    header_bytes = hdr_end - resp_buf;
                    /* parse status line */
                    char status_line[256] = {0};
                    char *line_end = memchr(resp_buf, '\n', header_bytes);
                    if (line_end) {
                        int slen = (int)(line_end - resp_buf);
                        if (slen > 0 && slen < (int)sizeof(status_line)) {
                            memcpy(status_line, resp_buf, slen);
                            status_line[slen] = '\0';
                            if (strstr(status_line, "200")) saw_status200 = 1;
                        }
                    }
                    /* parse headers for Content-Length / Transfer-Encoding */
                    char *h = resp_buf;
                    while (h < resp_buf + header_bytes) {
                        char *ln = memchr(h, '\n', (resp_buf + header_bytes) - h);
                        if (!ln) break;
                        int llen = (int)(ln - h);
                        if (llen <= 0) break;
                        char hdrline[MAX_HEADER_LINE];
                        int copylen = llen < (int)sizeof(hdrline)-1 ? llen : (int)sizeof(hdrline)-1;
                        memcpy(hdrline, h, copylen);
                        hdrline[copylen] = '\0';
                        if (copylen > 0 && hdrline[copylen-1] == '\r') hdrline[copylen-1] = '\0';
                        if (strncasecmp(hdrline, "Content-Length:", 15) == 0) {
                            content_length = atoll(hdrline + 15);
                        } else if (strncasecmp(hdrline, "Transfer-Encoding:", 18) == 0) {
                            if (strcasestr(hdrline + 18, "chunked")) chunked = 1;
                        }
                        h = ln + 1;
                    }
                    /* decide caching eligibility */
                    if (saw_status200 && !chunked && content_length >= 0 && content_length <= MAX_CACHE_OBJECT && resp_cap >= header_bytes + (size_t)content_length) {
                        can_cache = 1;
                    } else {
                        can_cache = 0;
                        free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                    }
                }
            }
        } else {
            /* headers parsed; append if caching */
            if (can_cache && resp_buf && resp_len + r <= resp_cap) {
                memcpy(resp_buf + resp_len, buf, r);
                resp_len += r;
            } else if (can_cache) {
                can_cache = 0;
                free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
            }
        }

        /* if caching and full body collected, store */
        if (can_cache && header_parsed && content_length >= 0) {
            size_t have_body = resp_len - header_bytes;
            if (have_body >= (size_t)content_length) {
                ensure_cache_dir();
                cache_store(req.host, req.port, req.url, resp_buf, resp_len);
                free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                can_cache = 0;
            }
        }
    }

    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(origin_tcp);
    close(client_fd);
    free(resp_buf);
    return NULL;
}

/* Thread wrapper that detaches thread */
static void spawn_worker(int client_fd) {
    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&tid, &attr, client_worker, (void *)(intptr_t)client_fd);
    pthread_attr_destroy(&attr);
}

/* SIGCHLD handler to reap children (not used but safe) */
static void sigchld_handler(int sig) {
    (void)sig;
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

int main(int argc, char *argv[]) {
    int listen_fd;
    struct sockaddr_in addr;
    int opt = 1;

    signal(SIGCHLD, sigchld_handler);

    ensure_cache_dir();

    if (init_openssl() != 0) {
        fprintf(stderr, "OpenSSL init failed\n");
        return 1;
    }

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); exit(1); }
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(LISTEN_PORT);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); exit(1); }
    if (listen(listen_fd, BACKLOG) < 0) { perror("listen"); exit(1); }

    printf("HTTPS->HTTP proxy listening on 0.0.0.0:%d\n", LISTEN_PORT);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        spawn_worker(client_fd);
    }

    close(listen_fd);
    if (global_client_ctx) SSL_CTX_free(global_client_ctx);
    EVP_cleanup();
    ERR_free_strings();
    return 0;
}
