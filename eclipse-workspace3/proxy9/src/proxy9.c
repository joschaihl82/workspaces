/*
 * proxy.c
 *
 * Launch /usr/bin/chromium with proxy settings (http and https) from main()
 * (no command-line args required), then run a minimal HTTP proxy that:
 *  - logs GET requests to stdout with timestamp and client IP:port
 *  - responds with a default HTML page whose <h1> contains the original requested URL
 *  - handles CONNECT by establishing a TCP tunnel and relaying bytes
 *
 * Default port: 8888
 *
 * Build:
 *   gcc -pthread -o proxy proxy.c
 *
 * Run:
 *   ./proxy
 *
 * Notes:
 * - The launcher writes diagnostics to /tmp/chrome-launch.log when exec fails.
 * - The proxy does not perform TLS interception; CONNECT requests are tunneled.
 * - This targets Unix-like systems (Linux). Adjust for other platforms.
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
#include <netdb.h>
#include <sys/select.h>

#define BACKLOG 16
#define BUF_SIZE 16384
#define DEFAULT_PORT 8888

static int listen_port = DEFAULT_PORT;
static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

/* --- Launch /usr/bin/chromium with proxy settings ---------------------- */

/* This launcher:
 * - forks a child
 * - creates a temporary user-data-dir
 * - attempts to exec /usr/bin/chromium only
 * - passes explicit http and https proxy settings to Chromium
 * - adds helpful flags (--no-sandbox, --disable-gpu)
 * - if no DISPLAY/Wayland, adds headless flags
 * - logs exec failures to /tmp/chrome-launch.log
 */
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

    /* Build explicit proxy-server argument with both http and https */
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

    /* detach stdio so child doesn't hold terminal */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) close(devnull);
    }

    /* detect if DISPLAY or Wayland is present; if not, use headless */
    const char *display = getenv("DISPLAY");
    const char *wayland = getenv("WAYLAND_DISPLAY");
    int use_headless = 0;
    if ((!display || display[0] == '\0') && (!wayland || wayland[0] == '\0')) {
        use_headless = 1;
    }

    /* build argv (execv expects argv[0] to be program path) */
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
    /* optional bypass list: do not proxy localhost */
    argv[ai++] = "--proxy-bypass-list=<-loopback>";
    if (use_headless) {
        argv[ai++] = "--headless=new";
        argv[ai++] = "--remote-debugging-port=9222";
    }
    argv[ai] = NULL;

    /* attempt exec */
    execv(candidate, argv);

    /* execv returned -> failure; log and exit child */
    if (logfd >= 0) {
        int err = errno;
        dprintf(logfd, "execv('%s') failed: errno=%d (%s)\n", candidate, err, strerror(err));
        dprintf(logfd, "Child exiting pid %d\n", getpid());
        close(logfd);
    }

    /* short sleep to avoid tight loop in case parent logic changes */
    struct timespec _ts;
    _ts.tv_sec = 0;
    _ts.tv_nsec = 100 * 1000 * 1000; /* 100 ms */
    nanosleep(&_ts, NULL);

    _exit(127);
}

/* --- Utility functions for proxy -------------------------------------- */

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

/* --- CONNECT tunneling helpers ---------------------------------------- */

/* Connect to host:port (numeric or name). Returns socket fd or -1 on error. */
static int connect_remote(const char *host, int port) {
    struct addrinfo hints, *res, *rp;
    char portstr[16];
    int sfd = -1;
    int err;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    snprintf(portstr, sizeof(portstr), "%d", port);
    err = getaddrinfo(host, portstr, &hints, &res);
    if (err != 0) return -1;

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

/* Relay data between two fds until EOF or error. Uses select for simplicity. */
static void relay_loop(int a_fd, int b_fd) {
    char buf[8192];
    int maxfd = (a_fd > b_fd ? a_fd : b_fd) + 1;
    fd_set readfds;
    ssize_t n;

    while (1) {
        FD_ZERO(&readfds);
        FD_SET(a_fd, &readfds);
        FD_SET(b_fd, &readfds);

        if (select(maxfd, &readfds, NULL, NULL, NULL) < 0) break;

        if (FD_ISSET(a_fd, &readfds)) {
            n = recv(a_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(b_fd, buf, n, 0) != n) break;
        }

        if (FD_ISSET(b_fd, &readfds)) {
            n = recv(b_fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(a_fd, buf, n, 0) != n) break;
        }
    }
}

/* --- Connection handling ----------------------------------------------- */

struct client_arg {
    int fd;
    struct sockaddr_in addr;
};

static void handle_client_with_addr(int client_fd, const struct sockaddr_in *cli_addr) {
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

    char orig_url[2048] = {0};

    /* CONNECT: establish tunnel and relay */
    if (strcasecmp(method, "CONNECT") == 0) {
        char host[256] = {0};
        int port = 0;
        split_hostport(target, host, sizeof(host), &port);
        if (port == 0) port = 443;

        int remote_fd = connect_remote(host, port);
        if (remote_fd < 0) {
            /* Could not connect: send 502 Bad Gateway */
            const char *resp =
                "HTTP/1.1 502 Bad Gateway\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                "Connection: close\r\n"
                "\r\n"
                "<html><body><h1>502 Bad Gateway</h1></body></html>\r\n";
            send(client_fd, resp, strlen(resp), 0);
            return;
        }

        /* Send 200 Connection Established to client */
        const char *conn_est = "HTTP/1.1 200 Connection Established\r\n\r\n";
        if (send(client_fd, conn_est, strlen(conn_est), 0) <= 0) {
            close(remote_fd);
            return;
        }

        /* Relay raw bytes between client and remote until closed */
        relay_loop(client_fd, remote_fd);

        close(remote_fd);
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
    free(ca);

    /* set a small recv timeout to avoid hanging clients */
    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    handle_client_with_addr(client_fd, &cli_addr);
    close(client_fd);
    return NULL;
}

/* --- main -------------------------------------------------------------- */

int main(void) {
    listen_port = DEFAULT_PORT;

    /* Launch /usr/bin/chromium with proxy for both http and https */
    launch_chrome_with_proxy(listen_port);

    /* Start proxy server */
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(listen_port);

    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(sock); return 1;
    }

    if (listen(sock, BACKLOG) < 0) {
        perror("listen"); close(sock); return 1;
    }

    printf("Proxy listening on :%d\n", listen_port);

    while (1) {
        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int client_fd = accept(sock, (struct sockaddr*)&cli, &clilen);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        pthread_t tid;
        struct client_arg *ca = malloc(sizeof(*ca));
        if (!ca) { close(client_fd); continue; }
        ca->fd = client_fd;
        ca->addr = cli;

        if (pthread_create(&tid, NULL, client_thread, ca) != 0) {
            perror("pthread_create");
            close(client_fd);
            free(ca);
            continue;
        }
        pthread_detach(tid);
    }

    close(sock);
    return 0;
}
