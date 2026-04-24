/*
 * adb_libusb_fixed.c
 *
 * Minimal ADB-over-USB client using libusb-1.0 with robust claim/error handling.
 *
 * Key fixes:
 * - Do not call libusb_release_interface unless claim succeeded.
 * - Only reattach kernel driver if we detached it earlier.
 * - Close handle immediately on claim/open failures and avoid using it.
 * - Treat LIBUSB_ERROR_NO_DEVICE from bulk transfers as device disconnect.
 *
 * Compile:
 *   gcc -O2 -Wall adb_libusb_fixed.c -o adb_libusb_fixed -lusb-1.0
 *
 * Run:
 *   sudo ./adb_libusb_fixed
 *
 * Limitations:
 * - No ADB AUTH implemented.
 * - Single channel only.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <libusb-1.0/libusb.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>
#include <time.h>

#define TIMEOUT_MS 5000
#define POLL_TIMEOUT_MS 200
#define MAX_PAYLOAD 8192
#define MAX_RETRIES 5
#define RETRY_DELAY_MS 300

/* ADB commands (ASCII) */
#define CMD_CNXN 0x4e584e43  /* 'CNXN' */
#define CMD_AUTH 0x48545541  /* 'AUTH' */
#define CMD_OPEN 0x4e45504f  /* 'OPEN' */
#define CMD_OKAY 0x59414b4f  /* 'OKAY' */
#define CMD_CLSE 0x45534c43  /* 'CLSE' */
#define CMD_WRTE 0x45545257  /* 'WRTE' */

struct adb_hdr {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t length;
    uint32_t checksum;
    uint32_t magic;
} __attribute__((packed));

static volatile int keep_running = 1;
static void sigint_handler(int s) { (void)s; keep_running = 0; }

/* checksum: sum of payload bytes */
static uint32_t adb_checksum(const uint8_t *data, uint32_t len) {
    uint32_t s = 0;
    for (uint32_t i = 0; i < len; ++i) s += data[i];
    return s;
}

/* send header and optional payload; returns 0 on success, negative on error */
static int send_packet(libusb_device_handle *h, unsigned char ep_out,
                       uint32_t cmd, uint32_t a0, uint32_t a1,
                       const uint8_t *payload, uint32_t len) {
    struct adb_hdr hdr;
    hdr.command = cmd;
    hdr.arg0 = a0;
    hdr.arg1 = a1;
    hdr.length = len;
    hdr.checksum = adb_checksum(payload, len);
    hdr.magic = cmd ^ 0xFFFFFFFF;

    int transferred;
    int r = libusb_bulk_transfer(h, ep_out, (unsigned char*)&hdr, sizeof(hdr), &transferred, TIMEOUT_MS);
    if (r) {
        if (r == LIBUSB_ERROR_NO_DEVICE) return -2;
        fprintf(stderr, "send header failed: %d (%d)\n", r, transferred);
        return -1;
    }
    if (transferred != (int)sizeof(hdr)) {
        fprintf(stderr, "send header short transfer %d\n", transferred);
        return -1;
    }
    if (len) {
        r = libusb_bulk_transfer(h, ep_out, (unsigned char*)payload, len, &transferred, TIMEOUT_MS);
        if (r) {
            if (r == LIBUSB_ERROR_NO_DEVICE) return -2;
            fprintf(stderr, "send payload failed: %d (%d)\n", r, transferred);
            return -1;
        }
        if (transferred != (int)len) {
            fprintf(stderr, "send payload short transfer %d\n", transferred);
            return -1;
        }
    }
    return 0;
}

/* read header then payload; returns 0 on success, -1 on other error, -2 on device disconnect */
static int read_packet(libusb_device_handle *h, unsigned char ep_in,
                       struct adb_hdr *hdr_out, uint8_t **payload_out) {
    int transferred;
    int r = libusb_bulk_transfer(h, ep_in, (unsigned char*)hdr_out, sizeof(*hdr_out), &transferred, TIMEOUT_MS);
    if (r) {
        if (r == LIBUSB_ERROR_NO_DEVICE) return -2;
        return -1;
    }
    if (transferred != (int)sizeof(*hdr_out)) return -1;
    uint32_t len = hdr_out->length;
    if (len) {
        if (len > MAX_PAYLOAD) {
            fprintf(stderr, "payload too large: %u\n", len);
            return -1;
        }
        uint8_t *buf = malloc(len + 1);
        if (!buf) return -1;
        r = libusb_bulk_transfer(h, ep_in, buf, len, &transferred, TIMEOUT_MS);
        if (r) {
            free(buf);
            if (r == LIBUSB_ERROR_NO_DEVICE) return -2;
            return -1;
        }
        if (transferred != (int)len) {
            free(buf);
            return -1;
        }
        buf[len] = 0;
        *payload_out = buf;
    } else {
        *payload_out = NULL;
    }
    return 0;
}

/* Sleep ms */
static void msleep(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000;
    nanosleep(&ts, NULL);
}

/* Try to find and claim an ADB-like interface with retries.
 * Returns 0 and fills out_handle/out_ep_in/out_ep_out/out_ifnum on success.
 * On failure returns -1.
 */
static int find_and_claim_adb_with_retries(libusb_context *ctx,
                              libusb_device_handle **out_handle,
                              unsigned char *out_ep_in,
                              unsigned char *out_ep_out,
                              int *out_ifnum) {
    for (int attempt = 1; attempt <= MAX_RETRIES; ++attempt) {
        libusb_device **list = NULL;
        ssize_t cnt = libusb_get_device_list(ctx, &list);
        if (cnt < 0) return -1;

        int found = 0;
        for (ssize_t i = 0; i < cnt && !found; ++i) {
            libusb_device *dev = list[i];
            struct libusb_device_descriptor desc;
            if (libusb_get_device_descriptor(dev, &desc) != 0) continue;

            libusb_device_handle *handle = NULL;
            int r = libusb_open(dev, &handle);
            if (r) {
                printf("Device %04x:%04x bus %u dev %u\n  cannot open device (permissions?)\n",
                       desc.idVendor, desc.idProduct,
                       libusb_get_bus_number(dev), libusb_get_device_address(dev));
                continue;
            }

            struct libusb_config_descriptor *cfg = NULL;
            if (libusb_get_active_config_descriptor(dev, &cfg) != 0) {
                libusb_close(handle);
                continue;
            }

            for (int ifn = 0; ifn < cfg->bNumInterfaces && !found; ++ifn) {
                const struct libusb_interface *iface = &cfg->interface[ifn];
                for (int alt = 0; alt < iface->num_altsetting && !found; ++alt) {
                    const struct libusb_interface_descriptor *id = &iface->altsetting[alt];
                    int has_bulk_in = 0, has_bulk_out = 0;
                    unsigned char ep_in = 0, ep_out = 0;
                    for (int e = 0; e < id->bNumEndpoints; ++e) {
                        const struct libusb_endpoint_descriptor *ed = &id->endpoint[e];
                        if ((ed->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK) {
                            if (ed->bEndpointAddress & LIBUSB_ENDPOINT_IN) { has_bulk_in = 1; ep_in = ed->bEndpointAddress; }
                            else { has_bulk_out = 1; ep_out = ed->bEndpointAddress; }
                        }
                    }
                    if (id->bInterfaceClass == 0xFF && has_bulk_in && has_bulk_out) {
                        printf("Device %04x:%04x bus %u dev %u\n",
                               desc.idVendor, desc.idProduct,
                               libusb_get_bus_number(dev), libusb_get_device_address(dev));
                        printf("  -> Candidate ADB interface found (interface %d) attempt %d/%d\n",
                               id->bInterfaceNumber, attempt, MAX_RETRIES);

                        int detached = 0;
                        if (libusb_kernel_driver_active(handle, id->bInterfaceNumber) == 1) {
                            printf("    kernel driver active on interface %d, detaching...\n", id->bInterfaceNumber);
                            r = libusb_detach_kernel_driver(handle, id->bInterfaceNumber);
                            if (r != 0) {
                                fprintf(stderr, "    libusb_detach_kernel_driver failed: %d\n", r);
                            } else {
                                detached = 1;
                                printf("    detached kernel driver\n");
                            }
                        }

                        r = libusb_claim_interface(handle, id->bInterfaceNumber);
                        if (r != 0) {
                            fprintf(stderr, "    libusb_claim_interface(%d) failed: %d\n", id->bInterfaceNumber, r);
                            /* Clean up: if we detached earlier, reattach; then close handle */
                            if (detached) {
                                int ar = libusb_attach_kernel_driver(handle, id->bInterfaceNumber);
                                if (ar == 0) {
                                    printf("    reattached kernel driver after failed claim\n");
                                }
                            }
                            libusb_close(handle);
                            continue;
                        }

                        /* Success: record state and return */
                        printf("    interface %d claimed, endpoints IN=0x%02x OUT=0x%02x\n",
                               id->bInterfaceNumber, ep_in, ep_out);

                        *out_handle = handle;
                        *out_ep_in = ep_in;
                        *out_ep_out = ep_out;
                        *out_ifnum = id->bInterfaceNumber;
                        found = 1;
                        break;
                    }
                }
            }

            if (!found) {
                libusb_free_config_descriptor(cfg);
                libusb_close(handle);
            } else {
                libusb_free_config_descriptor(cfg);
                break;
            }
        }

        libusb_free_device_list(list, 1);

        if (found) return 0;

        if (attempt < MAX_RETRIES) {
            fprintf(stderr, "ADB interface not claimed; retrying in %d ms...\n", RETRY_DELAY_MS);
            msleep(RETRY_DELAY_MS);
        }
    }

    return -1;
}

int main(void) {
    signal(SIGINT, sigint_handler);
    libusb_context *ctx = NULL;
    libusb_device_handle *handle = NULL;
    unsigned char ep_in = 0, ep_out = 0;
    int ifnum = -1;

    if (libusb_init(&ctx) != 0) {
        fprintf(stderr, "libusb_init failed\n");
        return 1;
    }
    libusb_set_option(ctx, LIBUSB_OPTION_LOG_LEVEL, LIBUSB_LOG_LEVEL_NONE);

    if (find_and_claim_adb_with_retries(ctx, &handle, &ep_in, &ep_out, &ifnum) != 0) {
        fprintf(stderr, "No ADB-like interface found or claim failed after retries. Ensure USB debugging is enabled and device is stable.\n");
        libusb_exit(ctx);
        return 2;
    }

    printf("Starting ADB handshake...\n");

    const char *cnxn_payload = "host::\0";
    if (send_packet(handle, ep_out, CMD_CNXN, 0x01000000, 4096,
                    (const uint8_t*)cnxn_payload, (uint32_t)strlen(cnxn_payload)+1) != 0) {
        fprintf(stderr, "Failed to send CNXN\n");
        goto cleanup;
    }

    struct adb_hdr hdr;
    uint8_t *payload = NULL;
    int rr = read_packet(handle, ep_in, &hdr, &payload);
    if (rr == -2) {
        fprintf(stderr, "Device disconnected while waiting for CNXN response\n");
        goto cleanup;
    } else if (rr != 0) {
        fprintf(stderr, "Failed to read CNXN response\n");
        goto cleanup;
    }

    if (hdr.command == CMD_AUTH) {
        fprintf(stderr, "Device requested AUTH; this program does not implement ADB auth.\n");
        if (payload) free(payload);
        goto cleanup;
    } else if (hdr.command == CMD_CNXN) {
        printf("Received CNXN from device\n");
        if (payload) {
            printf("  device payload: %s\n", payload);
            free(payload);
        }
    } else {
        printf("Received unexpected command 0x%08x\n", hdr.command);
        if (payload) free(payload);
    }

    const char *service = "shell:\0";
    uint32_t local_id = 1;
    if (send_packet(handle, ep_out, CMD_OPEN, local_id, 0, (const uint8_t*)service, (uint32_t)strlen(service)+1) != 0) {
        fprintf(stderr, "Failed to send OPEN\n");
        goto cleanup;
    }

    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    while (keep_running) {
        uint8_t *pl = NULL;
        int r = read_packet(handle, ep_in, &hdr, &pl);
        if (r == -2) {
            fprintf(stderr, "Device disconnected during session\n");
            if (pl) free(pl);
            break;
        } else if (r == 0) {
            if (hdr.command == CMD_WRTE) {
                if (pl && hdr.length) {
                    fwrite(pl, 1, hdr.length, stdout);
                    fflush(stdout);
                }
                /* send OKAY back */
                if (send_packet(handle, ep_out, CMD_OKAY, hdr.arg1, hdr.arg0, NULL, 0) < 0) {
                    fprintf(stderr, "Failed to send OKAY\n");
                    if (pl) free(pl);
                    break;
                }
                if (pl) free(pl);
            } else if (hdr.command == CMD_OKAY) {
                if (pl) free(pl);
            } else if (hdr.command == CMD_CLSE) {
                /* remote closed; reply CLSE and break */
                send_packet(handle, ep_out, CMD_CLSE, hdr.arg1, hdr.arg0, NULL, 0);
                if (pl) free(pl);
                break;
            } else {
                if (pl) free(pl);
            }
        }

        int p = poll(fds, 1, POLL_TIMEOUT_MS);
        if (p > 0 && (fds[0].revents & POLLIN)) {
            uint8_t buf[1024];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                if (send_packet(handle, ep_out, CMD_WRTE, local_id, 0, buf, (uint32_t)n) != 0) {
                    fprintf(stderr, "Failed to send WRTE\n");
                    break;
                }
            } else if (n == 0) {
                send_packet(handle, ep_out, CMD_CLSE, local_id, 0, NULL, 0);
                break;
            } else {
                if (errno == EINTR) continue;
                break;
            }
        }
        usleep(1000);
    }

    printf("\nExiting interactive session\n");

cleanup:
    if (handle) {
        /* Only release interface if it was successfully claimed earlier.
         * We know it was claimed because find_and_claim_adb_with_retries returned success.
         */
        if (ifnum >= 0) {
            int r = libusb_release_interface(handle, ifnum);
            if (r != 0) {
                fprintf(stderr, "libusb_release_interface returned %d\n", r);
            }
            /* best-effort reattach kernel driver; ignore errors */
            libusb_attach_kernel_driver(handle, ifnum);
        }
        libusb_close(handle);
    }
    libusb_exit(ctx);
    return 0;
}
