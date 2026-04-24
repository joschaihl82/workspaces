/*
 * adb_usb_shell_single.c
 *
 * Minimal ADB-over-USB shell client (single-file).
 * - Auto-connects to VID:PID 0x04e8:0x6860 by default.
 * - Auto-uses /home/josh/.android/adbkey and /home/josh/.android/adbkey.pub by default.
 * - Robust USB reads (handles partial header reads and timeouts).
 * - Chooses the interface that exposes bulk IN/OUT endpoints automatically.
 *
 * Limitations:
 * - Educational example, not a full adb replacement.
 * - Public key format handling is simplified (reads .pub and sends contents).
 * - Error handling and edge cases are simplified for clarity.
 *
 * Build:
 *   gcc -O2 -Wall -o adb_usb_shell_single adb_usb_shell_single.c \
 *       -lusb-1.0 -lcrypto -lutil -lz
 *
 * Run:
 *   sudo ./adb_usb_shell_single
 *   sudo ./adb_usb_shell_single <vid> <pid> [privkey_path] [pubkey_path]
 *
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <pty.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <endian.h>

#include <libusb-1.0/libusb.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <zlib.h> /* for crc32 */

#define ADB_VERSION 0x01000000
#define ADB_MAX_PAYLOAD 4096

/* ADB command constants */
#define A_CNXN 0x4e584e43u /* 'CNXN' */
#define A_AUTH 0x48545541u /* 'AUTH' */
#define A_OPEN 0x4e45504fu /* 'OPEN' */
#define A_OKAY 0x59414b4fu /* 'OKAY' */
#define A_CLSE 0x45534c43u /* 'CLSE' */
#define A_WRTE 0x45545257u /* 'WRTE' */

struct adb_msg {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_crc32;
    uint32_t magic;
} __attribute__((packed));

static uint32_t adb_magic(uint32_t cmd) { return cmd ^ 0xffffffffu; }

/* Globals for terminal restore */
static struct termios orig_term;
static int restore_term_needed = 0;
static int pty_master_fd = -1;

static void restore_terminal(void) {
    if (restore_term_needed) {
        tcsetattr(STDIN_FILENO, TCSANOW, &orig_term);
        restore_term_needed = 0;
    }
}

static void on_exit_signal(int sig) {
    (void)sig;
    restore_terminal();
    _exit(1);
}

/* Load RSA private key (PEM) */
static RSA *load_rsa_private(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    RSA *rsa = PEM_read_RSAPrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    return rsa;
}

/* Read public key file contents (adb expects the public key text, typically the .pub file) */
static unsigned char *read_pubkey_file(const char *path, size_t *out_len) {
    *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    unsigned char *buf = malloc((size_t)sz + 2);
    if (!buf) { fclose(f); return NULL; }
    size_t r = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (r == 0) { free(buf); return NULL; }
    /* Ensure newline and null terminator as adb expects "base64... user@host\n" */
    if (buf[r-1] != '\n') {
        buf[r] = '\n';
        buf[r+1] = '\0';
        *out_len = r + 1;
    } else {
        buf[r] = '\0';
        *out_len = r;
    }
    return buf;
}

/* Sign token with RSA (PKCS1 v1.5 SHA1) */
static int rsa_sign_token(RSA *rsa, const unsigned char *token, size_t token_len,
                          unsigned char **sig_out, size_t *sig_len) {
    if (!rsa || !token || !sig_out || !sig_len) return -1;
    unsigned char hash[SHA_DIGEST_LENGTH];
    if (!SHA1(token, token_len, hash)) return -1;
    unsigned char *sig = malloc(RSA_size(rsa));
    if (!sig) return -1;
    unsigned int slen = 0;
    if (RSA_sign(NID_sha1, hash, SHA_DIGEST_LENGTH, sig, &slen, rsa) != 1) {
        free(sig);
        return -1;
    }
    *sig_out = sig;
    *sig_len = slen;
    return 0;
}

/* Find an interface that has bulk IN and OUT endpoints and return interface number and endpoints */
static int find_and_claim_adb_interface(libusb_device_handle *h, uint8_t *ep_in, uint8_t *ep_out, int *iface_out) {
    libusb_device *dev = libusb_get_device(h);
    struct libusb_config_descriptor *cfg;
    int r = libusb_get_active_config_descriptor(dev, &cfg);
    if (r != 0) return r;
    int found = 0;
    for (int i = 0; i < cfg->bNumInterfaces && !found; ++i) {
        const struct libusb_interface *iface = &cfg->interface[i];
        for (int j = 0; j < iface->num_altsetting && !found; ++j) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[j];
            uint8_t in = 0, out = 0;
            for (int k = 0; k < alt->bNumEndpoints; ++k) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[k];
                if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK) {
                    if (ep->bEndpointAddress & LIBUSB_ENDPOINT_IN) in = ep->bEndpointAddress;
                    else out = ep->bEndpointAddress;
                }
            }
            if (in && out) {
                /* Try to claim this interface number */
                int ifnum = alt->bInterfaceNumber;
                if (libusb_kernel_driver_active(h, ifnum) == 1) {
                    libusb_detach_kernel_driver(h, ifnum);
                }
                if (libusb_claim_interface(h, ifnum) == 0) {
                    *ep_in = in;
                    *ep_out = out;
                    *iface_out = ifnum;
                    found = 1;
                    break;
                } else {
                    /* couldn't claim, continue searching */
                }
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return found ? 0 : -1;
}

/* Send adb packet (header + optional payload) */
static int usb_send_packet(libusb_device_handle *h, uint8_t ep_out,
                           uint32_t cmd, uint32_t arg0, uint32_t arg1,
                           const void *data, uint32_t data_len) {
    struct adb_msg hdr;
    hdr.command = cmd;
    hdr.arg0 = arg0;
    hdr.arg1 = arg1;
    hdr.data_length = data_len;
    hdr.data_crc32 = data_len ? (uint32_t)crc32(0L, data, data_len) : 0;
    hdr.magic = adb_magic(cmd);

    /* Send header (24 bytes) */
    int transferred;
    int r = libusb_bulk_transfer(h, ep_out, (unsigned char*)&hdr, sizeof(hdr), &transferred, 5000);
    if (r != 0) {
        fprintf(stderr, "usb_send_packet: header transfer error %d\n", r);
        return r;
    }
    if (transferred != (int)sizeof(hdr)) {
        fprintf(stderr, "usb_send_packet: header short write %d\n", transferred);
        return -1;
    }

    /* Send payload if present */
    if (data_len && data) {
        r = libusb_bulk_transfer(h, ep_out, (unsigned char*)data, data_len, &transferred, 10000);
        if (r != 0) {
            fprintf(stderr, "usb_send_packet: payload transfer error %d\n", r);
            return r;
        }
        if ((uint32_t)transferred != data_len) {
            fprintf(stderr, "usb_send_packet: payload short write %d/%u\n", transferred, data_len);
            return -1;
        }
    }
    return 0;
}

/* Robust usb_recv_packet: reads header in a loop, handles partial reads, explicit LE parsing */
static int usb_recv_packet(libusb_device_handle *h, uint8_t ep_in,
                           struct adb_msg *hdr_out, unsigned char **payload_out) {
    unsigned char hdr_buf[sizeof(struct adb_msg)];
    int total = 0;
    int transferred = 0;
    int r;

    /* Read header in a loop to handle short transfers */
    while (total < (int)sizeof(hdr_buf)) {
        r = libusb_bulk_transfer(h, ep_in, hdr_buf + total, sizeof(hdr_buf) - total, &transferred, 10000);
        if (r == LIBUSB_ERROR_TIMEOUT) {
            /* no data yet; caller should continue */
            return LIBUSB_ERROR_TIMEOUT;
        }
        if (r != 0) {
            fprintf(stderr, "libusb_bulk_transfer(header) error %d\n", r);
            return r;
        }
        total += transferred;
    }

    /* Parse little-endian fields explicitly */
    uint32_t cmd_le, arg0_le, arg1_le, len_le, crc_le, magic_le;
    memcpy(&cmd_le,  hdr_buf + 0, 4);
    memcpy(&arg0_le, hdr_buf + 4, 4);
    memcpy(&arg1_le, hdr_buf + 8, 4);
    memcpy(&len_le,  hdr_buf + 12,4);
    memcpy(&crc_le,  hdr_buf + 16,4);
    memcpy(&magic_le, hdr_buf + 20,4);

    hdr_out->command     = le32toh(cmd_le);
    hdr_out->arg0        = le32toh(arg0_le);
    hdr_out->arg1        = le32toh(arg1_le);
    hdr_out->data_length = le32toh(len_le);
    hdr_out->data_crc32  = le32toh(crc_le);
    hdr_out->magic       = le32toh(magic_le);

    fprintf(stderr, "RECV HDR cmd=0x%08x arg0=%u arg1=%u len=%u crc=0x%08x magic=0x%08x\n",
            hdr_out->command, hdr_out->arg0, hdr_out->arg1,
            hdr_out->data_length, hdr_out->data_crc32, hdr_out->magic);

    /* Validate magic */
    if (hdr_out->magic != (hdr_out->command ^ 0xffffffffu)) {
        fprintf(stderr, "Bad magic: got 0x%08x expected 0x%08x\n",
                hdr_out->magic, hdr_out->command ^ 0xffffffffu);
        return -1;
    }

    /* Read payload if present */
    if (hdr_out->data_length) {
        uint32_t to_read = hdr_out->data_length;
        if (to_read > 10 * 1024 * 1024) { /* sanity cap */
            fprintf(stderr, "Payload too large: %u\n", to_read);
            return -1;
        }
        unsigned char *buf = malloc(to_read + 1);
        if (!buf) return -1;
        uint32_t read_total = 0;
        while (read_total < to_read) {
            int chunk;
            r = libusb_bulk_transfer(h, ep_in, buf + read_total, to_read - read_total, &chunk, 10000);
            if (r == LIBUSB_ERROR_TIMEOUT) {
                /* try again */
                continue;
            }
            if (r != 0) {
                free(buf);
                fprintf(stderr, "libusb_bulk_transfer(payload) error %d\n", r);
                return r;
            }
            read_total += chunk;
        }
        buf[to_read] = '\0';
        uint32_t crc = (uint32_t)crc32(0L, buf, to_read);
        if (crc != hdr_out->data_crc32) {
            fprintf(stderr, "CRC mismatch: got 0x%08x expected 0x%08x\n", crc, hdr_out->data_crc32);
            free(buf);
            return -1;
        }
        *payload_out = buf;
    } else {
        *payload_out = NULL;
    }
    return 0;
}

/* Set terminal raw mode */
static int set_terminal_raw(void) {
    if (tcgetattr(STDIN_FILENO, &orig_term) == -1) return -1;
    struct termios raw = orig_term;
    cfmakeraw(&raw);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == -1) return -1;
    restore_term_needed = 1;
    return 0;
}

/* Fallback: send stty rows/cols into shell (simple resize) */
static void send_window_size_via_shell(int master_fd) {
    struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == -1) return;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "stty rows %d cols %d\n", ws.ws_row, ws.ws_col);
    write(master_fd, cmd, strlen(cmd));
}

int main(int argc, char **argv) {
    /* Defaults */
    uint16_t default_vid = 0x04e8;
    uint16_t default_pid = 0x6860;
    uint16_t vid = default_vid;
    uint16_t pid = default_pid;
    const char *default_priv = "/home/josh/.android/adbkey";
    const char *default_pub  = "/home/josh/.android/adbkey.pub";
    const char *privkey_path = default_priv;
    const char *pubkey_path  = default_pub;

    if (argc >= 3) {
        vid = (uint16_t)strtol(argv[1], NULL, 0);
        pid = (uint16_t)strtol(argv[2], NULL, 0);
        if (argc >= 4) privkey_path = argv[3];
        if (argc >= 5) pubkey_path = argv[4];
    } else if (argc == 2) {
        /* single arg -> treat as privkey path */
        privkey_path = argv[1];
    }

    OpenSSL_add_all_algorithms();
    ERR_load_crypto_strings();

    RSA *rsa = load_rsa_private(privkey_path);
    if (!rsa) {
        fprintf(stderr, "Warning: RSA key not loaded from %s; auth may require manual approval.\n", privkey_path);
    }

    unsigned char *pubkey_buf = NULL;
    size_t pubkey_len = 0;
    pubkey_buf = read_pubkey_file(pubkey_path, &pubkey_len);
    if (!pubkey_buf) {
        fprintf(stderr, "Warning: public key file not found or unreadable at %s\n", pubkey_path);
    }

    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) != 0) {
        fprintf(stderr, "libusb_init failed\n");
        return 1;
    }
    libusb_set_debug(ctx, 3);

    libusb_device_handle *handle = libusb_open_device_with_vid_pid(ctx, vid, pid);
    if (!handle) {
        fprintf(stderr, "Device %04x:%04x not found\n", vid, pid);
        libusb_exit(ctx);
        return 1;
    }

    uint8_t ep_in = 0, ep_out = 0;
    int iface = -1;
    if (find_and_claim_adb_interface(handle, &ep_in, &ep_out, &iface) != 0) {
        fprintf(stderr, "Failed to find/claim an interface with bulk endpoints\n");
        libusb_close(handle);
        libusb_exit(ctx);
        return 1;
    }
    fprintf(stderr, "Connected to device %04x:%04x — interface=%d endpoints IN=0x%02x OUT=0x%02x\n",
            vid, pid, iface, ep_in, ep_out);

    /* Send CNXN */
    char system_identity[256];
    snprintf(system_identity, sizeof(system_identity), "host::%s", "adb_usb_shell_single");
    if (usb_send_packet(handle, ep_out, A_CNXN, ADB_VERSION, 4096, system_identity, (uint32_t)strlen(system_identity)) != 0) {
        fprintf(stderr, "Failed to send CNXN\n");
        goto cleanup;
    }

    struct adb_msg hdr;
    unsigned char *payload = NULL;

    /* Wait for initial packet (CNXN or AUTH). Use loop to tolerate timeouts. */
    int initial_ok = 0;
    for (int tries = 0; tries < 30 && !initial_ok; ++tries) {
        int r = usb_recv_packet(handle, ep_in, &hdr, &payload);
        if (r == LIBUSB_ERROR_TIMEOUT) {
            /* keep waiting */
            usleep(100000);
            continue;
        }
        if (r != 0) {
            fprintf(stderr, "Failed to receive initial packet (err=%d)\n", r);
            goto cleanup;
        }

        if (hdr.command == A_AUTH) {
            uint32_t auth_type = hdr.arg0;
            if (auth_type == 1) { /* AUTH_TOKEN */
                if (rsa) {
                    unsigned char *sig = NULL;
                    size_t siglen = 0;
                    if (rsa_sign_token(rsa, payload, hdr.data_length, &sig, &siglen) == 0) {
                        if (usb_send_packet(handle, ep_out, A_AUTH, 2 /* SIGNATURE */, 0, sig, (uint32_t)siglen) != 0) {
                            free(sig); free(payload); goto cleanup;
                        }
                        free(sig);
                        free(payload); payload = NULL;
                        /* wait for next packet */
                        continue;
                    } else {
                        fprintf(stderr, "RSA sign failed\n");
                        free(payload); goto cleanup;
                    }
                } else {
                    fprintf(stderr, "No RSA key available; cannot sign token. Exiting.\n");
                    free(payload); goto cleanup;
                }
            } else if (auth_type == 3) {
                /* Device requested public key; send contents of .pub file if available */
                if (pubkey_buf && pubkey_len > 0) {
                    if (usb_send_packet(handle, ep_out, A_AUTH, 3 /* RSAPUBLICKEY */, 0, pubkey_buf, (uint32_t)pubkey_len) != 0) {
                        fprintf(stderr, "Failed to send public key\n");
                        free(payload); goto cleanup;
                    }
                    free(payload); payload = NULL;
                    /* wait for next packet */
                    continue;
                } else {
                    fprintf(stderr, "Public key requested but not available at %s\n", pubkey_path);
                    free(payload); goto cleanup;
                }
            } else {
                fprintf(stderr, "Unhandled AUTH type %u\n", auth_type);
                free(payload); goto cleanup;
            }
        } else if (hdr.command == A_CNXN) {
            fprintf(stderr, "ADB CNXN established: %.*s\n", (int)hdr.data_length, payload ? (char*)payload : "(no payload)");
            free(payload); payload = NULL;
            initial_ok = 1;
            break;
        } else {
            fprintf(stderr, "Unexpected initial command 0x%08x\n", hdr.command);
            if (payload) { free(payload); payload = NULL; }
            /* try again */
        }
    }

    if (!initial_ok) {
        fprintf(stderr, "Timed out waiting for CNXN\n");
        goto cleanup;
    }

    /* Create local PTY */
    pid_t child;
    struct winsize ws;
    ioctl(STDIN_FILENO, TIOCGWINSZ, &ws);
    child = forkpty(&pty_master_fd, NULL, NULL, &ws);
    if (child < 0) { perror("forkpty"); goto cleanup; }
    if (child == 0) {
        execlp("sh", "sh", NULL);
        _exit(1);
    }

    if (set_terminal_raw() != 0) fprintf(stderr, "Warning: failed to set terminal raw mode\n");
    atexit(restore_terminal);
    signal(SIGINT, on_exit_signal);
    signal(SIGTERM, on_exit_signal);
    signal(SIGWINCH, SIG_IGN);

    uint32_t local_id = 1;
    const char *remote_name = "shell:";
    if (usb_send_packet(handle, ep_out, A_OPEN, local_id, 0, remote_name, (uint32_t)strlen(remote_name)) != 0) {
        fprintf(stderr, "Failed to send OPEN shell\n");
        goto cleanup;
    }

    uint32_t remote_id = 0;
    int running = 1;
    struct pollfd fds[1];
    fds[0].fd = pty_master_fd; fds[0].events = POLLIN;

    while (running) {
        /* 1) Try to read any incoming USB packet (non-fatal timeout) */
        struct adb_msg in_hdr;
        unsigned char *in_payload = NULL;
        int r = usb_recv_packet(handle, ep_in, &in_hdr, &in_payload);
        if (r == 0) {
            if (in_hdr.command == A_OKAY) {
                remote_id = in_hdr.arg0;
            } else if (in_hdr.command == A_WRTE) {
                if (in_payload && in_hdr.data_length) write(pty_master_fd, in_payload, in_hdr.data_length);
                /* ack */
                usb_send_packet(handle, ep_out, A_OKAY, local_id, in_hdr.arg0, NULL, 0);
            } else if (in_hdr.command == A_CLSE) {
                running = 0;
            } else if (in_hdr.command == A_OPEN) {
                remote_id = in_hdr.arg0;
                usb_send_packet(handle, ep_out, A_OKAY, local_id, remote_id, NULL, 0);
            } else {
                fprintf(stderr, "Unhandled incoming cmd 0x%08x\n", in_hdr.command);
            }
            if (in_payload) { free(in_payload); in_payload = NULL; }
        } else if (r == LIBUSB_ERROR_TIMEOUT) {
            /* no packet this iteration */
        } else {
            /* non-timeout error: log and continue (could be transient) */
            fprintf(stderr, "usb_recv_packet error %d (continuing)\n", r);
        }

        /* 2) Poll PTY for input (short timeout) */
        int poll_timeout = 50;
        int p = poll(fds, 1, poll_timeout);
        if (p > 0 && (fds[0].revents & POLLIN)) {
            char buf[4096];
            ssize_t n = read(pty_master_fd, buf, sizeof(buf));
            if (n > 0) {
                if (remote_id != 0) {
                    usb_send_packet(handle, ep_out, A_WRTE, local_id, remote_id, buf, (uint32_t)n);
                }
            } else if (n == 0) {
                running = 0;
            }
        }
    }

    fprintf(stderr, "Session ended\n");

cleanup:
    if (pty_master_fd >= 0) close(pty_master_fd);
    restore_terminal();
    if (handle) {
        if (iface >= 0) libusb_release_interface(handle, iface);
        libusb_close(handle);
    }
    libusb_exit(ctx);
    if (rsa) RSA_free(rsa);
    if (pubkey_buf) free(pubkey_buf);
    ERR_free_strings();
    return 0;
}
