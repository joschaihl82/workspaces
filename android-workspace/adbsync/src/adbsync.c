/*
 * adbsync.c
 *
 * Extended plain-C ADB client for pushing files.
 * - Uses only C standard library + POSIX sockets/APIs.
 * - Supports exec-based push and SYNC-based push.
 * - Supports listing devices and selecting a device by serial.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall -Wextra -o adbsync adbsync.c
 *
 * Usage:
 *   ./adbsync --list
 *   ./adbsync --push-exec local.apk /data/local/tmp/app.apk
 *   ./adbsync --push-sync local.apk /data/local/tmp/app.apk --serial <SERIAL>
 *   ./adbsync --push-exec local.apk /data/local/tmp/app.apk --install
 *
 * This is a learning/demo tool. It is not a drop-in replacement for adb.
 *
 * Author: educational example
 */

#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <time.h>
#include <ctype.h>
#include <signal.h>

/* Configuration */
#define ADB_HOST "127.0.0.1"
#define ADB_PORT 5037
#define BUF_SIZE 16384
#define SYNC_CHUNK 65536
#define DEFAULT_MODE 0644
#define DEFAULT_EXEC_MODE 0755

/* Logging helpers */
static int verbose = 1;
static void logv(const char *fmt, ...) {
    if (!verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    exit(EXIT_FAILURE);
}

/* Utility: hex length header for ADB control protocol */
static int adb_send_control_cmd(int sock, const char *cmd) {
    size_t len = strlen(cmd);
    if (len > 0xFFFF) return -1;
    char hdr[5];
    snprintf(hdr, sizeof(hdr), "%04x", (unsigned)len);
    if (send(sock, hdr, 4, 0) != 4) return -1;
    if (send(sock, cmd, len, 0) != (ssize_t)len) return -1;
    return 0;
}

/* Read exactly n bytes */
static ssize_t read_n(int sock, void *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = recv(sock, (char*)buf + off, n - off, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return (ssize_t)off;
        off += (size_t)r;
    }
    return (ssize_t)off;
}

/* Read 4 ASCII status bytes (OKAY/FAIL/...) */
static int adb_read_status(int sock, char out[5]) {
    char st[4];
    if (read_n(sock, st, 4) != 4) return -1;
    memcpy(out, st, 4);
    out[4] = '\0';
    return 0;
}

/* Connect to local ADB server */
static int connect_adb_server(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(ADB_PORT);
    if (inet_pton(AF_INET, ADB_HOST, &addr.sin_addr) != 1) {
        close(s);
        return -1;
    }
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(s);
        return -1;
    }
    return s;
}

/* Read a hex-length-prefixed string from ADB server (control responses) */
static char *adb_read_length_prefixed(int sock) {
    char lenbuf[4];
    if (read_n(sock, lenbuf, 4) != 4) return NULL;
    char tmp[5]; memcpy(tmp, lenbuf, 4); tmp[4] = '\0';
    long len = strtol(tmp, NULL, 16);
    if (len <= 0) return NULL;
    char *buf = malloc((size_t)len + 1);
    if (!buf) return NULL;
    if (read_n(sock, buf, (size_t)len) != len) { free(buf); return NULL; }
    buf[len] = '\0';
    return buf;
}

/* Build transport command */
static char *build_transport_cmd(const char *serial) {
    if (!serial || serial[0] == '\0') {
        return strdup("host:transport-any");
    } else {
        size_t n = strlen("host:transport:") + strlen(serial) + 1;
        char *s = malloc(n);
        if (!s) return NULL;
        snprintf(s, n, "host:transport:%s", serial);
        return s;
    }
}

/* Query list of devices from ADB server */
static int list_devices(void) {
    int s = connect_adb_server();
    if (s < 0) { perror("connect adb server"); return -1; }
    if (adb_send_control_cmd(s, "host:devices") != 0) { close(s); return -1; }
    char status[5];
    if (adb_read_status(s, status) != 0) { close(s); return -1; }
    if (strcmp(status, "OKAY") != 0) {
        fprintf(stderr, "host:devices failed: %s\n", status);
        close(s);
        return -1;
    }
    char *payload = adb_read_length_prefixed(s);
    if (!payload) { close(s); return -1; }
    /* payload is lines "serial\tstate\n" */
    printf("Devices:\n%s", payload);
    free(payload);
    close(s);
    return 0;
}

/* Open a transport-bound connection to the device (returns socket bound to device) */
static int open_transport(int *server_sock, const char *serial) {
    int s = connect_adb_server();
    if (s < 0) { perror("connect adb server"); return -1; }
    char *transport = build_transport_cmd(serial);
    if (!transport) { close(s); return -1; }
    if (adb_send_control_cmd(s, transport) != 0) { free(transport); close(s); return -1; }
    free(transport);
    char status[5];
    if (adb_read_status(s, status) != 0) { close(s); return -1; }
    if (strcmp(status, "OKAY") != 0) {
        if (strcmp(status, "FAIL") == 0) {
            char *msg = adb_read_length_prefixed(s);
            if (msg) {
                fprintf(stderr, "transport FAIL: %s\n", msg);
                free(msg);
            } else {
                fprintf(stderr, "transport FAIL (no message)\n");
            }
        } else {
            fprintf(stderr, "transport response: %s\n", status);
        }
        close(s);
        return -1;
    }
    if (server_sock) *server_sock = s;
    return s;
}

/* Open a raw service on the device (e.g., exec:, sync:) after transport is selected */
static int open_device_service(int server_sock, const char *service_cmd) {
    if (adb_send_control_cmd(server_sock, service_cmd) != 0) return -1;
    char status[5];
    if (adb_read_status(server_sock, status) != 0) return -1;
    if (strcmp(status, "OKAY") != 0) {
        fprintf(stderr, "service open failed: %s\n", status);
        return -1;
    }
    return 0;
}

/* Exec-based push: open exec:sh -c 'cat > "remote" && chmod mode remote' and stream file */
static int push_exec(const char *localpath, const char *remotepath, const char *serial, int do_install) {
    int fd = open(localpath, O_RDONLY);
    if (fd < 0) { perror("open local file"); return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("fstat"); close(fd); return -1; }
    off_t total = st.st_size;

    int s = open_transport(NULL, serial);
    if (s < 0) { close(fd); return -1; }

    /* Build exec command. Use double quotes around path to allow spaces; assume no double quotes in path. */
    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "exec:sh -c 'cat > \"%s\" && chmod %o \"%s\"'", remotepath, DEFAULT_EXEC_MODE, remotepath);

    if (adb_send_control_cmd(s, cmd) != 0) { close(s); close(fd); return -1; }
    char status[5];
    if (adb_read_status(s, status) != 0) { close(s); close(fd); return -1; }
    if (strcmp(status, "OKAY") != 0) {
        fprintf(stderr, "exec open failed: %s\n", status);
        close(s); close(fd); return -1;
    }

    /* Stream file */
    ssize_t r;
    char buf[BUF_SIZE];
    off_t sent = 0;
    time_t last_report = time(NULL);
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        ssize_t w = send(s, buf, (size_t)r, 0);
        if (w != r) {
            perror("send");
            close(s); close(fd); return -1;
        }
        sent += r;
        time_t now = time(NULL);
        if (now != last_report) {
            last_report = now;
            double pct = total ? (double)sent * 100.0 / (double)total : 100.0;
            logv("\r[exec] sent %" PRId64 " / %" PRId64 " bytes (%.1f%%)", (int64_t)sent, (int64_t)total, pct);
            fflush(stderr);
        }
    }
    if (r < 0) { perror("read local file"); close(s); close(fd); return -1; }

    /* Signal EOF to remote */
    shutdown(s, SHUT_WR);

    /* Read any remote output until EOF */
    while ((r = recv(s, buf, sizeof(buf)-1, 0)) > 0) {
        buf[r] = '\0';
        fwrite(buf, 1, (size_t)r, stdout);
    }
    logv("\n[exec] push complete: %s -> %s\n", localpath, remotepath);

    close(s);
    close(fd);

    if (do_install) {
        /* Reconnect and run pm install -r */
        int s2 = open_transport(NULL, serial);
        if (s2 < 0) return -1;
        char pmcmd[1024];
        snprintf(pmcmd, sizeof(pmcmd), "exec:pm install -r \"%s\"", remotepath);
        if (adb_send_control_cmd(s2, pmcmd) != 0) { close(s2); return -1; }
        if (adb_read_status(s2, status) != 0) { close(s2); return -1; }
        if (strcmp(status, "OKAY") != 0) {
            fprintf(stderr, "pm install open failed: %s\n", status);
            close(s2); return -1;
        }
        /* Read install output */
        ssize_t n;
        while ((n = recv(s2, buf, sizeof(buf)-1, 0)) > 0) {
            buf[n] = '\0';
            fwrite(buf, 1, (size_t)n, stdout);
        }
        close(s2);
    }

    return 0;
}

/* --- SYNC protocol implementation --- */

/*
 * SYNC packet layout (common simplified view):
 * Each packet begins with a 4-byte ASCII command (e.g., "SEND", "DATA", "DONE", "OKAY", "FAIL", "STAT", "LIST").
 * For network transport, ADB uses little-endian 32-bit values for numeric fields in payloads.
 *
 * Common sequence for sending a file:
 *  - client: "SEND" + path\0 + mode (as 32-bit little-endian)
 *  - server: "OKAY" or "FAIL"
 *  - client: send one or more "DATA" packets: "DATA" + (4-byte little-endian length) + data
 *  - client: "DONE" + (4-byte little-endian mtime)
 *  - server: "OKAY" or "FAIL"
 *
 * This implementation follows that pattern. It does not implement LIST/STAT fully beyond basic checks.
 */

/* Helper: write 4-byte little-endian uint32 */
static void write_u32_le(uint8_t *buf, uint32_t v) {
    buf[0] = (uint8_t)(v & 0xFF);
    buf[1] = (uint8_t)((v >> 8) & 0xFF);
    buf[2] = (uint8_t)((v >> 16) & 0xFF);
    buf[3] = (uint8_t)((v >> 24) & 0xFF);
}

/* Helper: read 4-byte little-endian uint32 from buffer */
static uint32_t read_u32_le(const uint8_t *buf) {
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}

/* Send raw sync packet: 4-byte command + payload (payload may be NULL) */
static int sync_send_packet(int sock, const char cmd[4], const void *payload, size_t payload_len) {
    /* Packet is command (4 bytes) followed by payload */
    ssize_t w;
    w = send(sock, cmd, 4, 0);
    if (w != 4) return -1;
    if (payload_len > 0 && payload) {
        w = send(sock, payload, payload_len, 0);
        if (w != (ssize_t)payload_len) return -1;
    }
    return 0;
}

/* Read exactly n bytes into buffer (wrapper) */
static int sync_read_exact(int sock, void *buf, size_t n) {
    ssize_t r = read_n(sock, buf, n);
    return (r == (ssize_t)n) ? 0 : -1;
}

/* Read a 4-byte command from sync channel */
static int sync_read_cmd(int sock, char out[5]) {
    if (sync_read_exact(sock, out, 4) != 0) return -1;
    out[4] = '\0';
    return 0;
}

/* Read a 4-byte little-endian length after a command */
static int sync_read_len32(int sock, uint32_t *out) {
    uint8_t buf[4];
    if (sync_read_exact(sock, buf, 4) != 0) return -1;
    *out = read_u32_le(buf);
    return 0;
}

/* Send a SYNC SEND request: path\0 + mode (u32 le) */
static int sync_send_send(int sock, const char *remote_path, uint32_t mode) {
    size_t pathlen = strlen(remote_path) + 1;
    size_t payload_len = pathlen + 4;
    uint8_t *payload = malloc(payload_len);
    if (!payload) return -1;
    memcpy(payload, remote_path, pathlen);
    write_u32_le(payload + pathlen, mode);
    int rc = sync_send_packet(sock, "SEND", payload, payload_len);
    free(payload);
    return rc;
}

/* Send a SYNC DATA chunk: 4-byte len + data */
static int sync_send_data(int sock, const void *data, uint32_t len) {
    uint8_t hdr[4];
    write_u32_le(hdr, len);
    if (sync_send_packet(sock, "DATA", hdr, 4) != 0) return -1;
    if (len > 0) {
        ssize_t w = send(sock, data, len, 0);
        if (w != (ssize_t)len) return -1;
    }
    return 0;
}

/* Send SYNC DONE with mtime */
static int sync_send_done(int sock, uint32_t mtime) {
    uint8_t payload[4];
    write_u32_le(payload, mtime);
    return sync_send_packet(sock, "DONE", payload, 4);
}

/* Read OKAY/FAIL response and optional message */
static int sync_read_ok_fail(int sock, char *out_msg, size_t out_msg_sz) {
    char cmd[5];
    if (sync_read_cmd(sock, cmd) != 0) return -1;
    if (strcmp(cmd, "OKAY") == 0) {
        if (out_msg && out_msg_sz > 0) out_msg[0] = '\0';
        return 0;
    } else if (strcmp(cmd, "FAIL") == 0) {
        uint32_t len;
        if (sync_read_len32(sock, &len) != 0) return -1;
        if (len >= out_msg_sz) len = (uint32_t)(out_msg_sz - 1);
        if (len > 0) {
            if (sync_read_exact(sock, out_msg, len) != 0) return -1;
            out_msg[len] = '\0';
        } else {
            if (out_msg && out_msg_sz > 0) out_msg[0] = '\0';
        }
        return -2; /* indicate FAIL */
    } else {
        fprintf(stderr, "unexpected sync response: %.4s\n", cmd);
        return -1;
    }
}

/* Push file using SYNC protocol */
static int push_sync(const char *localpath, const char *remotepath, const char *serial) {
    int fd = open(localpath, O_RDONLY);
    if (fd < 0) { perror("open local file"); return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { perror("fstat"); close(fd); return -1; }
    off_t total = st.st_size;
    uint32_t mtime = (uint32_t)st.st_mtime;

    /* Connect and open transport */
    int s = open_transport(NULL, serial);
    if (s < 0) { close(fd); return -1; }

    /* Open sync service */
    if (adb_send_control_cmd(s, "sync:") != 0) { close(s); close(fd); return -1; }
    char status[5];
    if (adb_read_status(s, status) != 0) { close(s); close(fd); return -1; }
    if (strcmp(status, "OKAY") != 0) {
        fprintf(stderr, "sync open failed: %s\n", status);
        close(s); close(fd); return -1;
    }

    /* Send SEND request with mode */
    uint32_t mode = (uint32_t)DEFAULT_MODE;
    if (sync_send_send(s, remotepath, mode) != 0) {
        fprintf(stderr, "sync: SEND failed\n");
        close(s); close(fd); return -1;
    }

    /* Read immediate response: server may respond with OKAY or FAIL before DATA */
    char msg[512];
    int rc = sync_read_ok_fail(s, msg, sizeof(msg));
    if (rc == -2) {
        fprintf(stderr, "sync SEND FAIL: %s\n", msg);
        close(s); close(fd); return -1;
    } else if (rc != 0) {
        /* If no immediate OKAY, continue; some servers accept SEND and wait for DATA/DONE */
        /* proceed */
    }

    /* Stream file in DATA chunks */
    ssize_t r;
    uint8_t buf[SYNC_CHUNK];
    off_t sent = 0;
    time_t last_report = time(NULL);
    while ((r = read(fd, buf, sizeof(buf))) > 0) {
        if (sync_send_data(s, buf, (uint32_t)r) != 0) {
            fprintf(stderr, "sync: DATA send failed\n");
            close(s); close(fd); return -1;
        }
        sent += r;
        time_t now = time(NULL);
        if (now != last_report) {
            last_report = now;
            double pct = total ? (double)sent * 100.0 / (double)total : 100.0;
            logv("\r[sync] sent %" PRId64 " / %" PRId64 " bytes (%.1f%%)", (int64_t)sent, (int64_t)total, pct);
            fflush(stderr);
        }
    }
    if (r < 0) { perror("read local file"); close(s); close(fd); return -1; }

    /* Send DONE with mtime */
    if (sync_send_done(s, mtime) != 0) {
        fprintf(stderr, "sync: DONE send failed\n");
        close(s); close(fd); return -1;
    }

    /* Read final OKAY/FAIL */
    rc = sync_read_ok_fail(s, msg, sizeof(msg));
    if (rc == -2) {
        fprintf(stderr, "\nsync DONE FAIL: %s\n", msg);
        close(s); close(fd); return -1;
    } else if (rc != 0) {
        fprintf(stderr, "\nsync DONE unexpected response\n");
        close(s); close(fd); return -1;
    }

    logv("\n[sync] push complete: %s -> %s\n", localpath, remotepath);

    close(s);
    close(fd);
    return 0;
}

/* Simple argument parsing */
static void print_usage(const char *prog) {
    printf("Usage:\n");
    printf("  %s --list\n", prog);
    printf("  %s --push-exec localfile remotepath [--serial SERIAL] [--install]\n", prog);
    printf("  %s --push-sync localfile remotepath [--serial SERIAL]\n", prog);
    printf("Options:\n");
    printf("  --list                List connected devices\n");
    printf("  --push-exec           Push using exec: (simple cat > remote)\n");
    printf("  --push-sync           Push using SYNC protocol (like adb push)\n");
    printf("  --serial SERIAL       Target device serial\n");
    printf("  --install             After push-exec, run pm install -r on device\n");
    printf("  --quiet               Reduce logging\n");
    printf("  --help                Show this help\n");
}

/* Main */
int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const char *mode = NULL;
    const char *local = NULL;
    const char *remote = NULL;
    const char *serial = NULL;
    int do_install = 0;

    /* Simple parse */
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--list") == 0) {
            mode = "list";
        } else if (strcmp(argv[i], "--push-exec") == 0) {
            mode = "push-exec";
            if (i + 2 < argc) {
                local = argv[++i];
                remote = argv[++i];
            } else {
                fprintf(stderr, "--push-exec requires localfile and remotepath\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--push-sync") == 0) {
            mode = "push-sync";
            if (i + 2 < argc) {
                local = argv[++i];
                remote = argv[++i];
            } else {
                fprintf(stderr, "--push-sync requires localfile and remotepath\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--serial") == 0) {
            if (i + 1 < argc) serial = argv[++i];
            else { fprintf(stderr, "--serial requires an argument\n"); return 2; }
        } else if (strcmp(argv[i], "--install") == 0) {
            do_install = 1;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            verbose = 0;
        } else if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            /* Unknown or positional */
            /* ignore */
        }
    }

    if (!mode) {
        print_usage(argv[0]);
        return 1;
    }

    if (strcmp(mode, "list") == 0) {
        return list_devices() == 0 ? 0 : 1;
    } else if (strcmp(mode, "push-exec") == 0) {
        return push_exec(local, remote, serial, do_install) == 0 ? 0 : 1;
    } else if (strcmp(mode, "push-sync") == 0) {
        return push_sync(local, remote, serial) == 0 ? 0 : 1;
    } else {
        fprintf(stderr, "unknown mode\n");
        return 2;
    }
}
