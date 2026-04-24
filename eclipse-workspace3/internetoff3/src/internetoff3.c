#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>

int request_count = 0;

typedef struct {
    char method[16];
    char target[512];
} HttpRequest;

/* Lexer: Pointer-safe token extraction */
int scan_token(const char **cursor, char *dest, size_t dest_sz, const char *end) {
    while (*cursor < end && (**cursor == ' ' || **cursor == '\t' || **cursor == '\r' || **cursor == '\n')) (*cursor)++;
    const char *start = *cursor;
    while (*cursor < end && **cursor != ' ' && **cursor != '\t' && **cursor != '\r' && **cursor != '\n') (*cursor)++;
    size_t len = *cursor - start;
    if (len == 0 || len >= dest_sz) return 0;
    memcpy(dest, start, len);
    dest[len] = '\0';
    return 1;
}

void handle_client(int client) {
    char buf[8192];
    ssize_t n = read(client, buf, sizeof(buf) - 1);
    if (n <= 0) return;

    const char *ptr = buf;
    const char *end = buf + n;
    HttpRequest req = {0};

    if (!scan_token(&ptr, req.method, sizeof(req.method), end)) return;
    if (!scan_token(&ptr, req.target, sizeof(req.target), end)) return;

    if (strcasecmp(req.method, "CONNECT") == 0) {
        printf("[CONNECT] Blocking HTTPS for %s to force HTTP fallback\n", req.target);
        // We send a 403 Forbidden for the tunnel to tell the browser HTTPS is not allowed here
        dprintf(client, "HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n");
    }
    else {
        request_count++;
        time_t now = time(NULL);
        char *time_str = ctime(&now);
        time_str[strcspn(time_str, "\n")] = 0;

        const char *html =
            "<!DOCTYPE html><html><head><meta charset='UTF-8'>"
            "<style>"
            "body{font-family:sans-serif;background:#0f172a;color:#f8fafc;display:flex;justify-content:center;align-items:center;height:100vh;margin:0;}"
            ".card{text-align:center;border:1px solid #334155;padding:3rem;border-radius:1rem;background:#1e293b;box-shadow:0 25px 50px -12px rgba(0,0,0,0.5);}"
            "h1{color:#38bdf8;margin:0;} .url{color:#eab308;font-family:monospace;background:#0f172a;padding:5px 10px;border-radius:5px;}"
            "</style></head>"
            "<body><div class='card'><h1>Offline Intercept</h1>"
            "<p>Request #%d captured for:</p>"
            "<p class='url'>%s</p>"
            "<p style='color:#94a3b8;'>Time: %s</p></div></body></html>";

        char body[4096];
        int body_len = snprintf(body, sizeof(body), html, request_count, req.target, time_str);

        dprintf(client,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/html; charset=UTF-8\r\n"
            "Content-Length: %d\r\n"
            "Connection: close\r\n\r\n%s", body_len, body);

        printf("[200 OK] Serving Offline HTML for: %s\n", req.target);
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = INADDR_ANY, .sin_port = htons((uint16_t)port) };
    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) { perror("Bind failed"); return 1; }
    listen(server_fd, 20);

    if (fork() == 0) {
        char p_arg[64];
        snprintf(p_arg, sizeof(p_arg), "--proxy-server=http://127.0.0.1:%d", port);

        char *args[] = {
            "chromium",
            p_arg,
            "--incognito",
            "--allow-insecure-localhost",
            "http://example.com",
            NULL
        };
        execvp(args[0], args);
        exit(1);
    }

    while (1) {
        int client = accept(server_fd, NULL, NULL);
        if (client >= 0) { handle_client(client); close(client); }
    }
    return 0;
}
