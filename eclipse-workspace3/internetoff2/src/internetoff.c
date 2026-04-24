/*
 * proxy.c
 *
 * Minimal multi-threaded HTTP proxy that:
 *  - parses incoming requests (CONNECT, absolute-URI, origin-form)
 *  - extracts the original URL
 *  - responds with a default HTML page (HTTP/1.1 200 OK) whose <h1> contains the original URL
 *
 * Build:
 *   gcc -pthread -o proxy proxy.c
 *
 * Run:
 *   ./proxy 8888
 *
 * Notes:
 * - This is a simple educational example, not a production proxy.
 * - It reads headers until the blank line, extracts Host header and request-line.
 * - For CONNECT it shows "https://host:port"; for absolute URIs it uses the target;
 *   for origin-form it builds "http://Host/path".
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

#define BACKLOG 16
#define BUF_SIZE 16384

static int listen_port = 8888;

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

/* Build a full http location string for display (http://host:80/path) */
static void build_http_url(char *out, size_t outlen, const char *host, const char *path) {
    if (!host || host[0] == '\0') {
        snprintf(out, outlen, "http://localhost%s", path ? path : "/");
    } else {
        const char *p = (path && path[0]) ? path : "/";
        /* omit explicit :80 for readability */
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

    /* send header then body */
    ssize_t s;
    s = send(fd, header, header_len, 0);
    (void)s;
    s = send(fd, body, body_len, 0);
    (void)s;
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

static void handle_client(int client_fd) {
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

    /* Case: CONNECT host:port */
    if (strcasecmp(method, "CONNECT") == 0) {
        char host[256] = {0};
        int port = 0;
        split_hostport(target, host, sizeof(host), &port);
        if (port == 0) port = 443;
        snprintf(orig_url, sizeof(orig_url), "https://%s:%d", host, port);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* Case: absolute URI in request line (http:// or https://) */
    if (starts_with_ci(target, "http://") || starts_with_ci(target, "https://")) {
        /* Use the target as the original URL */
        snprintf(orig_url, sizeof(orig_url), "%s", target);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* Case: origin-form (path only) - use Host header to build full URL */
    if (target[0] == '/' && host_hdr[0]) {
        char host_only[256] = {0};
        int port = 0;
        split_hostport(host_hdr, host_only, sizeof(host_only), &port);
        build_http_url(orig_url, sizeof(orig_url), host_only, target);
        send_default_html(client_fd, orig_url);
        return;
    }

    /* Fallback: show the raw target */
    snprintf(orig_url, sizeof(orig_url), "%s", target);
    send_default_html(client_fd, orig_url);
}

static void *client_thread(void *arg) {
    int client_fd = *(int*)arg;
    free(arg);

    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    handle_client(client_fd);
    close(client_fd);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc >= 2) listen_port = atoi(argv[1]);
    if (listen_port <= 0 || listen_port > 65535) listen_port = 8888;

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
        int *pfd = malloc(sizeof(int));
        if (!pfd) { close(client_fd); continue; }
        *pfd = client_fd;
        if (pthread_create(&tid, NULL, client_thread, pfd) != 0) {
            perror("pthread_create");
            close(client_fd);
            free(pfd);
            continue;
        }
        pthread_detach(tid);
    }

    close(sock);
    return 0;
}
