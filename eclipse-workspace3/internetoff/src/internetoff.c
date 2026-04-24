// simple_proxy_server.c
// Compile: gcc -pthread -o simple_proxy_server simple_proxy_server.c
// Run: sudo ./simple_proxy_server 8080

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define BACKLOG 16
#define BUF_SIZE 8192

// HTML-escape a string into dst. dst must be at least 6 * src_len + 1 to be safe.
static void html_escape(const char *src, char *dst, size_t dst_size) {
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; ++si) {
        unsigned char c = src[si];
        if (c == '&') {
            if (di + 5 < dst_size) { memcpy(dst + di, "&amp;", 5); di += 5; }
        } else if (c == '<') {
            if (di + 4 < dst_size) { memcpy(dst + di, "&lt;", 4); di += 4; }
        } else if (c == '>') {
            if (di + 4 < dst_size) { memcpy(dst + di, "&gt;", 4); di += 4; }
        } else if (c == '"') {
            if (di + 6 < dst_size) { memcpy(dst + di, "&quot;", 6); di += 6; }
        } else if (c == '\'') {
            if (di + 6 < dst_size) { memcpy(dst + di, "&#39;", 5); di += 5; }
        } else {
            dst[di++] = c;
        }
    }
    dst[di] = '\0';
}

struct client_arg {
    int fd;
    struct sockaddr_in addr;
};

static void *handle_client(void *argp) {
    struct client_arg arg = *(struct client_arg *)argp;
    free(argp);
    int fd = arg.fd;
    char buf[BUF_SIZE];
    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) { close(fd); return NULL; }
    buf[n] = '\0';

    // Parse request line: METHOD SP PATH SP HTTP/...
    char method[16] = {0}, path[2048] = {0};
    if (sscanf(buf, "%15s %2047s", method, path) != 2) {
        close(fd); return NULL;
    }

    // Find Host header
    char host[1024] = {0};
    const char *p = strstr(buf, "\r\n");
    if (p) {
        const char *headers = p + 2;
        const char *h = strstr(headers, "\r\nHost:");
        if (!h) h = strstr(headers, "\r\nhost:");
        if (h) {
            h += 2; // skip CRLF
            // read the Host line
            char line[1024] = {0};
            const char *line_end = strstr(h, "\r\n");
            if (line_end) {
                size_t len = (size_t)(line_end - h);
                if (len >= sizeof(line)) len = sizeof(line) - 1;
                memcpy(line, h, len);
                // line is like "Host: example.com:8080"
                const char *colon = strchr(line, ':');
                if (colon) {
                    // skip "Host:" or "host:"
                    const char *val = colon + 1;
                    while (*val == ' ') ++val;
                    strncpy(host, val, sizeof(host) - 1);
                } else {
                    // fallback: try to parse after "Host"
                    const char *space = strchr(line, ' ');
                    if (space) {
                        const char *val = space + 1;
                        strncpy(host, val, sizeof(host) - 1);
                    }
                }
            }
        }
    }

    // Build full URL: if host present, use http://host + path, else use path
    char url[4096];
    if (host[0]) {
        snprintf(url, sizeof(url), "http://%s%s", host, path);
    } else {
        snprintf(url, sizeof(url), "%s", path);
    }

    // HTML-escape URL
    char esc[8192];
    html_escape(url, esc, sizeof(esc));

    // Build response body
    char body[9216];
    int body_len = snprintf(body, sizeof(body),
        "<!doctype html>\n"
        "<html>\n"
        "<head><meta charset=\"utf-8\"><title>Requested URL</title></head>\n"
        "<body>\n"
        "<h1>%s</h1>\n"
        "<hr>\n"
        "<p>Method: %s</p>\n"
        "<p>Client: %s</p>\n"
        "</body>\n"
        "</html>\n",
        esc, method, inet_ntoa(arg.addr.sin_addr)
    );

    // Build headers and send
    char header[512];
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n",
        body_len
    );

    // send header then body
    send(fd, header, header_len, 0);
    send(fd, body, body_len, 0);

    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
	unsigned short port;
	if(argc>1)
		port = atoi(argv[1]);
	else
		port = 8080;

    if (port <= 0 || port > 65535) {
        fprintf(stderr, "Invalid port\n");
        return 1;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in srv = {0};
    srv.sin_family = AF_INET;
    srv.sin_addr.s_addr = INADDR_ANY;
    srv.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        perror("bind"); close(listen_fd); return 1;
    }

    if (listen(listen_fd, BACKLOG) < 0) {
        perror("listen"); close(listen_fd); return 1;
    }

    printf("Listening on 0.0.0.0:%d\n", port);

    while (1) {
        struct sockaddr_in cli;
        socklen_t clilen = sizeof(cli);
        int fd = accept(listen_fd, (struct sockaddr *)&cli, &clilen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        struct client_arg *carg = malloc(sizeof(*carg));
        if (!carg) { close(fd); continue; }
        carg->fd = fd;
        carg->addr = cli;

        pthread_t tid;
        if (pthread_create(&tid, NULL, handle_client, carg) != 0) {
            perror("pthread_create");
            close(fd);
            free(carg);
            continue;
        }
        pthread_detach(tid);
    }

    close(listen_fd);
    return 0;
}
