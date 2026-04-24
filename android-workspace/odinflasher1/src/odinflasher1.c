/*
 * odinflasher1.c
 *
 * Vollständiger, gepatchter und amalgamierter Odin-Flasher mit
 * automatischer Endpoint-Erkennung und robusterer Geräteerkennung.
 *
 * Features:
 * - Scannt /dev/bus/usb nach VID/PID (GET_DESCRIPTOR statt read)
 * - Liest Konfigurations-Descriptor und erkennt Bulk IN/OUT Endpoints automatisch
 * - Führt sichere Tests durch, wenn keine Datei übergeben wurde
 * - Flash-Transfer mit CRC32, Retry-Mechanismus, Fortschrittsanzeige
 * - Signalbehandlung und sauberes Freigeben des Interfaces
 * - CLI-Optionen: --file, --chunk, --timeout, --retries, --verbose, --dry-run, --log, --vendor, --product
 *
 * Kompilieren:
 *   gcc -O2 -Wall -o odinflasher1 odinflasher1.c
 *
 * Hinweis: Root-Rechte sind in der Regel erforderlich.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <signal.h>
#include <inttypes.h>
#include <getopt.h>
#include <time.h>
#include <stdint.h>

/* USB kernel headers */
#include <linux/usbdevice_fs.h> /* usbdevfs ioctls and structs */
#include <linux/usb/ch9.h>      /* USB standard requests, descriptor types, macros */

/* Default Samsung Vendor */
static unsigned short g_vendor = 0x04e8;

/* Default product list (contains common PIDs; user can add more via --product) */
static unsigned short g_products_static[] = { 0x685d, 0x6860 };
static unsigned short *g_products = NULL;
static size_t g_products_count = 0;

/* Default endpoints (werden automatisch erkannt, falls möglich) */
static unsigned char g_out_ep = 0x02; /* OUT endpoint (fallback) */
static unsigned char g_in_ep  = 0x81; /* IN endpoint (fallback) */

/* CRC32 table */
static unsigned int tabcrc[256];

/* Global state for cleanup in signal handler */
static int g_dev_fd = -1;
static int g_iface = 0;
static int g_have_claim = 0;
static FILE *g_logfp = NULL;
static int g_verbose = 0;

/* Limits */
#define MIN_CHUNK 1024
#define MAX_CHUNK (1024*1024) /* 1MB max chunk */

/* Utility: logging */
static void vlog(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_verbose) {
        vfprintf(stdout, fmt, ap);
        fprintf(stdout, "\n");
    }
    if (g_logfp) {
        va_list ap2;
        va_copy(ap2, ap);
        vfprintf(g_logfp, fmt, ap2);
        fprintf(g_logfp, "\n");
        fflush(g_logfp);
        va_end(ap2);
    }
    va_end(ap);
}

/* Utility: fatal */
static void fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    if (g_logfp) {
        va_list ap2;
        va_start(ap2, fmt);
        vfprintf(g_logfp, fmt, ap2);
        fprintf(g_logfp, "\n");
        fflush(g_logfp);
        va_end(ap2);
    }
    va_end(ap);
    /* cleanup */
    if (g_have_claim && g_dev_fd >= 0) {
        ioctl(g_dev_fd, USBDEVFS_RELEASEINTERFACE, &g_iface);
    }
    if (g_dev_fd >= 0) close(g_dev_fd);
    if (g_logfp) fclose(g_logfp);
    exit(EXIT_FAILURE);
}

/* CRC32 table generation */
static void genctab(void) {
    unsigned int regpol = 0xedb88320u;
    for (int i = 0; i < 256; ++i) {
        unsigned int crc = (unsigned int)i;
        for (int j = 0; j < 8; ++j) {
            if (crc & 1) crc = (crc >> 1) ^ regpol;
            else crc = crc >> 1;
        }
        tabcrc[i] = crc;
    }
}

/* CRC32 calculation */
static unsigned int getcrc(const unsigned char *data, size_t len) {
    unsigned int crc = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        crc = (crc >> 8) ^ tabcrc[(crc ^ data[i]) & 0xffu];
    }
    return ~crc;
}

/* Send bulk data via USBDEVFS_BULK */
static int sndblk(int fd, unsigned char ep, unsigned char *buf, int len, int timeout_ms) {
    struct usbdevfs_bulktransfer xfer;
    xfer.ep = ep;
    xfer.len = len;
    xfer.timeout = timeout_ms;
    xfer.data = buf;
    int ret = ioctl(fd, USBDEVFS_BULK, &xfer);
    if (ret < 0) {
        return -1;
    }
    return ret;
}

/* Receive bulk data via USBDEVFS_BULK */
static int rcvblk(int fd, unsigned char ep, unsigned char *buf, int len, int timeout_ms) {
    struct usbdevfs_bulktransfer xfer;
    xfer.ep = ep;
    xfer.len = len;
    xfer.timeout = timeout_ms;
    xfer.data = buf;
    int ret = ioctl(fd, USBDEVFS_BULK, &xfer);
    if (ret < 0) {
        return -1;
    }
    return ret;
}

/* Safe read full buffer from file descriptor */
static ssize_t safe_read(int fd, void *buf, size_t count) {
    size_t off = 0;
    while (off < count) {
        ssize_t r = read(fd, (char*)buf + off, count - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        off += r;
    }
    return (ssize_t)off;
}

/* Parse unsigned long with bounds */
static int parse_ulong(const char *s, unsigned long *out) {
    char *end;
    errno = 0;
    unsigned long val = strtoul(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') return -1;
    *out = val;
    return 0;
}

/* Parse hex string like 04e8 or 0x04e8 */
static int parse_hex_ushort(const char *s, unsigned short *out) {
    char *end;
    errno = 0;
    unsigned long val = strtoul(s, &end, 16);
    if (errno != 0 || end == s) return -1;
    if (val > 0xffff) return -1;
    *out = (unsigned short)val;
    return 0;
}

/* Dynamic product list management */
static int add_product(unsigned short p) {
    unsigned short *newp;
    if (g_products == NULL) {
        newp = malloc(sizeof(unsigned short));
        if (!newp) return -1;
        newp[0] = p;
        g_products = newp;
        g_products_count = 1;
        return 0;
    }
    newp = realloc(g_products, (g_products_count + 1) * sizeof(unsigned short));
    if (!newp) return -1;
    newp[g_products_count] = p;
    g_products = newp;
    g_products_count++;
    return 0;
}

/* Find device by scanning /dev/bus/usb and reading Device Descriptor via CONTROL GET_DESCRIPTOR.
 * Returns an open file descriptor on success, or -1 on failure.
 * If found_path != NULL, writes the device path (null-terminated).
 */
static int fnddev_by_ids(unsigned short vendor, unsigned short *products, size_t products_count, char *found_path, size_t pathlen) {
    DIR *dirbus = opendir("/dev/bus/usb");
    if (!dirbus) {
        vlog("warn: opendir /dev/bus/usb fehlgeschlagen: %s", strerror(errno));
        return -1;
    }
    struct dirent *entbus;
    while ((entbus = readdir(dirbus)) != NULL) {
        if (entbus->d_name[0] == '.') continue;
        char subdir[512];
        snprintf(subdir, sizeof(subdir), "/dev/bus/usb/%s", entbus->d_name);
        DIR *dirsub = opendir(subdir);
        if (!dirsub) continue;
        struct dirent *entsub;
        while ((entsub = readdir(dirsub)) != NULL) {
            if (entsub->d_name[0] == '.') continue;
            char devpath[512];
            snprintf(devpath, sizeof(devpath), "%s/%s", subdir, entsub->d_name);
            int fd = open(devpath, O_RDWR);
            if (fd < 0) continue;

            /* Versuche, Device Descriptor per CONTROL GET_DESCRIPTOR zu lesen */
            unsigned char descbuf[18]; /* Device descriptor ist 18 Bytes */
            struct usbdevfs_ctrltransfer ctrl;
            memset(&ctrl, 0, sizeof(ctrl));
            ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
            ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
            ctrl.wValue = (USB_DT_DEVICE << 8) | 0; /* Device descriptor */
            ctrl.wIndex = 0;
            ctrl.wLength = sizeof(descbuf);
            ctrl.timeout = 1000; /* 1s */
            ctrl.data = descbuf;

            int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
            if (ret == (int)sizeof(descbuf)) {
                /* parse vendor/product (little endian) */
                unsigned short idVendor = descbuf[8] | (descbuf[9] << 8);
                unsigned short idProduct = descbuf[10] | (descbuf[11] << 8);
                if (idVendor == vendor) {
                    int matched = 0;
                    for (size_t i = 0; i < products_count; ++i) {
                        if (idProduct == products[i]) { matched = 1; break; }
                    }
                    if (matched) {
                        if (found_path) strncpy(found_path, devpath, pathlen-1);
                        closedir(dirsub);
                        closedir(dirbus);
                        close(fd);
                        /* reopen to return a fresh fd for caller */
                        int fd2 = open(devpath, O_RDWR);
                        return fd2;
                    }
                }
            }
            close(fd);
        }
        closedir(dirsub);
    }
    closedir(dirbus);
    return -1;
}

/* Claim interface helper */
static int claim_interface(int fd, int iface) {
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        return -1;
    }
    return 0;
}

/* Release interface helper */
static void release_interface(int fd, int iface) {
    if (fd >= 0) {
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    }
}

/* Signal handler to cleanup */
static void sigint_handler(int sig) {
    (void)sig;
    vlog("info: signal empfangen, bereinige...");
    if (g_have_claim && g_dev_fd >= 0) {
        release_interface(g_dev_fd, g_iface);
        g_have_claim = 0;
    }
    if (g_dev_fd >= 0) close(g_dev_fd);
    if (g_logfp) fclose(g_logfp);
    _exit(EXIT_FAILURE);
}

/* Print progress bar and stats */
static void print_progress(off_t sent, off_t total, struct timeval start) {
    double elapsed;
    struct timeval now;
    gettimeofday(&now, NULL);
    elapsed = (now.tv_sec - start.tv_sec) + (now.tv_usec - start.tv_usec) / 1e6;
    if (elapsed < 0.000001) elapsed = 0.000001;
    double rate = sent / elapsed; /* bytes/sec */
    double percent = (total > 0) ? (100.0 * sent / total) : 0.0;
    double remain = (rate > 0 && total > 0) ? (total - sent) / rate : 0.0;

    int barwidth = 40;
    int pos = (int)(barwidth * percent / 100.0);
    fprintf(stdout, "\r[");
    for (int i = 0; i < barwidth; ++i) {
        if (i < pos) fputc('=', stdout);
        else if (i == pos) fputc('>', stdout);
        else fputc(' ', stdout);
    }
    fprintf(stdout, "] %6.2f%% %8.2f KB/s ETA %5.1fs", percent, rate/1024.0, remain);
    fflush(stdout);
}

/* Parse USB configuration descriptor to list interfaces and endpoints.
 * Also detect first bulk IN and bulk OUT endpoints and return them via pointers.
 * Input: buffer containing configuration descriptor (as returned by GET_DESCRIPTOR type CONFIGURATION).
 * Returns 0 on success, -1 on parse error.
 */
static int parse_and_detect_endpoints(const unsigned char *buf, int len, unsigned char *out_in_ep, unsigned char *out_out_ep) {
    if (len < 9) return -1; /* minimal config descriptor size */
    int idx = 0;
    unsigned char found_in = 0, found_out = 0;
    while (idx + 2 <= len) {
        unsigned char bLength = buf[idx];
        unsigned char bDescriptorType = buf[idx+1];
        if (bLength < 2) break;
        if (idx + bLength > len) break;
        if (bDescriptorType == USB_DT_CONFIG) {
            if (bLength < 9) return -1;
            unsigned short wTotalLength = buf[idx+2] | (buf[idx+3] << 8);
            unsigned char bNumInterfaces = buf[idx+4];
            unsigned char bConfigurationValue = buf[idx+5];
            unsigned char bmAttributes = buf[idx+7];
            unsigned char bMaxPower = buf[idx+8];
            printf("Configuration: totalLen=%u interfaces=%u configValue=%u attributes=0x%02x maxPower=%u mA\n",
                   wTotalLength, bNumInterfaces, bConfigurationValue, bmAttributes, bMaxPower*2);
        } else if (bDescriptorType == USB_DT_INTERFACE) {
            unsigned char bInterfaceNumber = buf[idx+2];
            unsigned char bAlternateSetting = buf[idx+3];
            unsigned char bNumEndpoints = buf[idx+4];
            unsigned char bInterfaceClass = buf[idx+5];
            unsigned char bInterfaceSubClass = buf[idx+6];
            unsigned char bInterfaceProtocol = buf[idx+7];
            printf("  Interface: num=%u alt=%u endpoints=%u class=0x%02x sub=0x%02x proto=0x%02x\n",
                   bInterfaceNumber, bAlternateSetting, bNumEndpoints, bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol);
        } else if (bDescriptorType == USB_DT_ENDPOINT) {
            if (bLength < 7) { idx += bLength; continue; }
            unsigned char bEndpointAddress = buf[idx+2];
            unsigned char bmAttributes = buf[idx+3];
            unsigned short wMaxPacketSize = buf[idx+4] | (buf[idx+5] << 8);
            unsigned char bInterval = buf[idx+6];
            printf("    Endpoint: addr=0x%02x attr=0x%02x maxpkt=%u interval=%u\n",
                   bEndpointAddress, bmAttributes, wMaxPacketSize, bInterval);
            unsigned char transfer_type = bmAttributes & 0x03;
            if (transfer_type == USB_ENDPOINT_XFER_BULK) {
                if (bEndpointAddress & USB_DIR_IN) {
                    if (!found_in) { *out_in_ep = bEndpointAddress; found_in = 1; }
                } else {
                    if (!found_out) { *out_out_ep = bEndpointAddress; found_out = 1; }
                }
            }
        }
        idx += bLength;
    }
    return 0;
}

/* Retrieve configuration descriptor via USB control transfer (GET_DESCRIPTOR, CONFIGURATION).
 * Uses USBDEVFS_CONTROL ioctl.
 * Returns number of bytes read (>0) or -1 on error.
 */
static int get_configuration_descriptor(int fd, unsigned char config_index, unsigned char *outbuf, int outlen, int timeout_ms) {
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    /* bmRequestType: device-to-host, standard, device */
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
    ctrl.wValue = (USB_DT_CONFIG << 8) | config_index; /* CONFIGURATION descriptor type (0x02) in high byte */
    ctrl.wIndex = 0;
    ctrl.wLength = outlen;
    ctrl.timeout = timeout_ms;
    ctrl.data = outbuf;
    int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0) return -1;
    return ret;
}

/* Perform a safe control GET_STATUS (standard request) and print result */
static int do_get_status(int fd, int timeout_ms) {
    struct usbdevfs_ctrltransfer ctrl;
    unsigned char status[2];
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_STATUS;
    ctrl.wValue = 0;
    ctrl.wIndex = 0;
    ctrl.wLength = sizeof(status);
    ctrl.timeout = timeout_ms;
    ctrl.data = status;
    int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0) {
        return -1;
    }
    if (ret != (int)sizeof(status)) {
        return -1;
    }
    unsigned short st = status[0] | (status[1] << 8);
    printf("GET_STATUS: 0x%04x (self-powered/reserved/remote-wakeup bits)\n", st);
    return 0;
}

/* Run a small set of safe tests on the device:
 * - GET_DESCRIPTOR (configuration) and print interfaces/endpoints
 * - GET_STATUS
 * - send handshake "odin" (OUT) and try to read a short response (IN)
 *
 * Returns 0 on success, -1 on any fatal test failure.
 */
static int run_device_tests(int fd, unsigned char *detected_in_ep, unsigned char *detected_out_ep, int timeout_ms) {
    printf("== Geräte-Tests starten ==\n");

    /* 1) GET_CONFIGURATION_DESCRIPTOR */
    unsigned char cfgbuf[1024];
    int got = get_configuration_descriptor(fd, 0, cfgbuf, sizeof(cfgbuf), timeout_ms);
    if (got < 0) {
        printf("warn: Konfig-Descriptor konnte nicht gelesen werden: %s\n", strerror(errno));
    } else {
        printf("info: Konfig-Descriptor (%d bytes) gelesen\n", got);
        unsigned char in_ep = 0, out_ep = 0;
        parse_and_detect_endpoints(cfgbuf, got, &in_ep, &out_ep);
        if (in_ep) {
            printf("info: Bulk IN endpoint erkannt: 0x%02x\n", in_ep);
            *detected_in_ep = in_ep;
        } else {
            printf("info: Kein Bulk IN endpoint automatisch erkannt (Fallback wird verwendet)\n");
        }
        if (out_ep) {
            printf("info: Bulk OUT endpoint erkannt: 0x%02x\n", out_ep);
            *detected_out_ep = out_ep;
        } else {
            printf("info: Kein Bulk OUT endpoint automatisch erkannt (Fallback wird verwendet)\n");
        }
    }

    /* 2) GET_STATUS */
    if (do_get_status(fd, timeout_ms) < 0) {
        printf("warn: GET_STATUS fehlgeschlagen: %s\n", strerror(errno));
    } else {
        printf("info: GET_STATUS erfolgreich\n");
    }

    /* 3) Handshake: sende 'odin' und versuche, eine kurze Antwort zu lesen */
    unsigned char handshake[4] = {'o','d','i','n'};
    int ret = sndblk(fd, *detected_out_ep, handshake, 4, timeout_ms);
    if (ret < 0) {
        printf("warn: Handshake senden fehlgeschlagen (ep 0x%02x): %s\n", *detected_out_ep, strerror(errno));
    } else {
        printf("info: Handshake 'odin' gesendet (%d bytes)\n", ret);
        /* versuche, eine kurze Antwort zu lesen */
        unsigned char resp[64];
        int r = rcvblk(fd, *detected_in_ep, resp, sizeof(resp)-1, timeout_ms);
        if (r < 0) {
            printf("warn: Keine Antwort auf Handshake (IN ep 0x%02x) oder Lesen fehlgeschlagen: %s\n", *detected_in_ep, strerror(errno));
        } else if (r == 0) {
            printf("info: IN-Endpoint lieferte 0 Bytes\n");
        } else {
            if (r > (int)sizeof(resp)-1) r = sizeof(resp)-1;
            resp[r] = 0;
            printf("info: Antwort vom Gerät (%d bytes): %.*s\n", r, r, resp);
        }
    }

    /* 4) Optional: kleiner Loopback-Test (nur wenn IN/OUT Endpoints plausibel sind) */
    unsigned char testpkt[16];
    for (int i = 0; i < (int)sizeof(testpkt); ++i) testpkt[i] = (unsigned char)i;
    ret = sndblk(fd, *detected_out_ep, testpkt, sizeof(testpkt), timeout_ms);
    if (ret < 0) {
        printf("warn: Testpaket senden fehlgeschlagen: %s\n", strerror(errno));
    } else {
        printf("info: Testpaket (%d bytes) gesendet\n", ret);
        unsigned char resp2[64];
        int r2 = rcvblk(fd, *detected_in_ep, resp2, sizeof(resp2)-1, timeout_ms);
        if (r2 > 0) {
            if (r2 > (int)sizeof(resp2)-1) r2 = sizeof(resp2)-1;
            resp2[r2] = 0;
            printf("info: Testantwort (%d bytes): %.*s\n", r2, r2, resp2);
        } else {
            printf("info: Kein Test-Response erhalten (dies ist normal bei vielen Geräten)\n");
        }
    }

    printf("== Geräte-Tests beendet ==\n");
    return 0;
}

/* Transfer routine */
static int transfer_file(int devfd, int in_ep, int out_ep, int timeout_ms, int retries, const char *filename, size_t chunk_size, int dry_run) {
    int srcfd = open(filename, O_RDONLY);
    if (srcfd < 0) {
        vlog("err-src: kann Datei nicht öffnen: %s", strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(srcfd, &st) < 0) {
        close(srcfd);
        vlog("err-src: fstat fehlgeschlagen: %s", strerror(errno));
        return -1;
    }
    off_t total = st.st_size;

    unsigned char *buf = malloc(chunk_size);
    if (!buf) {
        close(srcfd);
        vlog("err-mem: kann Puffer nicht allokieren");
        return -1;
    }

    unsigned char chkbuf[4];
    off_t sent = 0;
    int pkt_idx = 0;
    struct timeval start;
    gettimeofday(&start, NULL);

    while (1) {
        ssize_t nr = safe_read(srcfd, buf, chunk_size);
        if (nr < 0) {
            vlog("err-read: Fehler beim Lesen der Quelldatei: %s", strerror(errno));
            free(buf);
            close(srcfd);
            return -1;
        }
        if (nr == 0) break; /* EOF */

        unsigned int crc = getcrc(buf, nr);

        if (dry_run) {
            sent += nr;
            pkt_idx++;
            print_progress(sent, total, start);
            continue;
        }

        int attempt;
        int sent_bytes = -1;
        for (attempt = 0; attempt <= retries; ++attempt) {
            int ret = sndblk(devfd, out_ep, buf, (int)nr, timeout_ms);
            if (ret < 0) {
                vlog("warn: send pkt %d attempt %d failed: %s", pkt_idx, attempt, strerror(errno));
                usleep(200000);
                continue;
            }
            sent_bytes = ret;
            break;
        }
        if (sent_bytes < 0) {
            vlog("err-flsh: Paket %d konnte nach %d Versuchen nicht gesendet werden", pkt_idx, retries);
            free(buf);
            close(srcfd);
            return -1;
        }

        chkbuf[0] = crc & 0xff;
        chkbuf[1] = (crc >> 8) & 0xff;
        chkbuf[2] = (crc >> 16) & 0xff;
        chkbuf[3] = (crc >> 24) & 0xff;

        int chk_sent = -1;
        for (attempt = 0; attempt <= retries; ++attempt) {
            int ret = sndblk(devfd, out_ep, chkbuf, 4, timeout_ms);
            if (ret < 0) {
                vlog("warn: send crc pkt %d attempt %d failed: %s", pkt_idx, attempt, strerror(errno));
                usleep(100000);
                continue;
            }
            chk_sent = ret;
            break;
        }
        if (chk_sent < 0) {
            vlog("err-flsh: CRC fuer Paket %d konnte nicht gesendet werden", pkt_idx);
            free(buf);
            close(srcfd);
            return -1;
        }

        /* Optional: read device response */
        unsigned char resp[64];
        int resp_len = rcvblk(devfd, in_ep, resp, sizeof(resp), timeout_ms);
        if (resp_len < 0) {
            vlog("warn: keine Antwort vom Gerät fuer Paket %d (errno: %s)", pkt_idx, strerror(errno));
        } else {
            if (resp_len > 0) {
                if (resp_len >= (int)sizeof(resp)) resp_len = sizeof(resp)-1;
                resp[resp_len] = 0;
                if (g_verbose) {
                    vlog("device resp (pkt %d): %.*s", pkt_idx, resp_len, resp);
                }
                if (resp_len >= 4 && (memcmp(resp, "FAIL", 4) == 0 || memmem(resp, resp_len, "ERR", 3) != NULL)) {
                    vlog("err-device: Gerät meldet Fehler bei Paket %d", pkt_idx);
                    free(buf);
                    close(srcfd);
                    return -1;
                }
            }
        }

        sent += nr;
        pkt_idx++;
        print_progress(sent, total, start);
    }

    fprintf(stdout, "\n");
    double elapsed = 0.0;
    struct timeval end;
    gettimeofday(&end, NULL);
    elapsed = (end.tv_sec - start.tv_sec) + (end.tv_usec - start.tv_usec) / 1e6;
    if (elapsed < 0.000001) elapsed = 0.000001;
    double rate = sent / elapsed;
    vlog("info: Übertragung abgeschlossen: %jd bytes in %.2fs (%.2f KB/s)", (intmax_t)sent, elapsed, rate/1024.0);

    free(buf);
    close(srcfd);
    return 0;
}

/* Print usage */
static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "Options:\n"
        "  -f, --file FILE        Datei zum flashen (wenn nicht angegeben: Erkennung & Tests)\n"
        "  -c, --chunk BYTES      Chunk-Größe in Bytes (default 131072)\n"
        "  -t, --timeout MS       USB Timeout in ms (default 10000)\n"
        "  -r, --retries N        Anzahl Wiederholungen bei Fehlern (default 3)\n"
        "  -v, --verbose          verbose output\n"
        "  -n, --dry-run          nur simulieren, nichts senden\n"
        "  -l, --log FILE         Logdatei\n"
        "  --vendor HEX           Vendor ID (hex), default 0x%04x\n"
        "  --product HEX          Product ID (hex); kann mehrfach angegeben werden; defaults: 0x%04x,0x%04x\n"
        "  --out-ep HEX           OUT endpoint (hex), default auto/fallback 0x%02x\n"
        "  --in-ep HEX            IN endpoint (hex), default auto/fallback 0x%02x\n"
        "  -h, --help             diese Hilfe\n",
        prog, g_vendor, g_products_static[0], g_products_static[1], g_out_ep, g_in_ep);
}

int main(int argc, char **argv) {
    const char *filename = NULL;
    size_t chunk_size = 131072; /* 128KB default */
    int timeout_ms = 10000;
    int retries = 3;
    int dry_run = 0;
    char *logfile = NULL;

    /* initialize product list with defaults (copy static defaults) */
    g_products_count = sizeof(g_products_static)/sizeof(g_products_static[0]);
    g_products = malloc(g_products_count * sizeof(unsigned short));
    if (!g_products) {
        fprintf(stderr, "fatal: cannot allocate product list\n");
        return 1;
    }
    for (size_t i = 0; i < g_products_count; ++i) g_products[i] = g_products_static[i];

    static struct option long_options[] = {
        {"file", required_argument, 0, 'f'},
        {"chunk", required_argument, 0, 'c'},
        {"timeout", required_argument, 0, 't'},
        {"retries", required_argument, 0, 'r'},
        {"verbose", no_argument, 0, 'v'},
        {"dry-run", no_argument, 0, 'n'},
        {"log", required_argument, 0, 'l'},
        {"vendor", required_argument, 0, 1001},
        {"product", required_argument, 0, 1002},
        {"out-ep", required_argument, 0, 1003},
        {"in-ep", required_argument, 0, 1004},
        {"help", no_argument, 0, 'h'},
        {0,0,0,0}
    };

    int opt;
    int opt_index = 0;
    while ((opt = getopt_long(argc, argv, "f:c:t:r:vnl:h", long_options, &opt_index)) != -1) {
        switch (opt) {
            case 'f': filename = optarg; break;
            case 'c': {
                unsigned long v;
                if (parse_ulong(optarg, &v) < 0) { usage(argv[0]); return 1; }
                if (v < MIN_CHUNK || v > MAX_CHUNK) { fprintf(stderr, "chunk must be between %d and %d\n", MIN_CHUNK, MAX_CHUNK); return 1; }
                chunk_size = (size_t)v;
                break;
            }
            case 't': {
                unsigned long v;
                if (parse_ulong(optarg, &v) < 0) { usage(argv[0]); return 1; }
                timeout_ms = (int)v;
                break;
            }
            case 'r': {
                unsigned long v;
                if (parse_ulong(optarg, &v) < 0) { usage(argv[0]); return 1; }
                retries = (int)v;
                break;
            }
            case 'v': g_verbose = 1; break;
            case 'n': dry_run = 1; break;
            case 'l': logfile = optarg; break;
            case 'h': usage(argv[0]); return 0;
            case 1001: {
                unsigned short v;
                if (parse_hex_ushort(optarg, &v) < 0) { fprintf(stderr, "invalid vendor id\n"); return 1; }
                g_vendor = v;
                break;
            }
            case 1002: {
                unsigned short v;
                if (parse_hex_ushort(optarg, &v) < 0) { fprintf(stderr, "invalid product id\n"); return 1; }
                if (add_product(v) < 0) { fprintf(stderr, "cannot add product id\n"); return 1; }
                break;
            }
            case 1003: {
                unsigned long v;
                if (parse_ulong(optarg, &v) < 0 || v > 0xff) { fprintf(stderr, "invalid out-ep\n"); return 1; }
                g_out_ep = (unsigned char)v;
                break;
            }
            case 1004: {
                unsigned long v;
                if (parse_ulong(optarg, &v) < 0 || v > 0xff) { fprintf(stderr, "invalid in-ep\n"); return 1; }
                g_in_ep = (unsigned char)v;
                break;
            }
            default:
                usage(argv[0]);
                return 1;
        }
    }

    if (logfile) {
        g_logfp = fopen(logfile, "a");
        if (!g_logfp) {
            fprintf(stderr, "warn: kann logfile nicht öffnen: %s\n", strerror(errno));
        }
    }

    /* Setup signal handlers */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    genctab();

    /* Wenn keine Datei angegeben wurde, führen wir Erkennung & Tests aus */
    if (!filename) {
        printf("Kein Datei-Argument übergeben: Starte automatische Geräteerkennung und Tests.\n");
        printf("Suche Gerät VID=0x%04x PIDs=", g_vendor);
        for (size_t i = 0; i < g_products_count; ++i) {
            printf("0x%04x%s", g_products[i], (i+1<g_products_count)?",":"\n");
        }

        char devpath[512] = {0};
        int devfd = fnddev_by_ids(g_vendor, g_products, g_products_count, devpath, sizeof(devpath));
        if (devfd < 0) {
            fatal("err-find: Gerät nicht gefunden. Stellen Sie sicher, dass das Gerät angeschlossen ist und Sie root-Rechte haben.");
        }
        g_dev_fd = devfd;
        printf("Gerät geöffnet: %s (fd=%d)\n", devpath[0] ? devpath : "(unknown)", devfd);

        /* Claim interface 0 by default */
        g_iface = 0;
        if (claim_interface(devfd, g_iface) < 0) {
            close(devfd);
            fatal("err-clm: Interface %d konnte nicht beansprucht werden: %s", g_iface, strerror(errno));
        }
        g_have_claim = 1;

        /* Detect endpoints via config descriptor and run tests */
        unsigned char detected_in = g_in_ep;
        unsigned char detected_out = g_out_ep;
        int rc = run_device_tests(devfd, &detected_in, &detected_out, timeout_ms);

        printf("Erkannte Endpoints: IN=0x%02x OUT=0x%02x (falls 0x00: Fallback verwendet)\n", detected_in, detected_out);
        /* Update global endpoints if detected */
        if (detected_in) g_in_ep = detected_in;
        if (detected_out) g_out_ep = detected_out;

        /* Release interface and close */
        if (g_have_claim) {
            release_interface(devfd, g_iface);
            g_have_claim = 0;
        }
        close(devfd);
        g_dev_fd = -1;

        if (g_logfp) fclose(g_logfp);
        if (rc == 0) return 0;
        fatal("Fehler während der Tests.");
    }

    /* Wenn eine Datei angegeben wurde: normales Flash-Verhalten */
    char devpath[512] = {0};
    int devfd = fnddev_by_ids(g_vendor, g_products, g_products_count, devpath, sizeof(devpath));
    if (devfd < 0) {
        fatal("err-find: Gerät nicht gefunden. Stellen Sie sicher, dass das Gerät angeschlossen ist und Sie root-Rechte haben.");
    }
    g_dev_fd = devfd;
    vlog("info: Gerät geöffnet: %s (fd=%d)", devpath[0] ? devpath : "(unknown)", devfd);

    g_iface = 0;
    if (claim_interface(devfd, g_iface) < 0) {
        close(devfd);
        fatal("err-clm: Interface %d konnte nicht beansprucht werden: %s", g_iface, strerror(errno));
    }
    g_have_claim = 1;

    /* Try to auto-detect endpoints from configuration descriptor before handshake */
    unsigned char cfgbuf[1024];
    int got = get_configuration_descriptor(devfd, 0, cfgbuf, sizeof(cfgbuf), timeout_ms);
    if (got > 0) {
        unsigned char in_ep = 0, out_ep = 0;
        parse_and_detect_endpoints(cfgbuf, got, &in_ep, &out_ep);
        if (in_ep) { g_in_ep = in_ep; vlog("info: auto-detected IN endpoint 0x%02x", g_in_ep); }
        if (out_ep) { g_out_ep = out_ep; vlog("info: auto-detected OUT endpoint 0x%02x", g_out_ep); }
    } else {
        vlog("warn: Konfig-Descriptor konnte nicht gelesen; verwende Fallback Endpoints IN=0x%02x OUT=0x%02x", g_in_ep, g_out_ep);
    }

    /* Handshake */
    unsigned char handshake[4] = {'o','d','i','n'};
    if (!dry_run) {
        if (sndblk(devfd, g_out_ep, handshake, 4, timeout_ms) < 0) {
            release_interface(devfd, g_iface);
            fatal("err-snd: Handshake fehlgeschlagen: %s", strerror(errno));
        }
    } else {
        vlog("dry-run: handshake simuliert");
    }

    int rc = transfer_file(devfd, g_in_ep, g_out_ep, timeout_ms, retries, filename, chunk_size, dry_run);

    if (g_have_claim) {
        release_interface(devfd, g_iface);
        g_have_claim = 0;
    }
    if (devfd >= 0) {
        close(devfd);
        g_dev_fd = -1;
    }
    if (g_logfp) {
        fclose(g_logfp);
        g_logfp = NULL;
    }

    /* free dynamic product list if it was allocated */
    if (g_products) {
        free(g_products);
        g_products = NULL;
        g_products_count = 0;
    }

    if (rc == 0) {
        return 0;
    } else {
        return 1;
    }
}
