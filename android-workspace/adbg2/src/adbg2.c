/*
 * adbg2.c
 *
 * Robust ADB-over-USB minimal debugger using linux usbdevfs.
 * - Improved recovery for transient USB errors so --shell is usable.
 *
 * Build:
 *   gcc -std=c11 -O2 -Wall -Wextra -pthread -o adbg2 adbg2.c
 *
 * Run:
 *   sudo ./adbg2 --shell
 *   sudo ./adbg2 --cmd "id; uname -a"
 *
 * Notes:
 *  - Linux only. Requires permission to open /dev/bus/usb/* (root or udev rules).
 *  - This is a demo tool; not a full adb replacement.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <linux/usbdevice_fs.h>
#include <linux/usb/ch9.h>
#include <inttypes.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>

/* ADB USB interface identifiers */
#define ADB_IF_CLASS  0xff
#define ADB_IF_SUBCLASS 0x42
#define ADB_IF_PROTOCOL 0x01

/* Timeouts and sizes */
#define BULK_TIMEOUT_MS 10000
#define CTRL_TIMEOUT_MS 2000
#define MAX_CFG_SIZE (64*1024)
#define MAX_PAYLOAD (16*1024*1024)
#define READ_CHUNK 4096

/* ADB commands (ASCII little-endian) */
static const uint32_t A_CNXN = 0x4e584e43u; /* "CNXN" */
static const uint32_t A_AUTH = 0x48545541u; /* "AUTH" */
static const uint32_t A_OPEN = 0x4e45504fu; /* "OPEN" */
static const uint32_t A_OKAY = 0x59414b4fu; /* "OKAY" */
static const uint32_t A_CLSE = 0x45534c43u; /* "CLSE" */
static const uint32_t A_WRTE = 0x45545257u; /* "WRTE" */

/* ADB message header */
#pragma pack(push,1)
struct amessage {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_crc32;
    uint32_t magic; /* command ^ 0xffffffff */
};
#pragma pack(pop)

/* CRC32 table */
static uint32_t crc32_table[256];
static void crc32_init(void) {
    const uint32_t poly = 0xEDB88320u;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            if (c & 1) c = poly ^ (c >> 1);
            else c = c >> 1;
        }
        crc32_table[i] = c;
    }
}
static uint32_t crc32_buf(const void *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    const uint8_t *p = (const uint8_t*)buf;
    for (size_t i = 0; i < len; ++i) c = crc32_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return ~c;
}

/* Device list node */
typedef struct usb_device {
    char devnode[256];      /* /dev/bus/usb/BBB/DDD */
    uint8_t busnum;
    uint8_t devnum;
    uint16_t idVendor;
    uint16_t idProduct;
    struct usb_device *next;
} usb_device_t;

/* Handle for opened device node */
typedef struct usb_handle {
    int fd;
    usb_device_t *dev;
    int ifnum;
    uint8_t ep_in;
    uint8_t ep_out;
} usb_handle_t;

/* Globals */
static volatile int stop_requested = 0;
static int verbose = 1;

/* Logging helpers */
#define LOGI(...) do { if (verbose) { fprintf(stderr, "[INFO] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while(0)
#define LOGD(...) do { if (verbose>1) { fprintf(stderr, "[DEBUG] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while(0)
#define LOGE(...) do { fprintf(stderr, "[ERROR] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while(0)

/* Utility: build device node path from bus and dev numbers */
static void build_devnode(char *buf, size_t bufsz, int busnum, int devnum) {
    snprintf(buf, bufsz, "/dev/bus/usb/%03u/%03u", busnum, devnum);
}

/* Read device descriptor via USBDEVFS_CONTROL GET_DESCRIPTOR */
static int read_device_descriptor_from_node(const char *devnode, usb_device_t *d) {
    int fd = open(devnode, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return -1;
    uint8_t buf[18];
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
    ctrl.wValue = (USB_DT_DEVICE << 8) | 0;
    ctrl.wIndex = 0;
    ctrl.wLength = sizeof(buf);
    ctrl.data = buf;
    ctrl.timeout = CTRL_TIMEOUT_MS;
    if (ioctl(fd, USBDEVFS_CONTROL, &ctrl) < 0) {
        close(fd);
        return -1;
    }
    d->idVendor = (uint16_t)buf[8] | ((uint16_t)buf[9] << 8);
    d->idProduct = (uint16_t)buf[10] | ((uint16_t)buf[11] << 8);
    close(fd);
    return 0;
}

/* Enumerate devices by scanning /sys/bus/usb/devices */
static usb_device_t *usb_get_device_list(void) {
    usb_device_t *head = NULL;
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) {
        perror("opendir /sys/bus/usb/devices");
        return NULL;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/busnum", ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int busnum = 0;
        if (fscanf(f, "%d", &busnum) != 1) { fclose(f); continue; }
        fclose(f);
        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/devnum", ent->d_name);
        f = fopen(path, "r");
        if (!f) continue;
        int devnum = 0;
        if (fscanf(f, "%d", &devnum) != 1) { fclose(f); continue; }
        fclose(f);
        char devnode[256];
        build_devnode(devnode, sizeof(devnode), busnum, devnum);
        usb_device_t *dev = calloc(1, sizeof(usb_device_t));
        if (!dev) { closedir(d); return head; }
        dev->busnum = (uint8_t)busnum;
        dev->devnum = (uint8_t)devnum;
        strncpy(dev->devnode, devnode, sizeof(dev->devnode)-1);
        if (read_device_descriptor_from_node(devnode, dev) != 0) {
            /* fallback: try sysfs idVendor/idProduct */
            char vendor_path[512], product_path[512];
            snprintf(vendor_path, sizeof(vendor_path), "/sys/bus/usb/devices/%s/idVendor", ent->d_name);
            snprintf(product_path, sizeof(product_path), "/sys/bus/usb/devices/%s/idProduct", ent->d_name);
            FILE *fv = fopen(vendor_path, "r");
            FILE *fp = fopen(product_path, "r");
            if (fv && fp) {
                unsigned v, p;
                if (fscanf(fv, "%x", &v) == 1) dev->idVendor = (uint16_t)v;
                if (fscanf(fp, "%x", &p) == 1) dev->idProduct = (uint16_t)p;
            }
            if (fv) fclose(fv);
            if (fp) fclose(fp);
        }
        dev->next = head;
        head = dev;
    }
    closedir(d);
    return head;
}

/* Free device list */
static void usb_free_device_list(usb_device_t *list) {
    usb_device_t *p = list;
    while (p) {
        usb_device_t *n = p->next;
        free(p);
        p = n;
    }
}

/* Print devices */
static void usb_print_devices(usb_device_t *list) {
    usb_device_t *p = list;
    while (p) {
        printf("Device: %s  vid:pid %04x:%04x  bus %u dev %u\n",
               p->devnode, p->idVendor, p->idProduct, p->busnum, p->devnum);
        p = p->next;
    }
}

/* Open device node and find ADB interface (class 0xff sub 0x42 proto 0x01).
 * Parse config descriptor, find interface, set altsetting 0, claim interface,
 * and record bulk IN/OUT endpoints.
 */
static usb_handle_t *usb_open_adb_device(usb_device_t *dev) {
    if (!dev) return NULL;
    int fd = open(dev->devnode, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        LOGE("open devnode %s: %s", dev->devnode, strerror(errno));
        return NULL;
    }

    /* Get config descriptor header (9 bytes) */
    uint8_t cfg9[9];
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
    ctrl.wValue = (USB_DT_CONFIG << 8) | 0;
    ctrl.wIndex = 0;
    ctrl.wLength = sizeof(cfg9);
    ctrl.data = cfg9;
    ctrl.timeout = CTRL_TIMEOUT_MS;
    if (ioctl(fd, USBDEVFS_CONTROL, &ctrl) < 0) {
        LOGE("GET_DESCRIPTOR(config) header failed: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    uint16_t total_len = (uint16_t)cfg9[2] | ((uint16_t)cfg9[3] << 8);
    if (total_len < 9 || total_len > MAX_CFG_SIZE) {
        LOGE("invalid config length %u", total_len);
        close(fd);
        return NULL;
    }

    uint8_t *cfgbuf = malloc(total_len);
    if (!cfgbuf) { close(fd); return NULL; }
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE;
    ctrl.bRequest = USB_REQ_GET_DESCRIPTOR;
    ctrl.wValue = (USB_DT_CONFIG << 8) | 0;
    ctrl.wIndex = 0;
    ctrl.wLength = total_len;
    ctrl.data = cfgbuf;
    ctrl.timeout = CTRL_TIMEOUT_MS;
    if (ioctl(fd, USBDEVFS_CONTROL, &ctrl) < 0) {
        LOGE("GET_DESCRIPTOR(config) full failed: %s", strerror(errno));
        free(cfgbuf);
        close(fd);
        return NULL;
    }

    /* Parse config descriptor and find ADB interface */
    int found_ifnum = -1;
    uint8_t found_ep_in = 0, found_ep_out = 0;
    uint8_t *p = cfgbuf;
    uint8_t *end = cfgbuf + total_len;
    while (p + 2 <= end) {
        uint8_t len = p[0];
        uint8_t desc_type = p[1];
        if (len < 2) break;
        if (p + len > end) break;

        if (desc_type == USB_DT_INTERFACE && len >= 9) {
            uint8_t bInterfaceNumber = p[2];
            uint8_t bAlternateSetting = p[3];
            uint8_t bNumEndpoints = p[4];
            uint8_t bInterfaceClass = p[5];
            uint8_t bInterfaceSubClass = p[6];
            uint8_t bInterfaceProtocol = p[7];

            LOGD("Interface %u alt %u class=0x%02x sub=0x%02x proto=0x%02x endpoints=%u",
                 bInterfaceNumber, bAlternateSetting, bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, bNumEndpoints);

            /* If this looks like ADB vendor-specific interface, scan endpoints */
            if (bInterfaceClass == ADB_IF_CLASS &&
                bInterfaceSubClass == ADB_IF_SUBCLASS &&
                bInterfaceProtocol == ADB_IF_PROTOCOL) {
                uint8_t *q = p + len;
                uint8_t in_ep = 0, out_ep = 0;
                for (int e = 0; e < bNumEndpoints && q + 2 <= end; ) {
                    uint8_t elen = q[0];
                    uint8_t etype = q[1];
                    if (elen < 2) break;
                    if (etype == USB_DT_ENDPOINT && elen >= 7) {
                        uint8_t addr = q[2];
                        uint8_t attr = q[3];
                        uint8_t ep_type = attr & 0x3;
                        if (ep_type == USB_ENDPOINT_XFER_BULK) {
                            if (addr & USB_DIR_IN) in_ep = addr;
                            else out_ep = addr;
                        }
                        LOGD("  Endpoint found addr=0x%02x type=%u", addr, ep_type);
                        e++;
                    }
                    q += elen;
                }
                if (in_ep && out_ep) {
                    found_ifnum = bInterfaceNumber;
                    found_ep_in = in_ep;
                    found_ep_out = out_ep;
                    break;
                }
            }
        }
        p += len;
    }

    /* If not found by strict match, try looser match: class==0xff OR vendor hint */
    if (found_ifnum < 0) {
        p = cfgbuf;
        while (p + 2 <= end) {
            uint8_t len = p[0];
            uint8_t desc_type = p[1];
            if (len < 2) break;
            if (p + len > end) break;
            if (desc_type == USB_DT_INTERFACE && len >= 9) {
                uint8_t bInterfaceNumber = p[2];
                uint8_t bAlternateSetting = p[3];
                uint8_t bNumEndpoints = p[4];
                uint8_t bInterfaceClass = p[5];
                uint8_t bInterfaceSubClass = p[6];
                uint8_t bInterfaceProtocol = p[7];

                /* Accept vendor-specific class or Samsung vendor hint */
                if (bInterfaceClass == 0xff || dev->idVendor == 0x04e8) {
                    uint8_t *q = p + len;
                    uint8_t in_ep = 0, out_ep = 0;
                    for (int e = 0; e < bNumEndpoints && q + 2 <= end; ) {
                        uint8_t elen = q[0];
                        uint8_t etype = q[1];
                        if (elen < 2) break;
                        if (etype == USB_DT_ENDPOINT && elen >= 7) {
                            uint8_t addr = q[2];
                            uint8_t attr = q[3];
                            uint8_t ep_type = attr & 0x3;
                            if (ep_type == USB_ENDPOINT_XFER_BULK) {
                                if (addr & USB_DIR_IN) in_ep = addr;
                                else out_ep = addr;
                            }
                            e++;
                        }
                        q += elen;
                    }
                    if (in_ep && out_ep) {
                        found_ifnum = bInterfaceNumber;
                        found_ep_in = in_ep;
                        found_ep_out = out_ep;
                        LOGD("Looser match selected interface %u in=0x%02x out=0x%02x", found_ifnum, found_ep_in, found_ep_out);
                        break;
                    }
                }
            }
            p += len;
        }
    }

    if (found_ifnum < 0) {
        LOGE("No ADB-like interface found in %s", dev->devnode);
        free(cfgbuf);
        close(fd);
        return NULL;
    }

    /* Try to set altsetting 0 (safe) */
    struct usbdevfs_setinterface si;
    si.interface = found_ifnum;
    si.altsetting = 0;
    if (ioctl(fd, USBDEVFS_SETINTERFACE, &si) != 0) {
        LOGD("SETINTERFACE alt=0 failed: %s (continuing)", strerror(errno));
    }

    /* Claim interface (retry once) */
    int ifnum = found_ifnum;
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifnum) != 0) {
        LOGD("CLAIMINTERFACE failed for if=%d: %s; retrying after 100ms", ifnum, strerror(errno));
        usleep(100000);
        if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifnum) != 0) {
            LOGE("CLAIMINTERFACE retry failed for if=%d: %s", ifnum, strerror(errno));
            free(cfgbuf);
            close(fd);
            return NULL;
        }
    }

    usb_handle_t *h = calloc(1, sizeof(usb_handle_t));
    if (!h) {
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &ifnum);
        free(cfgbuf);
        close(fd);
        return NULL;
    }
    h->fd = fd;
    h->dev = dev;
    h->ifnum = found_ifnum;
    h->ep_in = found_ep_in;
    h->ep_out = found_ep_out;

    LOGI("Claimed interface %d on %s (ep_in=0x%02x ep_out=0x%02x)",
         h->ifnum, dev->devnode, h->ep_in, h->ep_out);

    free(cfgbuf);
    return h;
}

/* Close handle and release interface */
static void usb_close_handle(usb_handle_t *h) {
    if (!h) return;
    if (h->fd >= 0) {
        int ifnum = h->ifnum;
        ioctl(h->fd, USBDEVFS_RELEASEINTERFACE, &ifnum);
        close(h->fd);
    }
    free(h);
}

/* Bulk write using USBDEVFS_BULK */
static int usb_bulk_write(usb_handle_t *h, const void *buf, int len, unsigned timeout_ms) {
    struct usbdevfs_bulktransfer bt;
    memset(&bt, 0, sizeof(bt));
    bt.ep = h->ep_out;
    bt.len = len;
    bt.timeout = timeout_ms;
    bt.data = (void*)buf;
    if (ioctl(h->fd, USBDEVFS_BULK, &bt) < 0) {
        LOGE("USBDEVFS_BULK write failed: %s", strerror(errno));
        return -1;
    }
    return bt.len;
}

/* Bulk read using USBDEVFS_BULK */
static int usb_bulk_read(usb_handle_t *h, void *buf, int len, unsigned timeout_ms) {
    struct usbdevfs_bulktransfer bt;
    memset(&bt, 0, sizeof(bt));
    bt.ep = h->ep_in;
    bt.len = len;
    bt.timeout = timeout_ms;
    bt.data = buf;
    if (ioctl(h->fd, USBDEVFS_BULK, &bt) < 0) {
        LOGE("USBDEVFS_BULK read: %s", strerror(errno));
        return -1;
    }
    return bt.len;
}

/* Attempt USB reset (best-effort) */
static void try_usb_reset(usb_handle_t *h) {
#ifdef USBDEVFS_RESET
    if (!h) return;
    if (ioctl(h->fd, USBDEVFS_RESET, 0) == 0) {
        LOGD("USBDEVFS_RESET succeeded");
    } else {
        LOGD("USBDEVFS_RESET failed: %s", strerror(errno));
    }
#endif
}

/* Wait for device node to appear (poll) */
static int wait_for_devnode(const char *devnode, int timeout_ms) {
    int waited = 0;
    while (waited < timeout_ms && !stop_requested) {
        if (access(devnode, F_OK) == 0) return 0;
        usleep(100 * 1000);
        waited += 100;
    }
    return -1;
}

/* Send ADB packet (header + optional payload) */
static int adb_send_packet(usb_handle_t *h, const struct amessage *m, const void *payload) {
    int r = usb_bulk_write(h, m, sizeof(*m), BULK_TIMEOUT_MS);
    if (r < 0) return -1;
    if (m->data_length && payload) {
        const uint8_t *p = (const uint8_t*)payload;
        uint32_t left = m->data_length;
        while (left) {
            uint32_t chunk = left > READ_CHUNK ? READ_CHUNK : left;
            int w = usb_bulk_write(h, p, chunk, BULK_TIMEOUT_MS);
            if (w < 0) return -1;
            p += w;
            left -= w;
        }
    }
    return 0;
}

/* Read ADB packet (header + optional payload). Allocates payload buffer if present (caller must free).
 * Returns:
 *   0  - success
 *  -1  - fatal error (do not retry)
 *  -2  - transient error handled by reopen; caller should retry operation
 */
static int adb_read_packet(usb_handle_t **hptr, struct amessage *m, void **out_payload) {
    usb_handle_t *h = *hptr;
    if (!h) return -1;

    int r = usb_bulk_read(h, m, sizeof(*m), BULK_TIMEOUT_MS);
    if (r < 0) {
        int e = errno;
        LOGE("bulk header read error: %s", strerror(e));

        /* Only attempt recovery for transient USB errors */
        if (e == EPROTO || e == EPIPE || e == ENODEV || e == EIO) {
            LOGI("Transient bulk error (%s). Attempting reset and reopen.", strerror(e));

            /* Save devnode path before closing handle */
            char saved_devnode[256] = {0};
            if (h && h->dev) {
                strncpy(saved_devnode, h->dev->devnode, sizeof(saved_devnode)-1);
            } else {
                LOGE("No devnode to reopen");
                return -1;
            }

            /* Try a USB reset (best-effort) */
#ifdef USBDEVFS_RESET
            if (ioctl(h->fd, USBDEVFS_RESET, 0) == 0) {
                LOGD("USBDEVFS_RESET succeeded");
            } else {
                LOGD("USBDEVFS_RESET failed: %s", strerror(errno));
            }
#endif

            /* Close the current handle and mark pointer null for caller */
            usb_device_t *saved_dev = h->dev;
            usb_close_handle(h);
            *hptr = NULL;

            /* Wait for the device node to reappear and reopen */
            int wait_ms = 0;
            const int wait_limit_ms = 8000; /* 8s total */
            int reopened = 0;
            while (wait_ms < wait_limit_ms && !stop_requested) {
                if (access(saved_devnode, F_OK) == 0) {
                    usb_device_t *fresh = usb_get_device_list();
                    if (fresh) {
                        usb_device_t *cand = fresh;
                        while (cand) {
                            if (strcmp(cand->devnode, saved_devnode) == 0) {
                                usb_handle_t *nh = usb_open_adb_device(cand);
                                if (nh) {
                                    LOGI("Reopened device %s after transient error", saved_devnode);
                                    *hptr = nh;
                                    reopened = 1;
                                    break;
                                } else {
                                    LOGD("usb_open_adb_device failed on fresh entry; will retry");
                                }
                            }
                            cand = cand->next;
                        }
                        usb_free_device_list(fresh);
                    } else {
                        LOGD("usb_get_device_list returned NULL while waiting for re-enumeration");
                    }
                }
                if (reopened) break;
                usleep(200 * 1000); /* 200 ms */
                wait_ms += 200;
            }

            if (reopened) {
                /* signal caller to retry the read/handshake */
                return -2;
            } else {
                LOGE("Failed to reopen device after transient error");
                return -1;
            }
        } /* end transient error handling */

        /* Non-transient error: fail */
        return -1;
    }
    if (r != (int)sizeof(*m)) {
        LOGE("short header read %d", r);
        return -1;
    }

    if (m->data_length) {
        if (m->data_length > MAX_PAYLOAD) { LOGE("incoming payload too large: %u", m->data_length); return -1; }
        void *buf = malloc(m->data_length + 1);
        if (!buf) return -1;
        uint8_t *p = buf;
        uint32_t left = m->data_length;
        while (left) {
            uint32_t chunk = left > READ_CHUNK ? READ_CHUNK : left;
            int got = usb_bulk_read(h, p, chunk, BULK_TIMEOUT_MS);
            if (got < 0) {
                int e = errno;
                LOGE("bulk payload read error: %s", strerror(e));
                free(buf);
                /* handle transient errors similarly */
                if (e == EPROTO || e == EPIPE || e == ENODEV || e == EIO) {
                    LOGI("Transient bulk error during payload read; attempting reset/reopen");

                    /* Save devnode path before closing handle */
                    char saved_devnode[256] = {0};
                    if (h && h->dev) {
                        strncpy(saved_devnode, h->dev->devnode, sizeof(saved_devnode)-1);
                    } else {
                        LOGE("No devnode to reopen");
                        return -1;
                    }

#ifdef USBDEVFS_RESET
                    if (ioctl(h->fd, USBDEVFS_RESET, 0) == 0) {
                        LOGD("USBDEVFS_RESET succeeded");
                    } else {
                        LOGD("USBDEVFS_RESET failed: %s", strerror(errno));
                    }
#endif
                    usb_device_t *saved_dev = h->dev;
                    usb_close_handle(h);
                    *hptr = NULL;

                    int wait_ms = 0;
                    const int wait_limit_ms = 8000;
                    int reopened = 0;
                    while (wait_ms < wait_limit_ms && !stop_requested) {
                        if (access(saved_devnode, F_OK) == 0) {
                            usb_device_t *fresh = usb_get_device_list();
                            if (fresh) {
                                usb_device_t *cand = fresh;
                                while (cand) {
                                    if (strcmp(cand->devnode, saved_devnode) == 0) {
                                        usb_handle_t *nh = usb_open_adb_device(cand);
                                        if (nh) {
                                            LOGI("Reopened device %s after transient payload error", saved_devnode);
                                            *hptr = nh;
                                            reopened = 1;
                                            break;
                                        } else {
                                            LOGD("usb_open_adb_device failed on fresh entry; will retry");
                                        }
                                    }
                                    cand = cand->next;
                                }
                                usb_free_device_list(fresh);
                            } else {
                                LOGD("usb_get_device_list returned NULL while waiting for re-enumeration");
                            }
                        }
                        if (reopened) break;
                        usleep(200 * 1000);
                        wait_ms += 200;
                    }

                    if (reopened) return -2;
                    LOGE("Failed to reopen device after payload error");
                    return -1;
                }
                return -1;
            }
            p += got;
            left -= got;
        }
        ((char*)buf)[m->data_length] = '\0';
        *out_payload = buf;
    } else {
        *out_payload = NULL;
    }
    return 0;
}

/* Helper to build and send CNXN */
static int adb_send_cnxn(usb_handle_t *h) {
    const char *ident = "host::adbg2\0";
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = A_CNXN;
    m.arg0 = 0x01000000; /* version */
    m.arg1 = 4096;       /* max payload */
    m.data_length = (uint32_t)strlen(ident) + 1;
    m.data_crc32 = crc32_buf(ident, m.data_length);
    m.magic = ~m.command;
    return adb_send_packet(h, &m, ident);
}

/* Helper to send OPEN */
static int adb_send_open(usb_handle_t *h, uint32_t local_id, const char *service) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = A_OPEN;
    m.arg0 = local_id;
    m.arg1 = 0;
    m.data_length = (uint32_t)strlen(service) + 1;
    m.data_crc32 = crc32_buf(service, m.data_length);
    m.magic = ~m.command;
    return adb_send_packet(h, &m, service);
}

/* Helper to send WRTE */
static int adb_send_write(usb_handle_t *h, uint32_t local_id, const void *data, uint32_t len) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = A_WRTE;
    m.arg0 = local_id;
    m.arg1 = 0;
    m.data_length = len;
    m.data_crc32 = crc32_buf(data, len);
    m.magic = ~m.command;
    return adb_send_packet(h, &m, data);
}

/* Helper to send CLSE */
static int adb_send_close(usb_handle_t *h, uint32_t local_id) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = A_CLSE;
    m.arg0 = local_id;
    m.arg1 = 0;
    m.data_length = 0;
    m.data_crc32 = 0;
    m.magic = ~m.command;
    return adb_send_packet(h, &m, NULL);
}

/* Helper to send OKAY ack */
static int adb_send_okay(usb_handle_t *h, uint32_t local_id, uint32_t remote_id) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = A_OKAY;
    m.arg0 = local_id;
    m.arg1 = remote_id;
    m.data_length = 0;
    m.data_crc32 = 0;
    m.magic = ~m.command;
    return adb_send_packet(h, &m, NULL);
}

/* CNXN handshake: send CNXN and wait for device CNXN
 * Returns:
 *   0  - success
 *  -1  - fatal failure
 *  -2  - transient reopen occurred; caller should retry handshake
 */
static int adb_handshake(usb_handle_t **hptr) {
    usb_handle_t *h = *hptr;
    if (!h) return -1;
    if (adb_send_cnxn(h) != 0) {
        LOGE("failed to send CNXN");
        return -1;
    }
    time_t start = time(NULL);
    while (time(NULL) - start < 6 && !stop_requested) {
        struct amessage m;
        void *payload = NULL;
        int r = adb_read_packet(hptr, &m, &payload);
        if (r == -2) {
            /* reopened; retry handshake from caller */
            LOGD("handshake: reopened device, caller should retry handshake");
            if (payload) free(payload);
            return -2;
        }
        if (r == 0) {
            if (m.command == A_CNXN) {
                LOGI("received CNXN from device");
                if (payload) free(payload);
                return 0;
            } else {
                LOGD("received %.4s during handshake", (char*)&m.command);
                if (payload) free(payload);
            }
        } else {
            /* transient read error; sleep and retry */
            usleep(100 * 1000);
        }
    }
    LOGE("CNXN handshake timed out");
    return -1;
}

/* Reader thread for interactive mode: reads packets and prints WRTE payloads */
struct reader_ctx {
    usb_handle_t **hptr;
    uint32_t local_id;
};
static volatile int reader_running = 0;
static void *reader_thread(void *arg) {
    struct reader_ctx *rc = (struct reader_ctx*)arg;
    usb_handle_t **hptr = rc->hptr;
    uint32_t local_id = rc->local_id;
    reader_running = 1;
    while (!stop_requested) {
        struct amessage m;
        void *payload = NULL;
        int r = adb_read_packet(hptr, &m, &payload);
        if (r == -2) {
            LOGD("reader: device reopened; continue");
            continue;
        }
        if (r != 0) {
            LOGE("read_packet failed in reader");
            break;
        }
        if (m.command == A_WRTE) {
            if (payload && m.data_length) {
                fwrite(payload, 1, m.data_length, stdout);
                fflush(stdout);
            }
            adb_send_okay(*hptr, local_id, m.arg0);
        } else if (m.command == A_CLSE) {
            LOGI("remote closed stream");
            if (payload) free(payload);
            break;
        } else if (m.command == A_OKAY) {
            /* ignore */
        } else if (m.command == A_CNXN) {
            LOGD("device CNXN payload: %s", payload ? (char*)payload : "(none)");
        } else {
            LOGD("unknown cmd %.4s len=%u", (char*)&m.command, m.data_length);
        }
        if (payload) free(payload);
    }
    reader_running = 0;
    return NULL;
}

/* Interactive shell: open shell:, start reader thread, forward stdin to WRTE */
static int interactive_shell(usb_handle_t **hptr) {
    uint32_t local_id = 1;
    if (adb_send_open(*hptr, local_id, "shell:") != 0) {
        LOGE("failed to send OPEN shell:");
        return -1;
    }
    pthread_t tid;
    struct reader_ctx rc;
    rc.hptr = hptr;
    rc.local_id = local_id;
    if (pthread_create(&tid, NULL, reader_thread, &rc) != 0) {
        LOGE("pthread_create failed");
        return -1;
    }
    /* forward stdin to WRTE */
    char buf[4096];
    ssize_t r;
    while (!stop_requested && (r = read(STDIN_FILENO, buf, sizeof(buf))) > 0) {
        if (adb_send_write(*hptr, local_id, buf, (uint32_t)r) != 0) {
            LOGE("failed to send WRTE");
            break;
        }
    }
    adb_send_close(*hptr, local_id);
    /* wait for reader to finish */
    while (reader_running && !stop_requested) usleep(100000);
    pthread_join(tid, NULL);
    return 0;
}

/* Execute single command via shell:cmd and print output (non-interactive) */
static int exec_command(usb_handle_t **hptr, const char *cmdline) {
    uint32_t local_id = 2;
    char service[1024];
    snprintf(service, sizeof(service), "shell:%s", cmdline);
    if (adb_send_open(*hptr, local_id, service) != 0) {
        LOGE("failed to send OPEN for command");
        return -1;
    }
    time_t start = time(NULL);
    while (!stop_requested) {
        struct amessage m;
        void *payload = NULL;
        int r = adb_read_packet(hptr, &m, &payload);
        if (r == -2) {
            LOGD("exec_command: device reopened; continue");
            continue;
        }
        if (r != 0) {
            LOGE("read_packet failed during exec");
            if (payload) free(payload);
            return -1;
        }
        if (m.command == A_WRTE) {
            if (payload && m.data_length) {
                fwrite(payload, 1, m.data_length, stdout);
                fflush(stdout);
            }
            adb_send_okay(*hptr, local_id, m.arg0);
        } else if (m.command == A_CLSE) {
            if (payload) free(payload);
            break;
        } else {
            /* ignore other messages */
        }
        if (payload) free(payload);
        if (time(NULL) - start > 30) {
            LOGE("command timeout");
            break;
        }
    }
    return 0;
}

/* Attempt to open device, handshake, and run action. Includes reconnect attempts on transient errors. */
static int run_on_device(usb_device_t *dev, const char *cmdline, int do_shell) {
    int attempts = 0;
    usb_handle_t *h = NULL;
    while (attempts < 12 && !stop_requested) {
        attempts++;
        LOGD("Attempt %d to open device %s", attempts, dev->devnode);
        h = usb_open_adb_device(dev);
        if (!h) {
            LOGD("open_adb_device failed on attempt %d", attempts);
            usleep(300 * 1000);
            continue;
        }
        usb_handle_t *hptr = h;
        int hs_attempts = 0;
        while (hs_attempts < 6 && !stop_requested) {
            hs_attempts++;
            int hs = adb_handshake(&hptr);
            if (hs == 0) {
                /* handshake succeeded; run action */
                int rc = 0;
                if (cmdline) rc = exec_command(&hptr, cmdline);
                else if (do_shell) rc = interactive_shell(&hptr);
                usb_close_handle(hptr);
                return rc;
            } else if (hs == -2) {
                /* reopened; retry handshake */
                LOGD("handshake reopened; retrying handshake");
                continue;
            } else {
                LOGE("handshake failed (attempt %d)", hs_attempts);
                break;
            }
        }
        /* handshake failed; try reset and reopen */
        LOGI("handshake failed; attempting reset and reopen");
        if (hptr) {
            try_usb_reset(hptr);
            usb_close_handle(hptr);
            h = NULL;
        }
        usleep(400 * 1000);
    }
    return -1;
}

/* Signal handler */
static void sigint_handler(int sig) {
    (void)sig;
    stop_requested = 1;
}

/* Main */
int main(int argc, char **argv) {
    const char *cmdline = NULL;
    int do_shell = 0;
    int do_list = 0;

    /* parse args */
    if (argc == 1) {
        do_list = 1; /* default to list when no args */
    }
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--list] [--shell] [--cmd \"command\"] [--quiet] [--verbose]\n", argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--list") == 0) {
            do_list = 1;
        } else if (strcmp(argv[i], "--shell") == 0) {
            do_shell = 1;
        } else if (strcmp(argv[i], "--cmd") == 0) {
            if (i + 1 < argc) cmdline = argv[++i];
            else { fprintf(stderr, "--cmd requires argument\n"); return 2; }
        } else if (strcmp(argv[i], "--quiet") == 0) {
            verbose = 0;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 2;
        } else {
            if (!cmdline) cmdline = argv[i];
        }
    }

    signal(SIGINT, sigint_handler);
    crc32_init();

    usb_device_t *list = usb_get_device_list();
    if (!list) {
        LOGE("No USB devices found or permission denied");
        return 1;
    }

    if (do_list) {
        printf("USB devices:\n");
        usb_print_devices(list);
    }

    /* If no action specified and defaulted to list, exit after listing */
    if (do_list && !do_shell && !cmdline) {
        usb_free_device_list(list);
        return 0;
    }

    /* Try to find an ADB-capable device and run action */
    usb_device_t *d = list;
    int ran = 0;
    while (d && !stop_requested) {
        LOGD("Trying device %s vid:pid %04x:%04x", d->devnode, d->idVendor, d->idProduct);
        int rc = run_on_device(d, cmdline, do_shell);
        if (rc == 0) {
            ran = 1;
            break;
        } else {
            LOGD("run_on_device failed for %s, trying next device", d->devnode);
        }
        d = d->next;
    }

    if (!ran) {
        LOGE("No ADB-capable device found or all attempts failed");
        usb_free_device_list(list);
        return 2;
    }

    usb_free_device_list(list);
    return 0;
}
