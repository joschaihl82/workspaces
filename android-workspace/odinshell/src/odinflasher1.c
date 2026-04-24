/*
 * odinflasher1.c (adb_shell_usb mode integrated)
 *
 * Minimal ADB host implementation over USB using libusb.
 * Opens a shell: stream on the device and bridges stdin/stdout.
 *
 * This variant:
 * - Defaults to VID=0x04e8 and PID=0x6860 (Samsung Galaxy series)
 * - Adds verbose debug output via -v or ADB_VERBOSE=1
 * - Uses timeouts and AUTH detection to avoid blocking
 *
 * Compile:
 *   gcc -O2 -Wall -o odinshell odinflasher1.c -lusb-1.0 -lpthread
 *
 * Run:
 *   sudo ./odinshell [-v] [VID:PID]
 *
 * Notes:
 * - Requires libusb-1.0 and device with USB debugging enabled.
 * - If device requests AUTH, approve the host on the device (RSA prompt).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <libusb-1.0/libusb.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/select.h>
#include <time.h>
#include <stdarg.h>

#define ADB_HEADER_LEN 24

/* ADB commands (ASCII in little-endian) */
#define A_CNXN 0x4e584e43u /* 'CNXN' */
#define A_AUTH 0x48545541u /* 'AUTH' */
#define A_OPEN 0x4e45504fu /* 'OPEN' */
#define A_OKAY 0x59414b4fu /* 'OKAY' */
#define A_CLSE 0x45534c43u /* 'CLSE' */
#define A_WRTE 0x45545257u /* 'WRTE' */

static volatile int g_running = 1;
static libusb_device_handle *g_handle = NULL;
static int g_iface_num = -1;
static uint8_t g_ep_in = 0, g_ep_out = 0;
static uint32_t g_local_id = 1;
static uint32_t g_remote_id = 0;
static pthread_t g_reader_thread = 0;
static struct termios g_orig_term;
static int g_have_orig_term = 0;
static int g_verbose = 0;

/* ADB message header */
struct adb_msg {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t length;
    uint32_t checksum;
    uint32_t magic;
} __attribute__((packed));

/* helpers */
static const char *cmd_name(uint32_t cmd) {
    switch (cmd) {
        case A_CNXN: return "CNXN";
        case A_AUTH: return "AUTH";
        case A_OPEN: return "OPEN";
        case A_OKAY: return "OKAY";
        case A_CLSE: return "CLSE";
        case A_WRTE: return "WRTE";
        default: return "????";
    }
}

/* checksum: sum of payload bytes modulo 2^32 */
static uint32_t payload_checksum(const uint8_t *p, uint32_t len) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < len; ++i) s += p[i];
    return s;
}

/* verbose print */
static void vlog(const char *fmt, ...) {
    if (!g_verbose) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* send adb message with optional payload */
static int adb_send_msg(uint32_t cmd, uint32_t a0, uint32_t a1, const uint8_t *payload, uint32_t len) {
    struct adb_msg hdr;
    hdr.command = cmd;
    hdr.arg0 = a0;
    hdr.arg1 = a1;
    hdr.length = len;
    hdr.checksum = payload ? payload_checksum(payload, len) : 0;
    hdr.magic = cmd ^ 0xffffffffu;

    size_t total = ADB_HEADER_LEN + len;
    uint8_t *buf = malloc(total);
    if (!buf) return -1;
    memcpy(buf, &hdr, ADB_HEADER_LEN);
    if (len && payload) memcpy(buf + ADB_HEADER_LEN, payload, len);

    int transferred = 0;
    int rc = libusb_bulk_transfer(g_handle, g_ep_out, buf, (int)total, &transferred, 5000);
    free(buf);
    if (rc != 0) {
        fprintf(stderr, "libusb_bulk_transfer out failed: %s\n", libusb_error_name(rc));
        return -1;
    }
    vlog("sent %s arg0=%u arg1=%u len=%u", cmd_name(cmd), a0, a1, len);
    return 0;
}

/* read exactly n bytes from device via bulk IN with per-try timeout and overall timeout.
 * per_try_ms: timeout for each libusb_bulk_transfer call (ms)
 * overall_timeout_ms: if >0, total allowed time; if 0, treat as infinite but still use per_try_ms to avoid blocking forever.
 * Returns bytes read (>0), -2 on overall timeout, -1 on fatal error.
 */
static int usb_read_exact(uint8_t *buf, int n, int per_try_ms, int overall_timeout_ms) {
    int off = 0;
    int elapsed = 0;
    const int sleep_us = 10000;
    while (off < n && g_running) {
        int xfer = 0;
        int rc = libusb_bulk_transfer(g_handle, g_ep_in, buf + off, n - off, &xfer, per_try_ms);
        if (rc == LIBUSB_ERROR_TIMEOUT) {
            if (overall_timeout_ms > 0) {
                elapsed += per_try_ms;
                if (elapsed >= overall_timeout_ms) return -2;
            }
            usleep(sleep_us);
            continue;
        }
        if (rc != 0) {
            fprintf(stderr, "libusb_bulk_transfer in failed: %s\n", libusb_error_name(rc));
            return -1;
        }
        off += xfer;
    }
    return off;
}

/* read one adb message (header + payload) with per-try timeout and overall timeout for header */
static int adb_read_msg(struct adb_msg *hdr_out, uint8_t **payload_out, int per_try_ms, int overall_timeout_ms) {
    uint8_t hdrbuf[ADB_HEADER_LEN];
    int r = usb_read_exact(hdrbuf, ADB_HEADER_LEN, per_try_ms, overall_timeout_ms);
    if (r == -2) return -2; /* timeout */
    if (r < 0) return -1;
    memcpy(hdr_out, hdrbuf, ADB_HEADER_LEN);
    uint32_t len = hdr_out->length;
    if (len > 0) {
        uint8_t *p = malloc(len);
        if (!p) return -1;
        r = usb_read_exact(p, len, per_try_ms, overall_timeout_ms);
        if (r == -2) { free(p); return -2; }
        if (r < 0) { free(p); return -1; }
        uint32_t cs = payload_checksum(p, len);
        if (cs != hdr_out->checksum) {
            fprintf(stderr, "warning: payload checksum mismatch (got %u expected %u)\n", cs, hdr_out->checksum);
        }
        *payload_out = p;
    } else {
        *payload_out = NULL;
    }
    vlog("recv %s arg0=%u arg1=%u len=%u", cmd_name(hdr_out->command), hdr_out->arg0, hdr_out->arg1, hdr_out->length);
    return 0;
}

/* send CNXN */
static int adb_send_cnxn(void) {
    const char *s = "host::";
    uint8_t payload[64];
    size_t plen = strlen(s) + 1;
    if (plen > sizeof(payload)) plen = sizeof(payload);
    memcpy(payload, s, plen);
    return adb_send_msg(A_CNXN, 0x01000000, 4096, payload, (uint32_t)plen);
}

/* send OPEN for shell: */
static int adb_send_open_shell(uint32_t local_id) {
    const char *name = "shell:";
    return adb_send_msg(A_OPEN, local_id, 0, (const uint8_t*)name, (uint32_t)strlen(name) + 1);
}

/* send WRTE with data */
static int adb_send_write(uint32_t local_id, uint32_t remote_id, const uint8_t *data, uint32_t len) {
    return adb_send_msg(A_WRTE, local_id, remote_id, data, len);
}

/* send CLSE */
static int adb_send_clse(uint32_t local_id, uint32_t remote_id) {
    return adb_send_msg(A_CLSE, local_id, remote_id, NULL, 0);
}

/* Reader thread: receives messages and prints WRTE payloads to stdout; acknowledges with OKAY */
static void *reader_loop(void *arg) {
    (void)arg;
    while (g_running) {
        struct adb_msg hdr;
        uint8_t *payload = NULL;
        int r = adb_read_msg(&hdr, &payload, 1000, 0); /* per-try 1s, no overall timeout here */
        if (r == -2) {
            continue;
        }
        if (r < 0) {
            usleep(100000);
            continue;
        }
        uint32_t cmd = hdr.command;
        if (cmd == A_WRTE) {
            if (payload && hdr.length > 0) {
                ssize_t w = write(STDOUT_FILENO, payload, hdr.length);
                (void)w;
            }
            adb_send_msg(A_OKAY, hdr.arg1, hdr.arg0, NULL, 0);
        } else if (cmd == A_CLSE) {
            adb_send_msg(A_CLSE, hdr.arg1, hdr.arg0, NULL, 0);
            g_running = 0;
        } else if (cmd == A_OKAY) {
            if (hdr.arg1 == g_local_id && g_remote_id == 0) {
                g_remote_id = hdr.arg0;
                vlog("remote id set to %u via OKAY", g_remote_id);
            }
        } else if (cmd == A_OPEN) {
            if (g_remote_id == 0) {
                g_remote_id = hdr.arg0;
                vlog("remote id set to %u via OPEN", g_remote_id);
            }
        } else if (cmd == A_AUTH) {
            fprintf(stderr, "Device requested AUTH; please approve the host RSA key on the device.\n");
            g_running = 0;
        } else {
            /* ignore */
        }
        if (payload) free(payload);
    }
    return NULL;
}

/* find device and open with libusb; claim interface and find bulk endpoints */
static int open_device_by_vidpid(uint16_t vid, uint16_t pid) {
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(NULL, &list);
    if (cnt < 0) return -1;
    libusb_device *found = NULL;
    for (ssize_t i = 0; i < cnt; ++i) {
        libusb_device *dev = list[i];
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(dev, &desc) != 0) continue;
        if (desc.idVendor == vid && (pid == 0 || desc.idProduct == pid)) {
            found = dev;
            break;
        }
    }
    if (!found) {
        libusb_free_device_list(list, 1);
        return -1;
    }
    libusb_device_handle *handle = NULL;
    if (libusb_open(found, &handle) != 0) {
        libusb_free_device_list(list, 1);
        return -1;
    }
    libusb_free_device_list(list, 1);

    struct libusb_config_descriptor *cfg = NULL;
    if (libusb_get_active_config_descriptor(found, &cfg) != 0) {
        libusb_close(handle);
        return -1;
    }
    int iface_num = -1;
    for (int i = 0; i < cfg->bNumInterfaces; ++i) {
        const struct libusb_interface *iface = &cfg->interface[i];
        for (int a = 0; a < iface->num_altsetting; ++a) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
            uint8_t in = 0, out = 0;
            for (int e = 0; e < alt->bNumEndpoints; ++e) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK) {
                    if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) in = ep->bEndpointAddress;
                    else out = ep->bEndpointAddress;
                }
            }
            if (in && out) {
                iface_num = alt->bInterfaceNumber;
                g_ep_in = in;
                g_ep_out = out;
                break;
            }
        }
        if (iface_num >= 0) break;
    }
    libusb_free_config_descriptor(cfg);
    if (iface_num < 0) {
        libusb_close(handle);
        return -1;
    }

    if (libusb_kernel_driver_active(handle, iface_num) == 1) {
        libusb_detach_kernel_driver(handle, iface_num);
    }
    if (libusb_claim_interface(handle, iface_num) != 0) {
        libusb_close(handle);
        return -1;
    }
    g_handle = handle;
    g_iface_num = iface_num;
    vlog("claimed interface %d, ep_in=0x%02x ep_out=0x%02x", iface_num, g_ep_in, g_ep_out);
    return 0;
}

/* terminal helpers */
static void restore_terminal(void) {
    if (g_have_orig_term) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_term);
        g_have_orig_term = 0;
    }
}

static int set_raw_terminal(void) {
    struct termios t;
    if (tcgetattr(STDIN_FILENO, &g_orig_term) != 0) return -1;
    g_have_orig_term = 1;
    t = g_orig_term;
    cfmakeraw(&t);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0) return -1;
    return 0;
}

/* signal handler */
static void sigint_handler(int sig) {
    (void)sig;
    g_running = 0;
}

/* Wait for initial CNXN with overall timeout_ms. Returns 0 on CNXN, -2 on AUTH, -1 on timeout/error */
static int wait_for_initial_cnxn(int overall_timeout_ms) {
    int elapsed = 0;
    const int step_ms = 1000;
    while (g_running && (overall_timeout_ms == 0 || elapsed < overall_timeout_ms)) {
        struct adb_msg hdr;
        uint8_t *payload = NULL;
        int r = adb_read_msg(&hdr, &payload, step_ms, step_ms);
        if (r == -2) {
            elapsed += step_ms;
            continue;
        }
        if (r < 0) {
            return -1;
        }
        if (hdr.command == A_CNXN) {
            if (payload) {
                printf("Received CNXN: %s\n", (char*)payload);
            } else {
                printf("Received CNXN\n");
            }
            if (payload) free(payload);
            return 0;
        } else if (hdr.command == A_AUTH) {
            fprintf(stderr, "Device requests AUTH for ADB. Please authorize host on device (check device screen).\n");
            if (payload) free(payload);
            return -2;
        } else {
            if (payload) free(payload);
        }
    }
    return -1;
}

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s [-v] [VID:PID]\n", prog);
    fprintf(stderr, "  -v        verbose debug output (or set ADB_VERBOSE=1)\n");
    fprintf(stderr, "  VID:PID   optional device id (hex), default VID=0x04e8 PID=0x6860\n");
}

int main(int argc, char **argv) {
    uint16_t vid = 0x04e8; /* default Samsung vendor */
    uint16_t pid = 0x6860; /* default to user's Galaxy PID as requested */
    /* parse args: optional -v and optional VID:PID */
    int argi = 1;
    while (argi < argc) {
        if (strcmp(argv[argi], "-v") == 0) {
            g_verbose = 1;
            argi++;
            continue;
        }
        if (strcmp(argv[argi], "-h") == 0 || strcmp(argv[argi], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        /* assume VID:PID */
        if (strchr(argv[argi], ':')) {
            unsigned int v,p;
            if (sscanf(argv[argi], "%x:%x", &v, &p) == 2) {
                vid = (uint16_t)v; pid = (uint16_t)p;
            } else {
                fprintf(stderr, "Invalid VID:PID format: %s\n", argv[argi]);
                return 1;
            }
            argi++;
            continue;
        }
        /* unknown */
        fprintf(stderr, "Unknown argument: %s\n", argv[argi]);
        print_usage(argv[0]);
        return 1;
    }

    /* also allow env var */
    char *envv = getenv("ADB_VERBOSE");
    if (envv && envv[0] == '1') g_verbose = 1;

    if (g_verbose) {
        fprintf(stderr, "Verbose mode enabled\n");
        fprintf(stderr, "Looking for device VID=0x%04x PID=0x%04x\n", vid, pid);
    }

    if (libusb_init(NULL) != 0) {
        fprintf(stderr, "libusb_init failed\n");
        return 1;
    }

    if (open_device_by_vidpid(vid, pid) != 0) {
        fprintf(stderr, "Device not found or cannot open (VID=0x%04x PID=0x%04x)\n", vid, pid);
        libusb_exit(NULL);
        return 1;
    }

    printf("Device opened, endpoints IN=0x%02x OUT=0x%02x\n", g_ep_in, g_ep_out);

    if (isatty(STDIN_FILENO)) {
        if (set_raw_terminal() != 0) {
            fprintf(stderr, "Warning: cannot set terminal raw mode\n");
        }
        atexit(restore_terminal);
    }

    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);

    if (adb_send_cnxn() != 0) {
        fprintf(stderr, "Failed to send CNXN\n");
        goto cleanup;
    }

    int rc = wait_for_initial_cnxn(15000); /* wait up to 15s for CNXN or AUTH */
    if (rc == -2) {
        fprintf(stderr, "ADB authorization required. Approve the host on the device and retry.\n");
        goto cleanup;
    } else if (rc != 0) {
        fprintf(stderr, "No CNXN received (timeout or error)\n");
        goto cleanup;
    }

    if (adb_send_open_shell(g_local_id) != 0) {
        fprintf(stderr, "Failed to send OPEN shell\n");
        goto cleanup;
    }

    if (pthread_create(&g_reader_thread, NULL, reader_loop, NULL) != 0) {
        fprintf(stderr, "Failed to create reader thread\n");
        goto cleanup;
    }

    int wait_ms = 0;
    while (g_remote_id == 0 && g_running && wait_ms < 5000) {
        usleep(100000);
        wait_ms += 100;
    }
    if (g_remote_id == 0) {
        fprintf(stderr, "Warning: remote stream id not yet established; continuing\n");
    } else {
        printf("Remote shell stream established: remote_id=%u\n", g_remote_id);
    }

    while (g_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        struct timeval tv = { 0, 200000 }; /* 200ms */
        int sel = select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv);
        if (sel < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (sel == 0) continue;
        if (FD_ISSET(STDIN_FILENO, &rfds)) {
            uint8_t buf[1024];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) {
                if (g_remote_id != 0) adb_send_clse(g_local_id, g_remote_id);
                break;
            }
            if (g_remote_id == 0) {
                adb_send_write(g_local_id, 0, buf, (uint32_t)n);
            } else {
                adb_send_write(g_local_id, g_remote_id, buf, (uint32_t)n);
            }
        }
    }

    g_running = 0;
    if (g_reader_thread) pthread_join(g_reader_thread, NULL);

cleanup:
    if (g_handle) {
        if (g_remote_id != 0) adb_send_clse(g_local_id, g_remote_id);
        if (g_iface_num >= 0) {
            libusb_release_interface(g_handle, g_iface_num);
            g_iface_num = -1;
        }
        libusb_close(g_handle);
        g_handle = NULL;
    }
    libusb_exit(NULL);
    restore_terminal();
    return 0;
}
