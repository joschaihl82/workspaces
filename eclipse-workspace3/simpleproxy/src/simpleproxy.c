#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <signal.h>

typedef struct {
    char method[16];
    char url[512];
} HttpRequest;

// Hilfsfunktion: Sucht das nächste Wort und kopiert es sicher
int scan_token(const char **src, char *dest, size_t dest_sz, const char *end) {
    // Whitespace überspringen
    while (*src < end && (**src == ' ' || **src == '\t')) (*src)++;

    const char *start = *src;
    // Wortende finden
    while (*src < end && **src != ' ' && **src != '\t' && **src != '\r' && **src != '\n') (*src)++;

    size_t len = *src - start;
    if (len == 0 || len >= dest_sz) return 0;

    memcpy(dest, start, len);
    dest[len] = '\0';
    return 1;
}

void handle_client(int client) {
    char buf[4096];
    ssize_t n = read(client, buf, sizeof(buf) - 1);
    if (n <= 0) return;

    const char *ptr = buf;
    const char *end = buf + n;
    HttpRequest req = {0};

    // PARSER-LOGIK
    // 1. Scanne Methode (z.B. GET)
    if (!scan_token(&ptr, req.method, sizeof(req.method), end)) return;
    // 2. Scanne URL
    if (!scan_token(&ptr, req.url, sizeof(req.url), end)) return;

    // Logik-Entscheidung basierend auf den Tokens
    if (strcasecmp(req.method, "CONNECT") == 0) {
        // Port bei Host-Anfragen entfernen (z.B. google.com:443 -> google.com)
        char *port_sep = strchr(req.url, ':');
        if (port_sep) *port_sep = '\0';

        dprintf(client, "HTTP/1.1 301 Moved Permanently\r\n"
                       "Location: http://%s/\r\n"
                       "Connection: close\r\n\r\n", req.url);
    } else {
        const char *html = "<html><body><h1>Sicherer Proxy</h1><p>Token-basiert geparst.</p></body></html>";
        dprintf(client, "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/html\r\n"
                       "Content-Length: %zu\r\n"
                       "Connection: close\r\n\r\n%s", strlen(html), html);
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = INADDR_ANY, .sin_port = htons((uint16_t)port) };
    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) return perror("bind"), 1;

    listen(server_fd, 15);
    printf("Lexer-Proxy auf Port %d aktiv...\n", port);

    while (1) {
        int client = accept(server_fd, NULL, NULL);
        if (client >= 0) {
            handle_client(client);
            close(client);
        }
    }
    return 0;
}
