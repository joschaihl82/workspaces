/*
 * proxy.c - Multithreaded HTTP proxy with optional TLS MITM and on-disk GET cache
 *
 * Features:
 * - Listens on 127.0.0.1:8080
 * - Thread pool for handling clients
 * - Supports plain HTTP proxying and CONNECT tunneling
 * - Optional TLS MITM: when enabled, the proxy will terminate client TLS,
 *   establish TLS to origin, and can inspect/cache decrypted HTTP responses.
 * - Simple on-disk cache for GET responses (only for decrypted HTTP responses)
 * - Auto-generates a local CA (if not present) in ./ca/ and per-host certs on demand
 *
 * WARNING:
 * - MITM decrypts TLS traffic. You must install and trust the generated CA
 *   certificate (./ca/ca.crt) in your browser/OS to avoid certificate errors.
 * - Use MITM only on systems you control and for legitimate debugging/testing.
 *
 * Build:
 *   gcc -O2 -Wall -pthread -lssl -lcrypto -o proxy proxy.c
 *
 * Run:
 *   ./proxy
 *
 * The code is intentionally conservative about caching:
 * - Only caches GET responses with HTTP/1.x status 200
 * - Requires Content-Length header and size <= MAX_CACHE_OBJECT
 * - Skips Transfer-Encoding: chunked responses
 *
 * Notes:
 * - This is a compact example. For production use, add robust error handling,
 *   certificate caching, eviction policy, and security hardening.
 */

#define _GNU_SOURCE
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
#include <stdarg.h>

/* OpenSSL */
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <openssl/rsa.h>
#include <openssl/bn.h>

/* ===== Configuration ===== */
#define LISTEN_PORT 8080
#define MAX_QUEUE 64
#define NUM_WORKERS 8
#define MAX_BUFFER 8192
#define MAX_URL 2048
#define MAX_HEADER_LINE 4096

/* Cache configuration */
#define CACHE_DIR "./cache"
#define CA_DIR "./ca"
#define CA_CERT_PATH CA_DIR "/ca.crt"
#define CA_KEY_PATH  CA_DIR "/ca.key"
#define MAX_CACHE_OBJECT (10 * 1024 * 1024) /* 10 MB */
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

/* MITM toggle: set to 1 to enable TLS interception for CONNECT requests */
static int enable_mitm = 1;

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

/* OpenSSL CA objects (loaded/generated at startup) */
static X509 *ca_cert = NULL;
static EVP_PKEY *ca_pkey = NULL;

/* ===== Utility ===== */

static void log_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* ===== Simple FNV-1a hash for filenames ===== */
static void fnv1a_hash_hex(const char *s, char *out, size_t outlen) {
    uint64_t hash = 14695981039346656037ULL;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        hash ^= (uint64_t)(*p++);
        hash *= 1099511628211ULL;
    }
    char tmp[17];
    snprintf(tmp, sizeof(tmp), "%016llx", (unsigned long long)hash);
    if (outlen > 0) {
        strncpy(out, tmp, outlen - 1);
        out[outlen - 1] = '\0';
    }
}

/* ===== Cache helpers ===== */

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
            unlink(CACHE_DIR);
            mkdir(CACHE_DIR, 0755);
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
        /* fallback copy */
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

/* ===== OpenSSL helpers: CA generation and per-host cert creation ===== */

/* Ensure CA directory exists */
static void ca_dir_init(void) {
    struct stat st;
    if (stat(CA_DIR, &st) != 0) {
        if (mkdir(CA_DIR, 0755) == 0) {
            fprintf(stderr, "[ca] created directory %s\n", CA_DIR);
        } else {
            fprintf(stderr, "[ca] failed to create directory %s: %s\n", CA_DIR, strerror(errno));
        }
    }
}

/* Generate a new RSA key */
static EVP_PKEY *generate_rsa_key(int bits) {
    EVP_PKEY *pkey = NULL;
    RSA *rsa = NULL;
    BIGNUM *bn = NULL;

    bn = BN_new();
    if (!bn) return NULL;
    if (!BN_set_word(bn, RSA_F4)) { BN_free(bn); return NULL; }

    rsa = RSA_new();
    if (!rsa) { BN_free(bn); return NULL; }
    if (!RSA_generate_key_ex(rsa, bits, bn, NULL)) {
        RSA_free(rsa);
        BN_free(bn);
        return NULL;
    }
    BN_free(bn);

    pkey = EVP_PKEY_new();
    if (!pkey) { RSA_free(rsa); return NULL; }
    if (!EVP_PKEY_assign_RSA(pkey, rsa)) {
        EVP_PKEY_free(pkey);
        RSA_free(rsa);
        return NULL;
    }
    /* rsa is now owned by pkey */
    return pkey;
}

/* Create a self-signed CA cert and write to files */
static int create_ca(const char *cert_path, const char *key_path) {
    int ret = -1;
    EVP_PKEY *pkey = NULL;
    X509 *x = NULL;

    pkey = generate_rsa_key(2048);
    if (!pkey) { log_err("[ca] failed to generate CA key"); goto cleanup; }

    x = X509_new();
    if (!x) goto cleanup;

    ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL));
    X509_gmtime_adj(X509_get_notBefore(x), 0);
    X509_gmtime_adj(X509_get_notAfter(x), (long)60*60*24*365*10); /* 10 years */

    X509_set_pubkey(x, pkey);

    X509_NAME *name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "C",  MBSTRING_ASC, (unsigned char *)"US", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "O",  MBSTRING_ASC, (unsigned char *)"Local Proxy CA", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char *)"Local Proxy CA", -1, -1, 0);

    /* issuer = subject for self-signed */
    X509_set_issuer_name(x, name);

    /* BasicConstraints: CA:TRUE */
    X509_EXTENSION *ext;
    ext = X509V3_EXT_conf_nid(NULL, NULL, NID_basic_constraints, "CA:TRUE");
    if (ext) { X509_add_ext(x, ext, -1); X509_EXTENSION_free(ext); }

    /* Key usage */
    ext = X509V3_EXT_conf_nid(NULL, NULL, NID_key_usage, "keyCertSign,cRLSign");
    if (ext) { X509_add_ext(x, ext, -1); X509_EXTENSION_free(ext); }

    if (!X509_sign(x, pkey, EVP_sha256())) { goto cleanup; }

    /* Write key and cert */
    FILE *kf = fopen(key_path, "wb");
    if (!kf) { log_err("[ca] failed to open key file %s: %s", key_path, strerror(errno)); goto cleanup; }
    PEM_write_PrivateKey(kf, pkey, NULL, NULL, 0, NULL, NULL);
    fclose(kf);

    FILE *cf = fopen(cert_path, "wb");
    if (!cf) { log_err("[ca] failed to open cert file %s: %s", cert_path, strerror(errno)); goto cleanup; }
    PEM_write_X509(cf, x);
    fclose(cf);

    ret = 0;
cleanup:
    if (ret != 0) {
        if (pkey) EVP_PKEY_free(pkey);
        if (x) X509_free(x);
    } else {
        /* keep pkey and x loaded into globals by caller if desired */
    }
    return ret;
}

/* Load or create CA cert/key into ca_cert and ca_pkey */
static int load_or_create_ca(void) {
    ca_dir_init();

    FILE *cf = fopen(CA_CERT_PATH, "rb");
    FILE *kf = fopen(CA_KEY_PATH, "rb");
    if (cf && kf) {
        /* load */
        ca_cert = PEM_read_X509(cf, NULL, NULL, NULL);
        ca_pkey = PEM_read_PrivateKey(kf, NULL, NULL, NULL);
        fclose(cf);
        fclose(kf);
        if (!ca_cert || !ca_pkey) {
            log_err("[ca] failed to load existing CA files, regenerating");
            if (ca_cert) { X509_free(ca_cert); ca_cert = NULL; }
            if (ca_pkey) { EVP_PKEY_free(ca_pkey); ca_pkey = NULL; }
            unlink(CA_CERT_PATH);
            unlink(CA_KEY_PATH);
        } else {
            fprintf(stderr, "[ca] loaded existing CA cert/key from %s and %s\n", CA_CERT_PATH, CA_KEY_PATH);
            return 0;
        }
    }

    /* create new CA */
    if (create_ca(CA_CERT_PATH, CA_KEY_PATH) != 0) {
        log_err("[ca] failed to create CA");
        return -1;
    }
    /* load newly created */
    cf = fopen(CA_CERT_PATH, "rb");
    kf = fopen(CA_KEY_PATH, "rb");
    if (!cf || !kf) {
        log_err("[ca] failed to open newly created CA files");
        if (cf) fclose(cf);
        if (kf) fclose(kf);
        return -1;
    }
    ca_cert = PEM_read_X509(cf, NULL, NULL, NULL);
    ca_pkey = PEM_read_PrivateKey(kf, NULL, NULL, NULL);
    fclose(cf);
    fclose(kf);
    if (!ca_cert || !ca_pkey) {
        log_err("[ca] failed to load newly created CA cert/key");
        return -1;
    }
    fprintf(stderr, "[ca] created and loaded CA cert/key at %s and %s\n", CA_CERT_PATH, CA_KEY_PATH);
    return 0;
}

/* Create a per-host certificate signed by the CA.
 * Returns a newly allocated EVP_PKEY* and X509* (both must be freed by caller).
 */
static int create_cert_for_host(const char *host, EVP_PKEY **out_pkey, X509 **out_cert) {
    if (!ca_cert || !ca_pkey) return -1;

    int ret = -1;
    EVP_PKEY *pkey = NULL;
    X509 *x = NULL;

    pkey = generate_rsa_key(2048);
    if (!pkey) { log_err("[ca] failed to generate host key"); goto cleanup; }

    x = X509_new();
    if (!x) goto cleanup;

    ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL));
    X509_gmtime_adj(X509_get_notBefore(x), 0);
    X509_gmtime_adj(X509_get_notAfter(x), (long)60*60*24*365*2); /* 2 years */

    X509_set_pubkey(x, pkey);

    X509_NAME *name = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(name, "C",  MBSTRING_ASC, (unsigned char *)"US", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "O",  MBSTRING_ASC, (unsigned char *)"Local Proxy", -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char *)host, -1, -1, 0);

    /* issuer from CA */
    X509_set_issuer_name(x, X509_get_subject_name(ca_cert));

    /* SubjectAltName with DNS:host */
    X509_EXTENSION *ext = NULL;
    char san[512];
    snprintf(san, sizeof(san), "DNS:%s", host);
    ext = X509V3_EXT_conf_nid(NULL, NULL, NID_subject_alt_name, san);
    if (ext) { X509_add_ext(x, ext, -1); X509_EXTENSION_free(ext); }

    /* Key usage */
    ext = X509V3_EXT_conf_nid(NULL, NULL, NID_key_usage, "digitalSignature,keyEncipherment");
    if (ext) { X509_add_ext(x, ext, -1); X509_EXTENSION_free(ext); }

    /* Extended key usage: serverAuth */
    ext = X509V3_EXT_conf_nid(NULL, NULL, NID_ext_key_usage, "serverAuth");
    if (ext) { X509_add_ext(x, ext, -1); X509_EXTENSION_free(ext); }

    if (!X509_sign(x, ca_pkey, EVP_sha256())) { log_err("[ca] failed to sign host cert"); goto cleanup; }

    *out_pkey = pkey;
    *out_cert = x;
    ret = 0;
    return ret;

cleanup:
    if (pkey) EVP_PKEY_free(pkey);
    if (x) X509_free(x);
    return ret;
}

/* Create an SSL_CTX for server side using a generated cert for host.
 * Caller must free the returned SSL_CTX with SSL_CTX_free.
 */
static SSL_CTX *create_server_ctx_for_host(const char *host) {
    EVP_PKEY *host_pkey = NULL;
    X509 *host_cert = NULL;
    if (create_cert_for_host(host, &host_pkey, &host_cert) != 0) {
        log_err("[mitm] failed to create cert for host %s", host);
        return NULL;
    }

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        log_err("[mitm] SSL_CTX_new failed");
        EVP_PKEY_free(host_pkey);
        X509_free(host_cert);
        return NULL;
    }

    /* Use the generated cert and key */
    if (SSL_CTX_use_certificate(ctx, host_cert) != 1) {
        log_err("[mitm] SSL_CTX_use_certificate failed");
        SSL_CTX_free(ctx);
        EVP_PKEY_free(host_pkey);
        X509_free(host_cert);
        return NULL;
    }
    if (SSL_CTX_use_PrivateKey(ctx, host_pkey) != 1) {
        log_err("[mitm] SSL_CTX_use_PrivateKey failed");
        SSL_CTX_free(ctx);
        EVP_PKEY_free(host_pkey);
        X509_free(host_cert);
        return NULL;
    }

    /* Verify private key */
    if (!SSL_CTX_check_private_key(ctx)) {
        log_err("[mitm] private key check failed");
        SSL_CTX_free(ctx);
        EVP_PKEY_free(host_pkey);
        X509_free(host_cert);
        return NULL;
    }

    /* We can free host_cert and host_pkey after they are loaded into ctx */
    EVP_PKEY_free(host_pkey);
    X509_free(host_cert);

    /* Configure reasonable defaults */
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_COMPRESSION);

    return ctx;
}

/* Create a client SSL_CTX for connecting to origin servers */
static SSL_CTX *create_client_ctx(void) {
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_COMPRESSION);
    return ctx;
}

/* ===== Proxy Logic ===== */

/* Forward raw data between two fds (used for tunneling) */
static void forward_raw(int fd1, int fd2) {
    fd_set readfds;
    int maxfd = (fd1 > fd2) ? fd1 : fd2;
    char buf[MAX_BUFFER];
    ssize_t n;

    set_nonblock(fd1);
    set_nonblock(fd2);

    while (1) {
        FD_ZERO(&readfds);
        FD_SET(fd1, &readfds);
        FD_SET(fd2, &readfds);
        struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
        int sel = select(maxfd + 1, &readfds, NULL, NULL, &tv);
        if (sel <= 0) break;
        if (FD_ISSET(fd1, &readfds)) {
            n = recv(fd1, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(fd2, buf, n, 0) <= 0) break;
        }
        if (FD_ISSET(fd2, &readfds)) {
            n = recv(fd2, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (send(fd1, buf, n, 0) <= 0) break;
        }
    }

    set_block(fd1);
    set_block(fd2);
}

/* Forward data between two SSL objects (client_ssl <-> server_ssl) and optionally cache HTTP responses */
static void forward_ssl_and_cache(SSL *client_ssl, SSL *server_ssl, http_message_t *initial_msg, const char *initial_reqbuf, int initial_reqlen) {
    /* This function will:
     * - Send the initial request buffer (if any) from client to server
     * - Then loop, reading from both SSL objects and forwarding
     * - When reading from server_ssl, attempt to parse HTTP response headers and
     *   buffer the response for caching if eligible (200 + Content-Length + <= MAX_CACHE_OBJECT)
     *
     * Note: This is a simplified approach and assumes HTTP/1.x responses.
     */

    fd_set readfds;
    int client_fd = SSL_get_fd(client_ssl);
    int server_fd = SSL_get_fd(server_ssl);
    int maxfd = (client_fd > server_fd) ? client_fd : server_fd;
    char buf[MAX_BUFFER];
    ssize_t n;

    /* Send initial request (which may contain headers/body) */
    if (initial_reqlen > 0) {
        int sent = 0;
        while (sent < initial_reqlen) {
            int w = SSL_write(server_ssl, initial_reqbuf + sent, initial_reqlen - sent);
            if (w <= 0) break;
            sent += w;
        }
    }

    /* Response buffering for caching */
    char *resp_buf = NULL;
    size_t resp_cap = 0;
    size_t resp_len = 0;
    int header_parsed = 0;
    size_t header_bytes = 0;
    ssize_t content_length = -1;
    int saw_status = 0;
    char status_line[256] = {0};
    int can_cache = 0;

    /* Set non-blocking on underlying fds to allow select to work */
    set_nonblock(client_fd);
    set_nonblock(server_fd);

    while (1) {
        FD_ZERO(&readfds);
        FD_SET(client_fd, &readfds);
        FD_SET(server_fd, &readfds);
        struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
        int sel = select(maxfd + 1, &readfds, NULL, NULL, &tv);
        if (sel <= 0) break;

        /* Data from client -> server */
        if (FD_ISSET(client_fd, &readfds)) {
            n = SSL_read(client_ssl, buf, sizeof(buf));
            if (n <= 0) break;
            int w = SSL_write(server_ssl, buf, n);
            if (w <= 0) break;
        }

        /* Data from server -> client */
        if (FD_ISSET(server_fd, &readfds)) {
            n = SSL_read(server_ssl, buf, sizeof(buf));
            if (n <= 0) break;
            /* Forward to client */
            if (SSL_write(client_ssl, buf, n) <= 0) break;

            /* Buffer for caching if not yet decided */
            if (!header_parsed) {
                /* ensure capacity */
                if (resp_len + n > resp_cap) {
                    size_t newcap = resp_cap ? resp_cap * 2 : 8192;
                    while (newcap < resp_len + n) newcap *= 2;
                    if (newcap > MAX_CACHE_OBJECT) newcap = MAX_CACHE_OBJECT;
                    char *tmp = realloc(resp_buf, newcap);
                    if (!tmp) { free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0; }
                    else { resp_buf = tmp; resp_cap = newcap; }
                }
                if (resp_buf && resp_len + n <= resp_cap) {
                    memcpy(resp_buf + resp_len, buf, n);
                    resp_len += n;
                }

                /* Try to find end of headers */
                if (resp_buf) {
                    char *hdr_end = NULL;
                    if (resp_len >= 4) hdr_end = strstr(resp_buf, "\r\n\r\n");
                    if (hdr_end) {
                        header_parsed = 1;
                        header_bytes = (hdr_end - resp_buf) + 4;
                        /* status line */
                        char *line_end = strstr(resp_buf, "\r\n");
                        if (line_end) {
                            size_t slen = line_end - resp_buf;
                            if (slen < sizeof(status_line)) {
                                memcpy(status_line, resp_buf, slen);
                                status_line[slen] = '\0';
                                saw_status = 1;
                            }
                        }
                        /* parse headers */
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
                                    content_length = -2; /* chunked -> don't cache */
                                }
                            }
                            h = ln + 2;
                        }
                        if (saw_status && strstr(status_line, "200") && content_length >= 0 && content_length <= MAX_CACHE_OBJECT) {
                            can_cache = 1;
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
                            fprintf(stderr, "[cache] not cacheable: status='%s' content_length=%zd\n", status_line, content_length);
                            can_cache = 0;
                            free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                        }
                    }
                }
            } else {
                /* headers parsed; append body if caching */
                if (can_cache && resp_buf && resp_len + n <= resp_cap) {
                    memcpy(resp_buf + resp_len, buf, n);
                    resp_len += n;
                } else if (can_cache) {
                    can_cache = 0;
                    free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                }
            }

            /* If caching and full body collected, store */
            if (can_cache && header_parsed && content_length >= 0) {
                size_t have_body = resp_len - header_bytes;
                if (have_body >= (size_t)content_length) {
                    cache_store_buffer(initial_msg->host, initial_msg->port, initial_msg->url, resp_buf, resp_len);
                    free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                    can_cache = 0;
                }
            }
        }
    }

    set_block(client_fd);
    set_block(server_fd);
}

/* Handle CONNECT tunnel (with optional MITM) */
static void handle_connect(int client_fd, http_message_t *msg, const char *initial_buf, int initial_len) {
    /* Connect to target server */
    int target_fd = connect_to_host(msg->host, msg->port);
    if (target_fd < 0) {
        const char *err = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
        send(client_fd, err, strlen(err), 0);
        close(client_fd);
        return;
    }

    if (!enable_mitm) {
        /* Simple tunnel: send 200 and forward raw bytes */
        const char *response = "HTTP/1.1 200 Connection Established\r\n\r\n";
        send(client_fd, response, strlen(response), 0);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }

    /* MITM path:
     * - Send 200 to client
     * - Create SSL_CTX with per-host cert and accept TLS from client
     * - Create SSL client to origin and perform TLS handshake
     * - Forward decrypted HTTP between client SSL and server SSL, with caching
     */

    const char *response = "HTTP/1.1 200 Connection Established\r\n\r\n";
    if (send(client_fd, response, strlen(response), 0) <= 0) {
        close(client_fd);
        close(target_fd);
        return;
    }

    /* Create server-side SSL_CTX for this host */
    SSL_CTX *server_ctx = create_server_ctx_for_host(msg->host);
    if (!server_ctx) {
        log_err("[mitm] failed to create server ctx for %s", msg->host);
        /* fallback to raw tunnel */
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }

    /* Create client-side SSL_CTX for origin */
    SSL_CTX *client_ctx = create_client_ctx();
    if (!client_ctx) {
        log_err("[mitm] failed to create client ctx");
        SSL_CTX_free(server_ctx);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }

    /* Wrap client_fd into SSL and accept */
    SSL *client_ssl = SSL_new(server_ctx);
    if (!client_ssl) {
        log_err("[mitm] SSL_new client failed");
        SSL_CTX_free(server_ctx);
        SSL_CTX_free(client_ctx);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }
    SSL_set_fd(client_ssl, client_fd);
    /* perform SSL_accept */
    if (SSL_accept(client_ssl) <= 0) {
        unsigned long err = ERR_get_error();
        const char *err_str = ERR_error_string(err, NULL);
        if (!err_str || !strstr(err_str, "alert bad certificate")) {
            log_err("[mitm] SSL_accept failed for %s: %s", msg->host, err_str ? err_str : "(unknown error)");
        } else {
            fprintf(stderr, "[mitm] client rejected MITM cert for %s, falling back to raw tunnel\n", msg->host);
        }
        SSL_free(client_ssl);
        SSL_CTX_free(server_ctx);
        SSL_CTX_free(client_ctx);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }

    /* Wrap target_fd into SSL and connect */
    SSL *server_ssl = SSL_new(client_ctx);
    if (!server_ssl) {
        log_err("[mitm] SSL_new server failed");
        SSL_free(client_ssl);
        SSL_CTX_free(server_ctx);
        SSL_CTX_free(client_ctx);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }
    SSL_set_fd(server_ssl, target_fd);
    if (SSL_connect(server_ssl) <= 0) {
        log_err("[mitm] SSL_connect to origin failed for %s: %s", msg->host, ERR_error_string(ERR_get_error(), NULL));
        SSL_free(client_ssl);
        SSL_free(server_ssl);
        SSL_CTX_free(server_ctx);
        SSL_CTX_free(client_ctx);
        forward_raw(client_fd, target_fd);
        close(client_fd);
        close(target_fd);
        return;
    }

    /* Now we have client_ssl and server_ssl; forward decrypted HTTP and cache GET responses */
    forward_ssl_and_cache(client_ssl, server_ssl, msg, initial_buf, initial_len);

    SSL_shutdown(client_ssl);
    SSL_shutdown(server_ssl);
    SSL_free(client_ssl);
    SSL_free(server_ssl);
    SSL_CTX_free(server_ctx);
    SSL_CTX_free(client_ctx);
    close(client_fd);
    close(target_fd);
}

/* Handle regular HTTP proxy (GET, POST, etc.) with caching for GET */
static void handle_http_request_plain(int client_fd, int target_fd,
                                 http_message_t *msg, const char *reqbuf, int reqlen) {
    fd_set readfds;
    char buf[MAX_BUFFER];
    ssize_t n;
    int maxfd = (client_fd > target_fd) ? client_fd : target_fd;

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
    /* Forward remaining headers and body from the original client buffer (without original request line) */
    if (reqlen > 0 && reqbuf != NULL) {
        send(target_fd, reqbuf, reqlen, 0);
    }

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
                    can_cache = 0;
                    free(resp_buf); resp_buf = NULL; resp_cap = resp_len = 0;
                }
            }

            /* If caching and we've collected full response, store it */
            if (can_cache && content_length >= 0 && header_parsed) {
                size_t have_body = resp_len - header_bytes;
                if (have_body >= (size_t)content_length) {
                    /* store to disk */
                    cache_store_buffer(msg->host, msg->port, msg->url, resp_buf, resp_len);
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

    if (msg.is_connect) {
        /* Handle CONNECT (may MITM) */
        handle_connect(client_fd, &msg, buf, n);
        return;
    }

    /* Non-CONNECT: plain HTTP proxy */
    target_fd = connect_to_host(msg.host, msg.port);
    if (target_fd < 0) {
        const char *err = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
        send(client_fd, err, strlen(err), 0);
        close(client_fd);
        return;
    }

    fprintf(stderr, "[proxy] %s %s -> %s:%d\n", msg.method, msg.url, msg.host, msg.port);

    /* Strip the original request line; pass only headers+body to handler */
    char *header_start = strstr(buf, "\r\n");
    const char *header_buf = NULL;
    int header_len = 0;

    if (header_start) {
        header_start += 2; /* skip \r\n */
        header_buf = header_start;
        header_len = (int)(n - (header_start - buf));
        if (header_len < 0) header_len = 0;
    }

    handle_http_request_plain(client_fd, target_fd, &msg,
                              header_buf ? header_buf : NULL,
                              header_buf ? header_len : 0);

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

    /* Initialize OpenSSL */
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();

    queue_init();
    cache_init();

    /* Load or create CA */
    if (enable_mitm) {
        if (load_or_create_ca() != 0) {
            log_err("[ca] failed to load or create CA; disabling MITM");
            enable_mitm = 0;
        } else {
            fprintf(stderr, "[ca] CA ready at %s (install this cert in your browser to trust MITM)\n", CA_CERT_PATH);
        }
    }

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

    /* Cleanup OpenSSL objects */
    if (ca_cert) X509_free(ca_cert);
    if (ca_pkey) EVP_PKEY_free(ca_pkey);
    EVP_cleanup();
    ERR_free_strings();

    return 0;
}

