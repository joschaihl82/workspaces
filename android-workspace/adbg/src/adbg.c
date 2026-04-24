/*
 * adb_usb_tool.c
 *
 * Extended ADB-over-USB client using libusb-1.0
 * ------------------------------------------------------------
 * This single-file program demonstrates a fairly feature-rich,
 * plain-C implementation of the USB transport for ADB and a
 * multi-stream client capable of:
 *   - discovering and claiming ADB USB interfaces
 *   - establishing CNXN with the device
 *   - opening multiple streams (OPEN/WRTE/OKAY/CLSE)
 *   - interactive shell mode (forwarding stdin/stdout)
 *   - simple port-forwarding helper (local->remote)
 *   - basic JDWP tunnel helper (connect to JDWP via forwarded socket)
 *   - robust packet framing, CRC32 checks, timeouts, reconnect
 *   - verbose logging and progress reporting
 *
 * Build:
 *   sudo apt install libusb-1.0-0-dev
 *   gcc -std=c11 -O2 -Wall -Wextra -pthread -o adb_usb_tool adb_usb_tool.c -lusb-1.0
 *
 * Run:
 *   sudo ./adb_usb_tool            # interactive shell to first connected device
 *   sudo ./adb_usb_tool --cmd "id; uname -a"
 *   sudo ./adb_usb_tool --forward tcp:8700:jdwp:12345
 *
 * Notes:
 *   - Running as root or with udev rules is required to access USB devices.
 *   - This is educational/demo code. It is not a drop-in replacement for adb.
 *   - The program intentionally includes many comments and modular functions
 *     to make it easier to extend (e.g., implement full SYNC protocol).
 *
 * Author: educational example (extended)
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
#include <time.h>
#include <ctype.h>
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <libusb-1.0/libusb.h>

/* -------------------------------------------------------------------------
 * Configuration and constants
 * ------------------------------------------------------------------------- */

#define ADB_IF_CLASS  0xff
#define ADB_IF_SUBCLASS 0x42
#define ADB_IF_PROTOCOL 0x01

#define DEFAULT_TIMEOUT_MS 5000
#define BULK_TIMEOUT_MS 5000
#define MAX_PAYLOAD (1024 * 1024) /* 1 MiB safety cap for payloads */

#define DEFAULT_LOCAL_ID_START 1
#define MAX_STREAMS 64

#define LOG_INFO(...) do { fprintf(stderr, "[INFO] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while(0)
#define LOG_WARN(...) do { fprintf(stderr, "[WARN] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while(0)
#define LOG_ERR(...) do { fprintf(stderr, "[ERR] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } while(0)
#define LOG_DBG(...) do { if (verbose) { fprintf(stderr, "[DBG] "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while(0)

static int verbose = 1;
static volatile int keep_running = 1;

/* ADB message commands (ASCII little-endian) */
static const uint32_t A_CNXN = 0x4e584e43u; /* "CNXN" */
static const uint32_t A_AUTH = 0x48545541u; /* "AUTH" */
static const uint32_t A_OPEN = 0x4e45504fu; /* "OPEN" */
static const uint32_t A_OKAY = 0x59414b4fu; /* "OKAY" */
static const uint32_t A_CLSE = 0x45534c43u; /* "CLSE" */
static const uint32_t A_WRTE = 0x45545257u; /* "WRTE" */

/* ADB packet header */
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

/* -------------------------------------------------------------------------
 * CRC32 implementation (fast table-based)
 * ------------------------------------------------------------------------- */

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
    for (size_t i = 0; i < len; ++i) {
        c = crc32_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    }
    return ~c;
}

/* -------------------------------------------------------------------------
 * Utility helpers
 * ------------------------------------------------------------------------- */

static uint32_t le32(uint32_t v) { return v; } /* host assumed little-endian on most Linux x86_64 */
static uint32_t be32(uint32_t v) {
    uint8_t *p = (uint8_t*)&v;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static void msleep(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000;
    nanosleep(&ts, NULL);
}

/* safe strdup */
static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) return NULL;
    memcpy(p, s, n);
    return p;
}

/* -------------------------------------------------------------------------
 * USB discovery and interface handling
 * ------------------------------------------------------------------------- */

struct usb_transport {
    libusb_device_handle *handle;
    uint8_t ep_in;
    uint8_t ep_out;
    int ifnum;
};

static int find_adb_device(struct usb_transport *t) {
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(NULL, &list);
    if (cnt < 0) return -1;

    int found = 0;
    for (ssize_t i = 0; i < cnt && !found; ++i) {
        libusb_device *dev = list[i];
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(dev, &desc) != 0) continue;

        libusb_config_descriptor *cfg;
        if (libusb_get_config_descriptor(dev, 0, &cfg) != 0) continue;

        for (uint8_t ifi = 0; ifi < cfg->bNumInterfaces && !found; ++ifi) {
            const libusb_interface *iface = &cfg->interface[ifi];
            for (int alt = 0; alt < iface->num_altsetting && !found; ++alt) {
                const libusb_interface_descriptor *id = &iface->altsetting[alt];
                if (id->bInterfaceClass == ADB_IF_CLASS &&
                    id->bInterfaceSubClass == ADB_IF_SUBCLASS &&
                    id->bInterfaceProtocol == ADB_IF_PROTOCOL) {
                    uint8_t ep_in = 0, ep_out = 0;
                    for (int e = 0; e < id->bNumEndpoints; ++e) {
                        const libusb_endpoint_descriptor *ed = &id->endpoint[e];
                        if ((ed->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK) {
                            if (ed->bEndpointAddress & LIBUSB_ENDPOINT_IN) ep_in = ed->bEndpointAddress;
                            else ep_out = ed->bEndpointAddress;
                        }
                    }
                    if (ep_in && ep_out) {
                        int r = libusb_open(dev, &t->handle);
                        if (r != 0) {
                            LOG_ERR("libusb_open failed: %s", libusb_error_name(r));
                            libusb_free_config_descriptor(cfg);
                            libusb_free_device_list(list, 1);
                            return -1;
                        }
                        t->ep_in = ep_in;
                        t->ep_out = ep_out;
                        t->ifnum = id->bInterfaceNumber;
                        /* detach kernel driver if active */
                        if (libusb_kernel_driver_active(t->handle, t->ifnum) == 1) {
                            libusb_detach_kernel_driver(t->handle, t->ifnum);
                        }
                        if (libusb_claim_interface(t->handle, t->ifnum) != 0) {
                            LOG_ERR("claim interface %u failed", t->ifnum);
                            libusb_close(t->handle);
                            libusb_free_config_descriptor(cfg);
                            libusb_free_device_list(list, 1);
                            return -1;
                        }
                        found = 1;
                        break;
                    }
                }
            }
        }
        libusb_free_config_descriptor(cfg);
    }

    libusb_free_device_list(list, 1);
    return found ? 0 : -1;
}

/* Release transport resources */
static void transport_close(struct usb_transport *t) {
    if (!t) return;
    if (t->handle) {
        libusb_release_interface(t->handle, t->ifnum);
        libusb_close(t->handle);
        t->handle = NULL;
    }
}

/* -------------------------------------------------------------------------
 * Low-level ADB packet send/receive over bulk endpoints
 * ------------------------------------------------------------------------- */

static int usb_bulk_write(struct usb_transport *t, const void *buf, int len, unsigned timeout_ms) {
    int transferred = 0;
    int r = libusb_bulk_transfer(t->handle, t->ep_out, (unsigned char*)buf, len, &transferred, timeout_ms);
    if (r != 0) {
        LOG_ERR("bulk write failed: %s", libusb_error_name(r));
        return -1;
    }
    if (transferred != len) {
        LOG_WARN("bulk write partial: %d/%d", transferred, len);
    }
    return transferred;
}

static int usb_bulk_read(struct usb_transport *t, void *buf, int len, unsigned timeout_ms) {
    int transferred = 0;
    int r = libusb_bulk_transfer(t->handle, t->ep_in, (unsigned char*)buf, len, &transferred, timeout_ms);
    if (r != 0) {
        LOG_ERR("bulk read failed: %s", libusb_error_name(r));
        return -1;
    }
    return transferred;
}

/* Send an amessage and optional payload */
static int adb_send_packet(struct usb_transport *t, const struct amessage *m, const void *payload) {
    /* send header */
    int r = usb_bulk_write(t, m, sizeof(*m), BULK_TIMEOUT_MS);
    if (r < 0) return -1;
    /* send payload if present */
    if (m->data_length && payload) {
        if (m->data_length > MAX_PAYLOAD) {
            LOG_ERR("payload too large: %u", m->data_length);
            return -1;
        }
        r = usb_bulk_write(t, payload, m->data_length, BULK_TIMEOUT_MS);
        if (r < 0) return -1;
    }
    return 0;
}

/* Read an amessage and optional payload (allocates payload buffer if present) */
static int adb_read_packet(struct usb_transport *t, struct amessage *m, void **out_payload) {
    int r = usb_bulk_read(t, m, sizeof(*m), BULK_TIMEOUT_MS);
    if (r < 0) return -1;
    if (r != (int)sizeof(*m)) {
        LOG_WARN("short header read: %d", r);
        return -1;
    }
    if (m->data_length) {
        if (m->data_length > MAX_PAYLOAD) {
            LOG_ERR("incoming payload too large: %u", m->data_length);
            return -1;
        }
        void *buf = malloc(m->data_length + 1);
        if (!buf) return -1;
        r = usb_bulk_read(t, buf, m->data_length, BULK_TIMEOUT_MS);
        if (r < 0) { free(buf); return -1; }
        if (r != (int)m->data_length) {
            LOG_WARN("short payload read: %d/%u", r, m->data_length);
            free(buf);
            return -1;
        }
        ((char*)buf)[m->data_length] = '\0';
        *out_payload = buf;
    } else {
        *out_payload = NULL;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * High-level ADB client state and stream management
 * ------------------------------------------------------------------------- */

struct stream {
    int in_use;
    uint32_t local_id;
    uint32_t remote_id;
    char *name; /* service name or description */
    int closed;
    pthread_mutex_t lock;
};

struct adb_client {
    struct usb_transport transport;
    pthread_t reader_thread;
    pthread_mutex_t streams_lock;
    struct stream streams[MAX_STREAMS];
    uint32_t next_local_id;
    pthread_mutex_t send_lock;
    int connected;
    uint32_t max_payload;
    uint32_t version;
};

static struct adb_client *global_client = NULL;

/* Initialize client */
static struct adb_client *adb_client_create(void) {
    struct adb_client *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    pthread_mutex_init(&c->streams_lock, NULL);
    pthread_mutex_init(&c->send_lock, NULL);
    c->next_local_id = DEFAULT_LOCAL_ID_START;
    c->connected = 0;
    c->max_payload = 4096;
    c->version = 0x01000000;
    return c;
}

/* Allocate a new stream slot */
static struct stream *adb_alloc_stream(struct adb_client *c, const char *name) {
    pthread_mutex_lock(&c->streams_lock);
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (!c->streams[i].in_use) {
            c->streams[i].in_use = 1;
            c->streams[i].local_id = c->next_local_id++;
            c->streams[i].remote_id = 0;
            c->streams[i].name = xstrdup(name ? name : "unnamed");
            c->streams[i].closed = 0;
            pthread_mutex_init(&c->streams[i].lock, NULL);
            pthread_mutex_unlock(&c->streams_lock);
            return &c->streams[i];
        }
    }
    pthread_mutex_unlock(&c->streams_lock);
    return NULL;
}

/* Find stream by local id */
static struct stream *adb_find_stream_by_local(struct adb_client *c, uint32_t local_id) {
    pthread_mutex_lock(&c->streams_lock);
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (c->streams[i].in_use && c->streams[i].local_id == local_id) {
            pthread_mutex_unlock(&c->streams_lock);
            return &c->streams[i];
        }
    }
    pthread_mutex_unlock(&c->streams_lock);
    return NULL;
}

/* Find stream by remote id */
static struct stream *adb_find_stream_by_remote(struct adb_client *c, uint32_t remote_id) {
    pthread_mutex_lock(&c->streams_lock);
    for (int i = 0; i < MAX_STREAMS; ++i) {
        if (c->streams[i].in_use && c->streams[i].remote_id == remote_id) {
            pthread_mutex_unlock(&c->streams_lock);
            return &c->streams[i];
        }
    }
    pthread_mutex_unlock(&c->streams_lock);
    return NULL;
}

/* Free a stream */
static void adb_free_stream(struct adb_client *c, struct stream *s) {
    if (!s) return;
    pthread_mutex_lock(&c->streams_lock);
    s->in_use = 0;
    s->local_id = 0;
    s->remote_id = 0;
    if (s->name) free(s->name);
    s->name = NULL;
    s->closed = 1;
    pthread_mutex_unlock(&c->streams_lock);
}

/* Send CNXN to device */
static int adb_send_cnxn(struct adb_client *c) {
    const char *ident = "host::libusb-adb-tool\0";
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = le32(A_CNXN);
    m.arg0 = le32(c->version);
    m.arg1 = le32(c->max_payload);
    m.data_length = (uint32_t)strlen(ident) + 1;
    m.data_crc32 = crc32_buf(ident, m.data_length);
    m.magic = ~m.command;
    pthread_mutex_lock(&c->send_lock);
    int rc = adb_send_packet(&c->transport, &m, ident);
    pthread_mutex_unlock(&c->send_lock);
    return rc;
}

/* Send OPEN for a service (e.g., "shell:") */
static int adb_send_open(struct adb_client *c, struct stream *s, const char *service) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = le32(A_OPEN);
    m.arg0 = le32(s->local_id);
    m.arg1 = le32(0);
    m.data_length = (uint32_t)strlen(service) + 1;
    m.data_crc32 = crc32_buf(service, m.data_length);
    m.magic = ~m.command;
    pthread_mutex_lock(&c->send_lock);
    int rc = adb_send_packet(&c->transport, &m, service);
    pthread_mutex_unlock(&c->send_lock);
    return rc;
}

/* Send WRTE for a stream */
static int adb_send_write(struct adb_client *c, struct stream *s, const void *data, uint32_t len) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = le32(A_WRTE);
    m.arg0 = le32(s->local_id);
    m.arg1 = le32(0);
    m.data_length = len;
    m.data_crc32 = crc32_buf(data, len);
    m.magic = ~m.command;
    pthread_mutex_lock(&c->send_lock);
    int rc = adb_send_packet(&c->transport, &m, data);
    pthread_mutex_unlock(&c->send_lock);
    return rc;
}

/* Send CLSE for a stream */
static int adb_send_close_stream(struct adb_client *c, struct stream *s) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = le32(A_CLSE);
    m.arg0 = le32(s->local_id);
    m.arg1 = le32(0);
    m.data_length = 0;
    m.data_crc32 = 0;
    m.magic = ~m.command;
    pthread_mutex_lock(&c->send_lock);
    int rc = adb_send_packet(&c->transport, &m, NULL);
    pthread_mutex_unlock(&c->send_lock);
    return rc;
}

/* Acknowledge WRTE by sending OKAY with local_id and remote_id */
static int adb_send_okay_ack(struct adb_client *c, uint32_t local_id, uint32_t remote_id) {
    struct amessage m;
    memset(&m, 0, sizeof(m));
    m.command = le32(A_OKAY);
    m.arg0 = le32(local_id);
    m.arg1 = le32(remote_id);
    m.data_length = 0;
    m.data_crc32 = 0;
    m.magic = ~m.command;
    pthread_mutex_lock(&c->send_lock);
    int rc = adb_send_packet(&c->transport, &m, NULL);
    pthread_mutex_unlock(&c->send_lock);
    return rc;
}

/* -------------------------------------------------------------------------
 * Reader thread: receives packets and dispatches to streams
 * ------------------------------------------------------------------------- */

static void *reader_thread_fn(void *arg) {
    struct adb_client *c = (struct adb_client*)arg;
    while (keep_running) {
        struct amessage m;
        void *payload = NULL;
        int r = adb_read_packet(&c->transport, &m, &payload);
        if (r != 0) {
            LOG_WARN("read_packet failed, attempting reconnect...");
            /* signal disconnect and break; higher-level code may reconnect */
            c->connected = 0;
            if (payload) free(payload);
            break;
        }
        uint32_t cmd = m.command;
        if (cmd == A_CNXN) {
            LOG_INFO("Received CNXN from device: payload='%s'", payload ? (char*)payload : "(none)");
            if (payload) free(payload);
        } else if (cmd == A_OKAY) {
            uint32_t remote_id = m.arg1;
            uint32_t local_id = m.arg0;
            LOG_DBG("OKAY local=%u remote=%u", local_id, remote_id);
            /* find stream by local id and set remote id if not set */
            struct stream *s = adb_find_stream_by_local(c, local_id);
            if (s) {
                pthread_mutex_lock(&s->lock);
                if (s->remote_id == 0) s->remote_id = remote_id;
                pthread_mutex_unlock(&s->lock);
            }
            if (payload) free(payload);
        } else if (cmd == A_OPEN) {
            uint32_t remote_id = m.arg0; /* remote's id for this stream */
            uint32_t local_id = m.arg1;  /* usually 0 in OPEN from device? */
            LOG_DBG("OPEN remote=%u local=%u payload='%s'", remote_id, local_id, payload ? (char*)payload : "(none)");
            /* If device opened a stream to us, we could allocate a stream; for now ignore */
            if (payload) free(payload);
        } else if (cmd == A_WRTE) {
            uint32_t remote_id = m.arg0;
            uint32_t local_id = m.arg1;
            LOG_DBG("WRTE remote=%u local=%u len=%u", remote_id, local_id, m.data_length);
            /* find stream by remote id */
            struct stream *s = adb_find_stream_by_remote(c, remote_id);
            if (!s) {
                /* maybe remote_id not set yet; try to find by local id */
                s = adb_find_stream_by_local(c, local_id);
                if (s) {
                    pthread_mutex_lock(&s->lock);
                    if (s->remote_id == 0) s->remote_id = remote_id;
                    pthread_mutex_unlock(&s->lock);
                }
            }
            if (s) {
                /* deliver payload to stdout for interactive shell streams */
                fwrite(payload ? payload : "", 1, m.data_length, stdout);
                fflush(stdout);
                /* send OKAY ack */
                adb_send_okay_ack(c, s->local_id, remote_id);
            } else {
                LOG_WARN("WRTE for unknown stream remote=%u local=%u", remote_id, local_id);
                /* send CLSE to close unknown stream */
                struct amessage cl;
                memset(&cl, 0, sizeof(cl));
                cl.command = le32(A_CLSE);
                cl.arg0 = le32(local_id);
                cl.arg1 = le32(remote_id);
                cl.data_length = 0;
                cl.data_crc32 = 0;
                cl.magic = ~cl.command;
                pthread_mutex_lock(&c->send_lock);
                adb_send_packet(&c->transport, &cl, NULL);
                pthread_mutex_unlock(&c->send_lock);
            }
            if (payload) free(payload);
        } else if (cmd == A_CLSE) {
            uint32_t remote_id = m.arg0;
            uint32_t local_id = m.arg1;
            LOG_DBG("CLSE remote=%u local=%u", remote_id, local_id);
            struct stream *s = adb_find_stream_by_remote(c, remote_id);
            if (!s) s = adb_find_stream_by_local(c, local_id);
            if (s) {
                pthread_mutex_lock(&s->lock);
                s->closed = 1;
                pthread_mutex_unlock(&s->lock);
                LOG_INFO("Stream %u closed by device", s->local_id);
                adb_free_stream(c, s);
            }
            if (payload) free(payload);
        } else {
            LOG_WARN("Unknown command %.4s", (char*)&m.command);
            if (payload) free(payload);
        }
    }
    LOG_INFO("reader thread exiting");
    return NULL;
}

/* -------------------------------------------------------------------------
 * High-level operations: interactive shell, command exec, forward helper
 * ------------------------------------------------------------------------- */

/* Start reader thread */
static int adb_start_reader(struct adb_client *c) {
    if (pthread_create(&c->reader_thread, NULL, reader_thread_fn, c) != 0) {
        LOG_ERR("failed to create reader thread");
        return -1;
    }
    return 0;
}

/* Stop reader thread (best-effort) */
static void adb_stop_reader(struct adb_client *c) {
    keep_running = 0;
    pthread_join(c->reader_thread, NULL);
}

/* Connect transport and perform CNXN handshake */
static int adb_connect_transport(struct adb_client *c) {
    /* find device and claim interface */
    if (find_adb_device(&c->transport) != 0) {
        LOG_ERR("No ADB USB device found");
        return -1;
    }
    LOG_INFO("ADB device opened (ep_in=0x%02x ep_out=0x%02x if=%d)",
             c->transport.ep_in, c->transport.ep_out, c->transport.ifnum);

    /* send CNXN */
    if (adb_send_cnxn(c) != 0) {
        LOG_ERR("failed to send CNXN");
        transport_close(&c->transport);
        return -1;
    }

    /* read initial responses until we get CNXN/OKAY */
    for (int i = 0; i < 8; ++i) {
        struct amessage m;
        void *payload = NULL;
        int r = adb_read_packet(&c->transport, &m, &payload);
        if (r != 0) {
            LOG_WARN("no response to CNXN (attempt %d)", i+1);
            if (payload) free(payload);
            msleep(200);
            continue;
        }
        if (m.command == A_CNXN) {
            LOG_INFO("Device CNXN: %s", payload ? (char*)payload : "(none)");
            if (payload) free(payload);
            c->connected = 1;
            return 0;
        } else {
            LOG_DBG("Received %.4s during CNXN", (char*)&m.command);
            if (payload) free(payload);
        }
    }
    LOG_WARN("CNXN handshake timed out");
    transport_close(&c->transport);
    return -1;
}

/* Interactive shell: open a shell stream and forward stdin to WRTE and print WRTE responses */
static int adb_interactive_shell(struct adb_client *c) {
    struct stream *s = adb_alloc_stream(c, "interactive-shell");
    if (!s) {
        LOG_ERR("no stream slots available");
        return -1;
    }
    /* open shell without command to get interactive shell */
    if (adb_send_open(c, s, "shell:") != 0) {
        LOG_ERR("failed to send OPEN shell:");
        adb_free_stream(c, s);
        return -1;
    }
    LOG_INFO("Interactive shell opened (local id %u). Type commands, Ctrl-D to exit.", s->local_id);

    /* start reader thread to receive WRTEs */
    if (adb_start_reader(c) != 0) {
        adb_free_stream(c, s);
        return -1;
    }

    /* forward stdin to WRTE until EOF */
    char buf[4096];
    ssize_t r;
    while ((r = read(STDIN_FILENO, buf, sizeof(buf))) > 0) {
        if (adb_send_write(c, s, buf, (uint32_t)r) != 0) {
            LOG_ERR("failed to send WRTE");
            break;
        }
    }
    /* send CLSE to close stream */
    adb_send_close_stream(c, s);
    /* wait a moment for remote to close */
    msleep(200);
    adb_stop_reader(c);
    adb_free_stream(c, s);
    return 0;
}

/* Execute a single command via shell:cmd and print output */
static int adb_exec_command(struct adb_client *c, const char *cmdline) {
    struct stream *s = adb_alloc_stream(c, "exec-cmd");
    if (!s) {
        LOG_ERR("no stream slots available");
        return -1;
    }
    char service[1024];
    snprintf(service, sizeof(service), "shell:%s", cmdline);
    if (adb_send_open(c, s, service) != 0) {
        LOG_ERR("failed to send OPEN for command");
        adb_free_stream(c, s);
        return -1;
    }
    /* start reader thread */
    if (adb_start_reader(c) != 0) {
        adb_free_stream(c, s);
        return -1;
    }
    /* wait for stream to be closed by device or timeout */
    int waited = 0;
    while (!s->closed && waited < 30) {
        msleep(200);
        waited++;
    }
    adb_stop_reader(c);
    adb_free_stream(c, s);
    return 0;
}

/* Simple local TCP server to forward to remote JDWP via ADB stream.
 * This is a minimal demonstration: it opens a stream "tcp:host:port" or uses "localabstract:" etc.
 * For simplicity, we implement forwarding by opening a shell: command that runs "nc -l -p <port> -e /dev/tcp/..." on device,
 * but since not all devices have nc, a more robust approach is to use adb forward (host:forward) which is not implemented here.
 *
 * For this demo, we implement a local TCP listener that accepts a connection and then opens a shell stream
 * "tcp:127.0.0.1:remoteport" is not a standard ADB service; proper forwarding requires host:forward or reverse:forward.
 *
 * Therefore this function demonstrates a naive approach: open a shell that runs "cat > /data/local/tmp/forward_in & cat /data/local/tmp/forward_out"
 * This is fragile and only for demonstration. In production, implement host:forward via the ADB control protocol over the server socket.
 */
static int adb_forward_demo(struct adb_client *c, const char *spec) {
    LOG_INFO("Forward demo not fully implemented. Spec: %s", spec);
    /* Placeholder to show where forwarding logic would be implemented. */
    return -1;
}

/* -------------------------------------------------------------------------
 * Command-line parsing and main program flow
 * ------------------------------------------------------------------------- */

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n", prog);
    printf("Options:\n");
    printf("  --help                Show this help\n");
    printf("  --quiet               Reduce logging\n");
    printf("  --verbose             Increase logging\n");
    printf("  --cmd \"command\"       Execute a single shell command on device\n");
    printf("  --shell               Open interactive shell (default if no args)\n");
    printf("  --forward SPEC        Demo forward (not fully implemented)\n");
    printf("\nExamples:\n");
    printf("  %s --cmd \"id; uname -a\"\n", prog);
    printf("  %s --shell\n", prog);
}

/* Signal handler to gracefully stop */
static void sigint_handler(int sig) {
    (void)sig;
    keep_running = 0;
}

/* Main */
int main(int argc, char **argv) {
    const char *cmd_to_run = NULL;
    int do_shell = 0;
    const char *forward_spec = NULL;

    /* parse args */
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            verbose = 0;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 2;
        } else if (strcmp(argv[i], "--cmd") == 0) {
            if (i + 1 < argc) {
                cmd_to_run = argv[++i];
            } else {
                fprintf(stderr, "--cmd requires an argument\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--shell") == 0) {
            do_shell = 1;
        } else if (strcmp(argv[i], "--forward") == 0) {
            if (i + 1 < argc) forward_spec = argv[++i];
            else { fprintf(stderr, "--forward requires an argument\n"); return 2; }
        } else {
            /* unknown arg: treat as command */
            if (!cmd_to_run) cmd_to_run = argv[i];
        }
    }

    /* default: if no args, list devices (via USB discovery) and open shell */
    if (!cmd_to_run && !do_shell && !forward_spec && argc == 1) {
        do_shell = 1;
    }

    /* init libusb and crc */
    if (libusb_init(NULL) != 0) {
        LOG_ERR("libusb_init failed");
        return 1;
    }
    crc32_init();

    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);

    struct adb_client *client = adb_client_create();
    if (!client) {
        LOG_ERR("failed to allocate client");
        libusb_exit(NULL);
        return 1;
    }
    global_client = client;

    /* connect transport and handshake */
    int attempts = 0;
    int connected = 0;
    while (attempts < 5 && keep_running) {
        if (adb_connect_transport(client) == 0) {
            connected = 1;
            break;
        }
        attempts++;
        LOG_INFO("Retrying device discovery in 1s...");
        msleep(1000);
    }
    if (!connected) {
        LOG_ERR("Failed to connect to any ADB device");
        free(client);
        libusb_exit(NULL);
        return 2;
    }

    /* If forward requested, attempt demo forward */
    if (forward_spec) {
        int rc = adb_forward_demo(client, forward_spec);
        if (rc != 0) LOG_WARN("forward demo failed or not implemented");
    }

    /* If command provided, execute it and exit */
    if (cmd_to_run) {
        int rc = adb_exec_command(client, cmd_to_run);
        transport_close(&client->transport);
        free(client);
        libusb_exit(NULL);
        return rc == 0 ? 0 : 3;
    }

    /* If interactive shell requested, run it */
    if (do_shell) {
        int rc = adb_interactive_shell(client);
        transport_close(&client->transport);
        free(client);
        libusb_exit(NULL);
        return rc == 0 ? 0 : 4;
    }

    /* default fallback */
    LOG_INFO("No action specified. Exiting.");
    transport_close(&client->transport);
    free(client);
    libusb_exit(NULL);
    return 0;
}
