/*
 * adbshell_amalgamated_fixed.c
 *
 * Single-file ADB-over-USB interactive shell with applied fixes:
 *  - Avoids invoking adb client (no tcp:5037 attempts)
 *  - Safe process-killing (never kills self; exact name matching)
 *  - Signal logger to capture unexpected SIGTERM/SIGINT with backtrace
 *  - Robust libusb ADB handshake and debug logging for header/payload
 *  - Added fixes for LIBUSB_ERROR_IO: clear endpoint halts, set altsetting,
 *    and retry logic on pipe/io errors.
 *
 * Build:
 *   gcc -O2 -Wall -o adbshell_amalgamated_fixed adbshell_amalgamated_fixed.c \
 *       -lusb-1.0 -lcrypto -lutil -lz
 *
 * Run:
 *   sudo ./adbshell_amalgamated_fixed
 *
 * Notes:
 *  - This program stops/kills some host processes (ModemManager, gvfsd-mtp, adb/adbd).
 *  - Use with care and understand the effects on your system.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <endian.h>
#include <poll.h>
#include <dirent.h>
#include <sys/wait.h>
#include <execinfo.h>

#include <libusb-1.0/libusb.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/err.h>
#include <zlib.h>

/* Target device VID:PID */
#define TARGET_VID 0x04e8
#define TARGET_PID 0x6860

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

/* Terminal restore globals */
static struct termios orig_term;
static int restore_term_needed = 0;

/* Forward declarations */
static void stop_interfering_processes(void);
static EVP_PKEY *load_private_key(const char *path);
static unsigned char *read_pubkey_file(const char *path, size_t *out_len);
static int evp_sign_token(EVP_PKEY *pkey, const unsigned char *token, size_t token_len,
                          unsigned char **sig_out, size_t *sig_len);
static libusb_device_handle *open_by_vidpid(libusb_context *ctx, uint16_t vid, uint16_t pid, int *out_bus, int *out_addr);
static int choose_and_claim_adb_interface(libusb_device_handle *h, uint8_t *ep_in, uint8_t *ep_out, int *iface_out);
static int usb_send_packet(libusb_device_handle *h, uint8_t ep_out,
                           uint32_t cmd, uint32_t arg0, uint32_t arg1,
                           const void *data, uint32_t data_len);
static int usb_recv_packet(libusb_device_handle *h, uint8_t ep_in,
                           struct adb_msg *hdr_out, unsigned char **payload_out);
static int set_terminal_raw(void);
static void restore_terminal(void);

/* ------------------ Utility / process-stopping helpers ------------------ */

static int run_command_and_wait(char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) == -1) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static void terminate_pid_graceful(pid_t pid) {
    if (pid <= 1) return;
    if (kill(pid, SIGTERM) == 0) {
        for (int i = 0; i < 5; ++i) {
            if (kill(pid, 0) == -1 && errno == ESRCH) return;
            usleep(100000);
        }
    }
    if (kill(pid, 0) == 0) kill(pid, SIGKILL);
}

/* Safe process name matching: prefer exact /proc/<pid>/comm match.
 * If that fails, check /proc/<pid>/cmdline for an exact basename match
 * or a tokenized match, but never match substrings blindly.
 */
static int proc_name_matches(pid_t pid, const char *name) {
    char path[256], buf[512];
    FILE *f;

    /* 1) Try exact comm match */
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    f = fopen(path, "r");
    if (f) {
        if (fgets(buf, sizeof(buf), f)) {
            char *nl = strchr(buf, '\n'); if (nl) *nl = '\0';
            if (strcmp(buf, name) == 0) { fclose(f); return 1; }
        }
        fclose(f);
    }

    /* 2) Try cmdline: tokenized match against argv[0] basename */
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    f = fopen(path, "r");
    if (!f) return 0;
    size_t r = fread(buf, 1, sizeof(buf)-1, f);
    fclose(f);
    if (r == 0) return 0;
    buf[r] = '\0';

    /* cmdline is NUL-separated argv; argv[0] is at start */
    char *argv0 = buf;
    /* extract basename of argv0 */
    char *base = strrchr(argv0, '/');
    if (base) base++; else base = argv0;

    if (strcmp(base, name) == 0) return 1;

    /* Also check other argv tokens for exact match (rare) */
    char *p = argv0;
    while (p < buf + r) {
        size_t len = strlen(p);
        if (len == 0) break;
        if (strcmp(p, name) == 0) return 1;
        p += len + 1;
    }

    return 0;
}

/* Kill processes by name but never kill ourselves. Use safe matching above. */
static void kill_processes_by_name(const char *names[]) {
    pid_t self = getpid();
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_type != DT_DIR) continue;
        char *endptr; long pid_l = strtol(ent->d_name, &endptr, 10);
        if (*endptr != '\0') continue;
        pid_t pid = (pid_t)pid_l;
        if (pid <= 1 || pid == self) continue; /* never touch init or self */

        for (const char **p = names; *p != NULL; ++p) {
            if (proc_name_matches(pid, *p)) {
                terminate_pid_graceful(pid);
                break;
            }
        }
    }
    closedir(d);
}

static void stop_interfering_processes(void) {
    fprintf(stderr, "[KILL] Stopping interfering services/processes...\n");
    char *stop_mm[] = { "systemctl", "stop", "ModemManager", NULL };
    if (access("/bin/systemctl", X_OK) == 0 || access("/usr/bin/systemctl", X_OK) == 0) {
        run_command_and_wait(stop_mm);
    }

    const char *to_kill[] = {
        "gvfsd-mtp", "gvfs-mtp-volume-monitor", "gvfsd", "gvfsd-fuse",
        "simple-mtpfs", "mtpfs", "go-mtpfs", "jmtpfs", NULL
    };
    kill_processes_by_name(to_kill);

    const char *adb_names[] = { "adb", "adbd", NULL };
    kill_processes_by_name(adb_names);

    usleep(300000);
    fprintf(stderr, "[KILL] Done.\n");
}

/* ------------------ ADB crypto helpers ------------------ */

static EVP_PKEY *load_private_key(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    EVP_PKEY *pkey = PEM_read_PrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    return pkey;
}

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
    if (buf[r-1] != '\n') { buf[r] = '\n'; buf[r+1] = '\0'; *out_len = r + 1; }
    else { buf[r] = '\0'; *out_len = r; }
    return buf;
}

static int evp_sign_token(EVP_PKEY *pkey, const unsigned char *token, size_t token_len,
                          unsigned char **sig_out, size_t *sig_len) {
    if (!pkey || !token || !sig_out || !sig_len) return -1;
    int rc = -1;
    EVP_MD_CTX *mdctx = EVP_MD_CTX_new();
    if (!mdctx) return -1;
    if (EVP_DigestSignInit(mdctx, NULL, EVP_sha1(), NULL, pkey) != 1) goto done;
    if (EVP_DigestSignUpdate(mdctx, token, token_len) != 1) goto done;
    size_t slen = 0;
    if (EVP_DigestSignFinal(mdctx, NULL, &slen) != 1) goto done;
    unsigned char *sig = malloc(slen);
    if (!sig) goto done;
    if (EVP_DigestSignFinal(mdctx, sig, &slen) != 1) { free(sig); goto done; }
    *sig_out = sig; *sig_len = slen; rc = 0;
done:
    EVP_MD_CTX_free(mdctx);
    return rc;
}

/* ------------------ libusb helpers ------------------ */

static libusb_device_handle *open_by_vidpid(libusb_context *ctx, uint16_t vid, uint16_t pid, int *out_bus, int *out_addr) {
    libusb_device_handle *h = libusb_open_device_with_vid_pid(ctx, vid, pid);
    if (!h) return NULL;
    libusb_device *dev = libusb_get_device(h);
    if (out_bus) *out_bus = libusb_get_bus_number(dev);
    if (out_addr) *out_addr = libusb_get_device_address(dev);
    return h;
}

/* Try to detach kernel driver (retries), reset device if needed, then claim */
static int try_claim_interface(libusb_device_handle *h, int ifnum) {
    int r, tries = 0;
    while (tries < 5) {
        if (libusb_kernel_driver_active(h, ifnum) == 1) {
            fprintf(stderr, "[DEBUG] Detaching kernel driver from interface %d (attempt %d)...\n", ifnum, tries+1);
            r = libusb_detach_kernel_driver(h, ifnum);
            if (r == 0) break;
            fprintf(stderr, "[DEBUG] detach returned %d (%s)\n", r, libusb_error_name(r));
        } else break;
        tries++; usleep(200000);
    }
    fprintf(stderr, "[DEBUG] Claiming interface %d...\n", ifnum);
    r = libusb_claim_interface(h, ifnum);
    if (r == 0) return 0;
    fprintf(stderr, "[DEBUG] Claim failed (%d). Resetting device and retrying...\n", r);
    libusb_reset_device(h);
    usleep(500000);
    tries = 0;
    while (tries < 5) {
        if (libusb_kernel_driver_active(h, ifnum) == 1) libusb_detach_kernel_driver(h, ifnum);
        else break;
        tries++; usleep(200000);
    }
    r = libusb_claim_interface(h, ifnum);
    if (r == 0) return 0;
    fprintf(stderr, "[DEBUG] Final claim attempt failed: %d (%s)\n", r, libusb_error_name(r));
    return r;
}

/* Choose interface: prefer vendor-specific (0xff) else any bulk pair */
static int choose_and_claim_adb_interface(libusb_device_handle *h, uint8_t *ep_in, uint8_t *ep_out, int *iface_out) {
    libusb_device *dev = libusb_get_device(h);
    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(dev, &cfg) != 0) return -1;
    int found = 0, fallback_found = 0;
    uint8_t fb_in = 0, fb_out = 0; int fb_iface = -1;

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
            if (in && out && alt->bInterfaceClass == 0xff) {
                int ifnum = alt->bInterfaceNumber;
                if (try_claim_interface(h, ifnum) == 0) {
                    /* ensure altsetting is set to this alt->bAlternateSetting */
                    if (libusb_set_interface_alt_setting(h, ifnum, alt->bAlternateSetting) != 0) {
                        /* not fatal, but log */
                        fprintf(stderr, "[DEBUG] set_interface_alt_setting failed for iface %d alt %d\n", ifnum, alt->bAlternateSetting);
                    }
                    *ep_in = in; *ep_out = out; *iface_out = ifnum; found = 1; break;
                }
            }
            if (!fallback_found && in && out) { fb_in = in; fb_out = out; fb_iface = alt->bInterfaceNumber; fallback_found = 1; }
        }
    }
    if (!found && fallback_found) {
        if (try_claim_interface(h, fb_iface) == 0) {
            if (libusb_set_interface_alt_setting(h, fb_iface, 0) != 0) {
                fprintf(stderr, "[DEBUG] set_interface_alt_setting failed for fallback iface %d alt 0\n", fb_iface);
            }
            *ep_in = fb_in; *ep_out = fb_out; *iface_out = fb_iface; found = 1;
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
    hdr.command = cmd; hdr.arg0 = arg0; hdr.arg1 = arg1;
    hdr.data_length = data_len;
    hdr.data_crc32 = data_len ? (uint32_t)crc32(0L, data, data_len) : 0;
    hdr.magic = adb_magic(cmd);
    int transferred, r;
    r = libusb_bulk_transfer(h, ep_out, (unsigned char*)&hdr, sizeof(hdr), &transferred, 5000);
    if (r != 0) {
        /* If pipe/stall, try clearing halt and retry once */
        if (r == LIBUSB_ERROR_PIPE || r == LIBUSB_ERROR_IO) {
            libusb_clear_halt(h, ep_out);
            r = libusb_bulk_transfer(h, ep_out, (unsigned char*)&hdr, sizeof(hdr), &transferred, 5000);
        }
    }
    if (r != 0) return r;
    if (transferred != (int)sizeof(hdr)) return -1;
    if (data_len && data) {
        r = libusb_bulk_transfer(h, ep_out, (unsigned char*)data, data_len, &transferred, 20000);
        if (r != 0) {
            if (r == LIBUSB_ERROR_PIPE || r == LIBUSB_ERROR_IO) {
                libusb_clear_halt(h, ep_out);
                r = libusb_bulk_transfer(h, ep_out, (unsigned char*)data, data_len, &transferred, 20000);
            }
        }
        if (r != 0) return r;
        if ((uint32_t)transferred != data_len) return -1;
    }
    return 0;
}

/* Debugging usb_recv_packet: prints header bytes and libusb errors.
 * On PIPE/IO errors it clears halt and retries once.
 */
static int usb_recv_packet(libusb_device_handle *h, uint8_t ep_in,
                           struct adb_msg *hdr_out, unsigned char **payload_out) {
    unsigned char hdr_buf[sizeof(struct adb_msg)];
    int total = 0, transferred = 0, r;
    int attempts = 0;

read_header:
    total = 0;
    while (total < (int)sizeof(hdr_buf)) {
        r = libusb_bulk_transfer(h, ep_in, hdr_buf + total, sizeof(hdr_buf) - total, &transferred, 30000);
        if (r == LIBUSB_ERROR_TIMEOUT) return LIBUSB_ERROR_TIMEOUT;
        if (r != 0) {
            fprintf(stderr, "[USB-DEBUG] bulk_transfer header err=%d (%s) transferred=%d total=%d\n",
                    r, libusb_error_name(r), transferred, total);
            if ((r == LIBUSB_ERROR_PIPE || r == LIBUSB_ERROR_IO) && attempts == 0) {
                attempts++;
                fprintf(stderr, "[USB-DEBUG] clearing halt on IN endpoint 0x%02x and retrying header read\n", ep_in);
                libusb_clear_halt(h, ep_in);
                usleep(100000);
                goto read_header;
            }
            return r;
        }
        if (transferred <= 0) { fprintf(stderr, "[USB-DEBUG] bulk_transfer returned 0 bytes\n"); return -1; }
        total += transferred;
    }

    fprintf(stderr, "[USB-DEBUG] header hex:");
    for (int i = 0; i < (int)sizeof(hdr_buf); ++i) fprintf(stderr, " %02x", hdr_buf[i]);
    fprintf(stderr, "\n[USB-DEBUG] header ascii:");
    for (int i = 0; i < 4; ++i) {
        unsigned char c = hdr_buf[i];
        fprintf(stderr, "%c", (c >= 32 && c < 127) ? c : '.');
    }
    fprintf(stderr, "\n");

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

    if (hdr_out->magic != (hdr_out->command ^ 0xffffffffu)) {
        fprintf(stderr, "[USB-DEBUG] magic mismatch: cmd=0x%08x magic=0x%08x expected=0x%08x\n",
                hdr_out->command, hdr_out->magic, (hdr_out->command ^ 0xffffffffu));
        return -1;
    }

    if (hdr_out->data_length) {
        uint32_t to_read = hdr_out->data_length;
        if (to_read > 50*1024*1024) { fprintf(stderr, "[USB-DEBUG] payload too large %u\n", to_read); return -1; }
        unsigned char *buf = malloc(to_read + 1);
        if (!buf) return -1;
        uint32_t read_total = 0;
        attempts = 0;
read_payload:
        while (read_total < to_read) {
            int chunk;
            r = libusb_bulk_transfer(h, ep_in, buf + read_total, to_read - read_total, &chunk, 30000);
            if (r == LIBUSB_ERROR_TIMEOUT) continue;
            if (r != 0) {
                fprintf(stderr, "[USB-DEBUG] bulk_transfer payload err=%d (%s) read_total=%u\n", r, libusb_error_name(r), read_total);
                if ((r == LIBUSB_ERROR_PIPE || r == LIBUSB_ERROR_IO) && attempts == 0) {
                    attempts++;
                    fprintf(stderr, "[USB-DEBUG] clearing halt on IN endpoint 0x%02x and retrying payload read\n", ep_in);
                    libusb_clear_halt(h, ep_in);
                    usleep(100000);
                    read_total = 0;
                    goto read_payload;
                }
                free(buf);
                return r;
            }
            if (chunk <= 0) { fprintf(stderr, "[USB-DEBUG] payload chunk 0\n"); free(buf); return -1; }
            read_total += chunk;
        }
        buf[to_read] = '\0';
        uint32_t crc = (uint32_t)crc32(0L, buf, to_read);
        if (crc != hdr_out->data_crc32) {
            fprintf(stderr, "[USB-DEBUG] CRC mismatch: got=0x%08x hdr=0x%08x\n", crc, hdr_out->data_crc32);
            free(buf);
            return -1;
        }
        *payload_out = buf;
    } else {
        *payload_out = NULL;
    }
    return 0;
}

/* ------------------ Terminal helpers and signal logging ------------------ */

static void restore_terminal(void) {
    if (restore_term_needed) {
        tcsetattr(STDIN_FILENO, TCSANOW, &orig_term);
        restore_term_needed = 0;
    }
}

static void handle_exit_simple(int sig) {
    (void)sig;
    restore_terminal();
    fprintf(stderr, "\n[INFO] exiting...\n");
    _exit(0);
}

/* Signal logger prints pid/ppid and backtrace then exits with 128+sig */
static void sig_logger(int sig) {
    pid_t pid = getpid();
    pid_t ppid = getppid();
    fprintf(stderr, "[SIGNAL] Received signal %d (pid=%d ppid=%d)\n", sig, pid, ppid);
    void *bt[32];
    int n = backtrace(bt, 32);
    backtrace_symbols_fd(bt, n, STDERR_FILENO);
    restore_terminal();
    _exit(128 + sig);
}

static void install_signal_logger(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_logger;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
}

/* Set stdin to raw mode (no echo, raw input) */
static int set_terminal_raw(void) {
    if (!isatty(STDIN_FILENO)) return 0;
    if (tcgetattr(STDIN_FILENO, &orig_term) == -1) return -1;
    struct termios raw = orig_term;
    cfmakeraw(&raw);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == -1) return -1;
    restore_term_needed = 1;
    return 0;
}

/* ------------------ Main flow ------------------ */

int main(void) {
    const char *privkey = "/home/josh/.android/adbkey";
    const char *pubkey  = "/home/josh/.android/adbkey.pub";

    /* Install signal logger early so we capture unexpected SIGTERM */
    install_signal_logger();

    /* 1) Stop interfering processes */
    stop_interfering_processes();

    /* 2) Load keys */
    OpenSSL_add_all_algorithms();
    ERR_load_crypto_strings();
    EVP_PKEY *pkey = load_private_key(privkey);
    if (!pkey) fprintf(stderr, "[WARN] Private key not loaded from %s\n", privkey);
    size_t pub_len = 0;
    unsigned char *pub_buf = read_pubkey_file(pubkey, &pub_len);
    if (!pub_buf) fprintf(stderr, "[WARN] Public key not loaded from %s\n", pubkey);

    /* 3) Init libusb and open device by VID:PID */
    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) != 0) { fprintf(stderr, "libusb_init failed\n"); return 1; }
    libusb_set_debug(ctx, 3);
    int found_bus = 0, found_dev = 0;
    fprintf(stderr, "[DEBUG] Opening device by VID:PID %04x:%04x (this may block)...\n", TARGET_VID, TARGET_PID);
    libusb_device_handle *handle = open_by_vidpid(ctx, TARGET_VID, TARGET_PID, &found_bus, &found_dev);
    if (!handle) { fprintf(stderr, "Device %04x:%04x not found\n", TARGET_VID, TARGET_PID); libusb_exit(ctx); return 1; }
    fprintf(stderr, "[DEBUG] Opened device (bus %d dev %d)\n", found_bus, found_dev);

    /* 4) Claim interface (prefer vendor-specific) */
    uint8_t ep_in = 0, ep_out = 0; int iface = -1;
    if (choose_and_claim_adb_interface(handle, &ep_in, &ep_out, &iface) != 0) {
        fprintf(stderr, "Failed to claim any bulk interface\n");
        libusb_close(handle); libusb_exit(ctx); return 1;
    }
    fprintf(stderr, "[DEBUG] Using interface %d IN=0x%02x OUT=0x%02x\n", iface, ep_in, ep_out);

    /* Clear any endpoint halts before starting handshake */
    libusb_clear_halt(handle, ep_in);
    libusb_clear_halt(handle, ep_out);

    fprintf(stderr, "[INFO] pkey %s, pubkey %s\n",
            pkey ? "loaded" : "missing", pub_buf ? "loaded" : "missing");

    /* 5) Send CNXN */
    char identity[128];
    snprintf(identity, sizeof(identity), "host::adbshell_amalgamated_fixed");
    if (usb_send_packet(handle, ep_out, A_CNXN, 0x01000000, 4096, identity, (uint32_t)strlen(identity)) != 0) {
        fprintf(stderr, "Failed to send CNXN\n"); goto cleanup;
    }

    /* 6) Wait for AUTH/CNXN and handle auth */
    struct adb_msg hdr; unsigned char *payload = NULL;
    int connected = 0;
    fprintf(stderr, "[DEBUG] Waiting for CNXN/AUTH (up to several seconds)...\n");
    for (int tries = 0; tries < 60 && !connected; ++tries) {
        int r = usb_recv_packet(handle, ep_in, &hdr, &payload);
        if (r == LIBUSB_ERROR_TIMEOUT) { usleep(100000); continue; }
        if (r != 0) { fprintf(stderr, "recv initial err %d\n", r); goto cleanup; }
        if (hdr.command == A_AUTH) {
            uint32_t t = hdr.arg0;
            if (t == 1) { /* token */
                if (!pkey) { fprintf(stderr, "No private key to sign token\n"); free(payload); goto cleanup; }
                unsigned char *sig = NULL; size_t siglen = 0;
                if (evp_sign_token(pkey, payload, hdr.data_length, &sig, &siglen) != 0) { fprintf(stderr, "EVP sign failed\n"); free(payload); goto cleanup; }
                if (usb_send_packet(handle, ep_out, A_AUTH, 2, 0, sig, (uint32_t)siglen) != 0) { free(sig); free(payload); goto cleanup; }
                free(sig); free(payload); payload = NULL;
                continue;
            } else if (t == 3) { /* request public key */
                if (!pub_buf) { fprintf(stderr, "Device requested public key but none available\n"); free(payload); goto cleanup; }
                if (usb_send_packet(handle, ep_out, A_AUTH, 3, 0, pub_buf, (uint32_t)pub_len) != 0) { free(payload); goto cleanup; }
                free(payload); payload = NULL;
                continue;
            } else {
                fprintf(stderr, "Unhandled AUTH type %u\n", t); free(payload); goto cleanup;
            }
        } else if (hdr.command == A_CNXN) {
            fprintf(stderr, "ADB CNXN established\n");
            free(payload); payload = NULL;
            connected = 1; break;
        } else {
            fprintf(stderr, "Unexpected initial cmd 0x%08x\n", hdr.command);
            if (payload) { free(payload); payload = NULL; }
        }
    }
    if (!connected) { fprintf(stderr, "Timed out waiting for CNXN\n"); goto cleanup; }

    /* 7: open shell stream */
    uint32_t local_id = 1;
    const char *remote = "shell:";
    if (usb_send_packet(handle, ep_out, A_OPEN, local_id, 0, remote, (uint32_t)strlen(remote)) != 0) {
        fprintf(stderr, "Failed to send OPEN\n"); goto cleanup;
    }

    uint32_t remote_id = 0;
    int shell_ready = 0;

    /* 8: enter raw mode for interactive feel */
    if (set_terminal_raw() != 0) fprintf(stderr, "[WARN] failed to set terminal raw\n");
    atexit(restore_terminal);
    signal(SIGINT, handle_exit_simple);

    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    fprintf(stderr, "[ready] connected to android shell\r\n");

    while (1) {
        /* check usb for incoming data (device -> screen) */
        struct adb_msg in_hdr;
        unsigned char *in_payload = NULL;
        int r = usb_recv_packet(handle, ep_in, &in_hdr, &in_payload);

        if (r == 0) {
            if (in_hdr.command == A_OKAY) {
                /* arg0 is remote id for OKAY from device */
                remote_id = in_hdr.arg0;
                shell_ready = 1;
            } else if (in_hdr.command == A_WRTE) {
                if (in_payload) {
                    ssize_t w = write(STDOUT_FILENO, in_payload, in_hdr.data_length);
                    (void)w;
                    /* acknowledge write */
                    usb_send_packet(handle, ep_out, A_OKAY, local_id, in_hdr.arg0, NULL, 0);
                }
            } else if (in_hdr.command == A_CLSE) {
                break;
            } else if (in_hdr.command == A_OPEN) {
                /* device opened a stream to us; record remote id and ack */
                remote_id = in_hdr.arg0;
                usb_send_packet(handle, ep_out, A_OKAY, local_id, remote_id, NULL, 0);
                shell_ready = 1;
            }
            if (in_payload) free(in_payload);
        } else if (r != LIBUSB_ERROR_TIMEOUT) {
            /* non-timeout error: print debug and continue */
            fprintf(stderr, "[DEBUG] usb_recv_packet returned %d\n", r);
        }

        /* check stdin for outgoing data (keyboard -> device) */
        if (shell_ready && poll(fds, 1, 5) > 0) {
            if (fds[0].revents & POLLIN) {
                char buf[1024];
                ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
                if (n > 0) {
                    if (remote_id != 0) {
                        int s = usb_send_packet(handle, ep_out, A_WRTE, local_id, remote_id, buf, (uint32_t)n);
                        if (s != 0) {
                            fprintf(stderr, "[DEBUG] usb_send_packet WRTE returned %d\n", s);
                        }
                    }
                } else if (n == 0) {
                    /* EOF on stdin */
                    break;
                }
            }
        }
    }

    restore_terminal();
    fprintf(stderr, "\r\n[INFO] session closed\n");

cleanup:
    restore_terminal();
    if (handle) {
        if (iface >= 0) libusb_release_interface(handle, iface);
        libusb_close(handle);
    }
    libusb_exit(ctx);
    if (pkey) EVP_PKEY_free(pkey);
    if (pub_buf) free(pub_buf);
    ERR_free_strings();
    return 0;
}
