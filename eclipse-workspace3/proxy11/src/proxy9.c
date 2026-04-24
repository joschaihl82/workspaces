/*
 * proxy.c
 *
 * Minimal HTTP proxy that:
 *  - launches /usr/bin/chromium with proxy settings (http and https)
 *  - logs GET requests to stdout with timestamp and client IP:port
 *  - responds to every request on the main proxy port with a simple HTML page
 *  - listens on :443 and responds with an HTTP 301 redirect to the same host on :80
 *
 * Default proxy port: 8888
 * Redirect port: 443 -> http://host:80/...
 *
 * Build:
 *   gcc -pthread -o proxy proxy.c
 *
 * Run:
 *   ./proxy
 *
 * Note: binding to port 443 typically requires root privileges.
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>    /* strcasecmp */
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <pthread.h>
#include <sys/time.h>
#include <time.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#define BACKLOG 16
#define BUF_SIZE 16384
#define DEFAULT_PORT 8888
#define REDIRECT_PORT 443

static int listen_port = DEFAULT_PORT;
static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

static void launch_chrome_with_proxy(int port) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return;
    }
    if (pid > 0) return; /* parent continues */

    /* child process */
    char tmpl[] = "/tmp/chrome-profile-XXXXXX";
    char *tmpdir = mkdtemp(tmpl);
    if (tmpdir) chmod(tmpdir, 0700);
    else tmpdir = "/tmp";

    char proxy_arg[256];
    snprintf(proxy_arg, sizeof(proxy_arg),
             "--proxy-server=http=127.0.0.1:%d;https=127.0.0.1:%d", port, port);

    char user_data_arg[256];
    snprintf(user_data_arg, sizeof(user_data_arg), "--user-data-dir=%s", tmpdir);

    const char *candidate = "/usr/bin/chromium";

    int logfd = open("/tmp/chrome-launch.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (logfd >= 0) {
        dprintf(logfd, "=== chrome launcher child pid %d starting ===\n", getpid());
        dprintf(logfd, "proxy arg: %s\n", proxy_arg);
    }

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) close(devnull);
    }

    const char *display = getenv("DISPLAY");
    const char *wayland = getenv("WAYLAND_DISPLAY");
    int use_headless = 0;
    if ((!display || display[0] == '\0') && (!wayland || wayland[0] == '\0')) {
        use_headless = 1;
    }

    char *argv[24];
    int ai = 0;
    argv[ai++] = (char *)candidate;
    argv[ai++] = proxy_arg;
    argv[ai++] = user_data_arg;
    argv[ai++] = "--no-first-run";
    argv[ai++] = "--no-default-browser-check";
    argv[ai++] = "--disable-extensions";
    argv[ai++] = "--disable-component-update";
    argv[ai++] = "--disable-background-networking";
    argv[ai++] = "--disable-sync";
    argv[ai++] = "--no-sandbox";
    argv[ai++] = "--disable-gpu";
    argv[ai++] = "--proxy-bypass-list=<-loopback>";
    if (use_headless) {
        argv[ai++] = "--headless=new";
        argv[ai++] = "--remote-debugging-port=9222";
    }
    argv[ai] = NULL;

    execv(candidate, argv);

    if (logfd >= 0) {
        int err = errno;
        dprintf(logfd, "execv('%s') failed: errno=%d (%s)\n", candidate, err, strerror(err));
        dprintf(logfd, "Child exiting pid %d\n", getpid());
        close(logfd);
    }

    struct timespec _ts;
    _ts.tv_sec = 0;
    _ts.tv_nsec = 100 * 1000 * 1000; /* 100 ms */
    nanosleep(&_ts, NULL);

    _exit(127);
}

/* Utility functions */

static void trim_crlf(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\r' || s[n-1] == '\n')) { s[n-1] = '\0'; --n; }
}

static int starts_with_ci(const char *s, const char *p) {
    while (*p) {
        if (!*s) return 0;
        if (tolower((unsigned char)*s) != tolower((unsigned char)*p)) return 0;
        s++; p++;
    }
    return 1;
}

/* split host[:port] into host and port (port=0 if absent) */
static void split_hostport(const char *hp, char *host, size_t hostlen, int *port) {
    const char *colon = strchr(hp, ':');
    if (colon) {
        size_t hlen = colon - hp;
        if (hlen >= hostlen) hlen = hostlen - 1;
        memcpy(host, hp, hlen);
        host[hlen] = '\0';
        *port = atoi(colon + 1);
    } else {
        strncpy(host, hp, hostlen-1);
        host[hostlen-1] = '\0';
        *port = 0;
    }
}

/* Build a full http URL for display (http://host/path) */
static void build_http_url(char *out, size_t outlen, const char *host, const char *path) {
    if (!host || host[0] == '\0') {
        snprintf(out, outlen, "http://localhost%s", path ? path : "/");
    } else {
        const char *p = (path && path[0]) ? path : "/";
        snprintf(out, outlen, "http://%s%s", host, p);
    }
}

/* Send a simple 200 OK HTML page with orig_url in <h1> */
static void send_default_html(int fd, const char *orig_url) {
    char body[4096];
    int body_len = snprintf(body, sizeof(body),
        "<!doctype html>\n"
        "<html>\n"
        "<head><meta charset=\"utf-8\"><title>Default Page</title></head>\n"
        "<body>\n"
        "<h1>%s</h1>\n"
        "<p>This is a default HTML response from the proxy.</p>\n"
        "</body>\n"
        "</html>\n", orig_url ? orig_url : "unknown");

    char header[512];
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n", body_len);

    send(fd, header, header_len, 0);
    send(fd, body, body_len, 0);
}

/* Send a 301 redirect to the provided location */
static void send_301_redirect(int fd, const char *location) {
    char body[512];
    int body_len = snprintf(body, sizeof(body),
        "<html><head><title>301 Moved Permanently</title></head>\n"
        "<body><h1>301 Moved Permanently</h1>\n"
        "<p>Resource moved to <a href=\"%s\">%s</a></p>\n"
        "</body></html>\n", location, location);

    char header[512];
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 301 Moved Permanently\r\n"
        "Location: %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n", location, body_len);

    send(fd, header, header_len, 0);
    send(fd, body, body_len, 0);
}

/* Read until "\r\n\r\n" or buffer full; returns bytes read or -1 */
static ssize_t recv_headers(int fd, char *buf, size_t buflen) {
    ssize_t total = 0;
    while (total < (ssize_t)(buflen - 1)) {
        ssize_t n = recv(fd, buf + total, buflen - 1 - total, 0);
        if (n <= 0) {
            if (n == 0) return total;
            if (errno == EINTR) continue;
            return -1;
        }
        total += n;
        buf[total] = '\0';
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n")) break;
    }
    return total;
}

/* Get current UTC timestamp in ISO8601 (thread-safe) */
static void iso8601_utc(char *out, size_t outlen) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    strftime(out, outlen, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* Log GET request to stdout: timestamp, client ip:port, method, url, Host header */
static void log_get_request(const struct sockaddr_in *addr, const char *method, const char *url, const char *host_hdr) {
    char ts[64];
    iso8601_utc(ts, sizeof(ts));
    char ipbuf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr->sin_addr, ipbuf, sizeof(ipbuf));
    int port = ntohs(addr->sin_port);

    pthread_mutex_lock(&log_mutex);
    if (host_hdr && host_hdr[0]) {
        printf("%s %s:%d %s %s Host: %s\n", ts, ipbuf, port, method, url, host_hdr);
    } else {
        printf("%s %s:%d %s %s\n", ts, ipbuf, port, method, url);
    }
    fflush(stdout);
    pthread_mutex_unlock(&log_mutex);
}

/* Connection handling */

struct client_arg {
    int fd;
    struct sockaddr_in addr;
    int listen_port; /* which listening socket accepted this client */
};

static void handle_client_with_addr(int client_fd, const struct sockaddr_in *cli_addr, int lport) {
    char buf[BUF_SIZE];
    ssize_t n = recv_headers(client_fd, buf, sizeof(buf));
    if (n <= 0) return;

    /* Extract request line */
    char *line_end = strstr(buf, "\r\n");
    if (!line_end) line_end = strchr(buf, '\n');
    if (!line_end) {
        send_default_html(client_fd, "malformed-request");
        return;
    }
    size_t reqline_len = line_end - buf;
    char reqline[1024];
    if (reqline_len >= sizeof(reqline)) reqline_len = sizeof(reqline)-1;
    memcpy(reqline, buf, reqline_len);
    reqline[reqline_len] = '\0';
    trim_crlf(reqline);

    char method[32] = {0}, target[1024] = {0}, proto[64] = {0};
    if (sscanf(reqline, "%31s %1023s %63s", method, target, proto) < 2) {
        send_default_html(client_fd, "invalid-request-line");
        return;
    }

    /* Find Host header (case-insensitive) */
    char host_hdr[512] = {0};
    char *p = buf;
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (starts_with_ci(p, "Host:")) {
            const char *val = p + 5;
            while (*val == ' ' || *val == '\t') ++val;
            const char *eol = strstr(val, "\r\n");
            if (!eol) eol = strchr(val, '\n');
            if (!eol) eol = val + strlen(val);
            size_t vlen = eol - val;
            if (vlen >= sizeof(host_hdr)) vlen = sizeof(host_hdr)-1;
            memcpy(host_hdr, val, vlen);
            host_hdr[vlen] = '\0';
            trim_crlf(host_hdr);
            break;
        }
    }

    /* If this connection was accepted on the redirect port, send 301 to :80 */
    if (lport == REDIRECT_PORT) {
        char location[2048] = {0};

        /* If target is absolute URI, convert to http and force :80 */
        if (starts_with_ci(target, "http://") || starts_with_ci(target, "https://")) {
            /* find "://" and then host/path */
            const char *p = strstr(target, "://");
            const char *rest = p ? p + 3 : target;
            /* split host and path */
            const char *slash = strchr(rest, '/');
            char hostpart[512] = {0};
            const char *pathpart = "/";
            if (slash) {
                size_t hlen = slash - rest;
                if (hlen >= sizeof(hostpart)) hlen = sizeof(hostpart)-1;
                memcpy(hostpart, rest, hlen);
                hostpart[hlen] = '\0';
                pathpart = slash;
            } else {
                strncpy(hostpart, rest, sizeof(hostpart)-1);
                hostpart[sizeof(hostpart)-1] = '\0';
                pathpart = "/";
            }
            /* strip any existing port from hostpart */
            char hostonly[512] = {0};
            int dummy_port = 0;
            split_hostport(hostpart, hostonly, sizeof(hostonly), &dummy_port);
            snprintf(location, sizeof(location), "http://%s:80%s", hostonly, pathpart);
        } else if (target[0] == '/' && host_hdr[0]) {
            /* origin-form: use Host header */
            char hostonly[512] = {0};
            int dummy_port = 0;
            split_hostport(host_hdr, hostonly, sizeof(hostonly), &dummy_port);
            snprintf(location, sizeof(location), "http://%s:80%s", hostonly, target);
        } else {
            /* fallback: use host header if present, otherwise raw target */
            if (host_hdr[0]) {
                char hostonly[512] = {0};
                int dummy_port = 0;
                split_hostport(host_hdr, hostonly, sizeof(hostonly), &dummy_port);
                snprintf(location, sizeof(location), "http://%s:80/%s", hostonly, target);
            } else {
                snprintf(location, sizeof(location), "http://%s:80/", target);
            }
        }

        send_301_redirect(client_fd, location);
        return;
    }

    /* For other listening ports (default proxy), behave as before: return default HTML */
    char orig_url[2048] = {0};

    /* CONNECT: do NOT tunnel; respond with simple HTML showing a https://-like string */
    if (strcasecmp(method, "CONNECT") == 0) {
        char host[256] = {0};
        int port = 0;
        split_hostport(target, host, sizeof(host), &port);
        if (host[0] == '\0') {
            snprintf(orig_url, sizeof(orig_url), "https://%s", target);
        } else {
            if (port > 0 && port != 443)
                snprintf(orig_url, sizeof(orig_url), "https://%s:%d/", host, port);
            else
                snprintf(orig_url, sizeof(orig_url), "https://%s/", host);
        }

        log_get_request(cli_addr, method, orig_url, host_hdr);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* absolute URI */
    if (starts_with_ci(target, "http://") || starts_with_ci(target, "https://")) {
        snprintf(orig_url, sizeof(orig_url), "%s", target);
        if (strcasecmp(method, "GET") == 0) log_get_request(cli_addr, method, orig_url, host_hdr);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* origin-form */
    if (target[0] == '/' && host_hdr[0]) {
        char host_only[256] = {0};
        int port = 0;
        split_hostport(host_hdr, host_only, sizeof(host_only), &port);
        build_http_url(orig_url, sizeof(orig_url), host_only, target);
        if (strcasecmp(method, "GET") == 0) log_get_request(cli_addr, method, orig_url, host_hdr);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* fallback */
    snprintf(orig_url, sizeof(orig_url), "%s", target);
    if (strcasecmp(method, "GET") == 0) log_get_request(cli_addr, method, orig_url, host_hdr);
    send_default_html(client_fd, orig_url);
}

static void *client_thread(void *arg) {
    struct client_arg *ca = (struct client_arg*)arg;
    int client_fd = ca->fd;
    struct sockaddr_in cli_addr = ca->addr;
    int lport = ca->listen_port;
    free(ca);

    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    handle_client_with_addr(client_fd, &cli_addr, lport);
    close(client_fd);
    return NULL;
}

/* Helper to create and bind a listening socket on given port */
static int create_listen_socket(int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(s);
        return -1;
    }
    if (listen(s, BACKLOG) < 0) {
        close(s);
        return -1;
    }
    return s;
}

int main(void) {
    listen_port = DEFAULT_PORT;

    /* Launch /usr/bin/chromium with proxy for both http and https */
    launch_chrome_with_proxy(listen_port);

    /* Create two listening sockets:
     *  - main proxy on listen_port (DEFAULT_PORT)
     *  - redirector on REDIRECT_PORT (443)
     */
    int sock_main = create_listen_socket(listen_port);
    if (sock_main < 0) { perror("create_listen_socket main"); return 1; }

    int sock_redirect = create_listen_socket(REDIRECT_PORT);
    if (sock_redirect < 0) {
        /* If binding to 443 fails (likely due to permissions), continue with main only */
        fprintf(stderr, "Warning: could not bind to port %d: %s\n", REDIRECT_PORT, strerror(errno));
        sock_redirect = -1;
    }

    printf("Proxy listening on :%d\n", listen_port);
    if (sock_redirect >= 0) printf("Redirector listening on :%d -> :80\n", REDIRECT_PORT);

    /* Use select to accept on either socket */
    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_main, &rfds);
        int maxfd = sock_main;
        if (sock_redirect >= 0) {
            FD_SET(sock_redirect, &rfds);
            if (sock_redirect > maxfd) maxfd = sock_redirect;
        }

        int rv = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (rv < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        if (FD_ISSET(sock_main, &rfds)) {
            struct sockaddr_in cli;
            socklen_t clilen = sizeof(cli);
            int client_fd = accept(sock_main, (struct sockaddr*)&cli, &clilen);
            if (client_fd >= 0) {
                pthread_t tid;
                struct client_arg *ca = malloc(sizeof(*ca));
                if (!ca) { close(client_fd); continue; }
                ca->fd = client_fd;
                ca->addr = cli;
                ca->listen_port = listen_port;
                if (pthread_create(&tid, NULL, client_thread, ca) != 0) {
                    perror("pthread_create");
                    close(client_fd);
                    free(ca);
                    continue;
                }
                pthread_detach(tid);
            }
        }

        if (sock_redirect >= 0 && FD_ISSET(sock_redirect, &rfds)) {
            struct sockaddr_in cli;
            socklen_t clilen = sizeof(cli);
            int client_fd = accept(sock_redirect, (struct sockaddr*)&cli, &clilen);
            if (client_fd >= 0) {
                pthread_t tid;
                struct client_arg *ca = malloc(sizeof(*ca));
                if (!ca) { close(client_fd); continue; }
                ca->fd = client_fd;
                ca->addr = cli;
                ca->listen_port = REDIRECT_PORT;
                if (pthread_create(&tid, NULL, client_thread, ca) != 0) {
                    perror("pthread_create");
                    close(client_fd);
                    free(ca);
                    continue;
                }
                pthread_detach(tid);
            }
        }
    }

    if (sock_main >= 0) close(sock_main);
    if (sock_redirect >= 0) close(sock_redirect);
    return 0;
}
