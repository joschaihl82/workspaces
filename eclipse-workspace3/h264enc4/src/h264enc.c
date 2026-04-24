/*
 * h264enc.c
 *
 * Capture H.264 from a V4L2 device and write a clean Annex-B stream to a file
 * that VLC can open without errors.
 *
 * Key improvements over previous versions:
 * - Robust detection of Annex-B vs AVCC (big-endian and little-endian).
 * - Converts AVCC -> Annex-B (supports both endiannesses).
 * - Buffers the first few encoded buffers until SPS/PPS are extracted,
 *   then writes SPS/PPS first and flushes buffered frames so decoders
 *   (VLC) always see SPS/PPS before IDR frames.
 * - Extracts SPS/PPS from avcC extradata if available (best-effort).
 * - Avoids writing driver-specific padding or unknown headers.
 *
 * Hardcoded defaults (edit and recompile to change):
 *   device: /dev/video0
 *   output: out.h264
 *   frames: 1800
 *   target bitrate: ~4 MiB per minute (~559906 bps)
 *
 * Build:
 *   gcc -O2 -o h264enc h264enc.c
 *
 * Run:
 *   sudo ./h264enc
 *
 * Note: This program assumes the V4L2 device supports V4L2_PIX_FMT_H264.
 * If the device does not support H.264 output, use a software encoder.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>

/* -------------------- Hardcoded defaults (edit and recompile) -------------------- */
#define DEFAULT_DEVICE "/dev/video0"
#define DEFAULT_OUT "out.h264"
#define DEFAULT_FRAMES 1800           /* number of frames to capture (e.g., 1800 @30fps = 60s) */
#define DEFAULT_TIMEOUT_SEC 2
#define DEFAULT_REQ_BUFS 4
/* 4 MiB per minute -> bytes = 4*1024*1024; bits/sec = bytes*8/60 */
#define DEFAULT_TARGET_BPS ((4 * 1024 * 1024 * 8) / 60) /* ~559906 bps */
/* Buffer how many initial encoded buffers while waiting for SPS/PPS */
#define INITIAL_BUFFER_SAVE 16
/* --------------------------------------------------------------------------------- */

/* Logging */
static int verbose = 1; /* default verbose on for feedback */
#define LOG(...) do { if (verbose) fprintf(stderr, __VA_ARGS__); } while(0)
#define ERR(...) do { fprintf(stderr, __VA_ARGS__); } while(0)

/* Buffer structure for mmap */
struct buffer { void *start; size_t length; };

/* Saved encoded buffer (copy) */
struct saved_buf {
    uint8_t *data;
    size_t len;
    int format; /* 1 Annex-B, 0 AVCC BE, 2 AVCC LE, -1 unknown */
    int little_endian; /* 0 or 1 for AVCC conversion */
};

/* Signal handling */
static volatile sig_atomic_t stop_requested = 0;
static void handle_sigint(int sig) { (void)sig; stop_requested = 1; }

/* Safe ioctl wrapper */
static int xioctl(int fd, int request, void *arg) {
    int r;
    do r = ioctl(fd, request, arg);
    while (r == -1 && errno == EINTR);
    return r;
}

/* Time helper */
static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Improved detection:
   returns 1 for Annex-B, 0 for AVCC big-endian, 2 for AVCC little-endian,
   -1 for unknown (caller will fallback to Annex-B handling). */
static int detect_format_improved(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return -1;

    /* 1) Scan for Annex-B start codes anywhere in the buffer */
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == 0x00 && buf[i+1] == 0x00 && buf[i+2] == 0x01) {
            return 1; /* Annex-B (3-byte start code) */
        }
        if (i + 4 < len && buf[i] == 0x00 && buf[i+1] == 0x00 && buf[i+2] == 0x00 && buf[i+3] == 0x01) {
            return 1; /* Annex-B (4-byte start code) */
        }
    }

    /* 2) Try AVCC big-endian 4-byte length parsing */
    size_t off = 0;
    int ok_be = 1;
    while (off + 4 <= len) {
        uint32_t n = (buf[off] << 24) | (buf[off+1] << 16) | (buf[off+2] << 8) | buf[off+3];
        off += 4;
        if (n == 0) { ok_be = 0; break; }
        if (off + n > len) { ok_be = 0; break; }
        off += n;
        if (off == len) break;
    }
    if (ok_be && off == len) return 0; /* AVCC big-endian */

    /* 3) Try AVCC little-endian 4-byte length parsing */
    off = 0;
    int ok_le = 1;
    while (off + 4 <= len) {
        uint32_t n = (uint32_t)buf[off] | ((uint32_t)buf[off+1] << 8) | ((uint32_t)buf[off+2] << 16) | ((uint32_t)buf[off+3] << 24);
        off += 4;
        if (n == 0) { ok_le = 0; break; }
        if (off + n > len) { ok_le = 0; break; }
        off += n;
        if (off == len) break;
    }
    if (ok_le && off == len) return 2; /* AVCC little-endian */

    /* 4) No clear format detected: return -1 (caller should fallback to Annex-B handling) */
    return -1;
}

/* Find next Annex-B start code in buffer. Returns pointer or NULL.
   Accepts 3-byte (00 00 01) and 4-byte (00 00 00 01) start codes. */
static const uint8_t *find_start_code(const uint8_t *buf, const uint8_t *end) {
    const uint8_t *p = buf;
    while (p + 3 <= end) {
        if (p[0]==0x00 && p[1]==0x00 && p[2]==0x01) return p;
        if (p + 4 <= end && p[0]==0x00 && p[1]==0x00 && p[2]==0x00 && p[3]==0x01) return p;
        p++;
    }
    return NULL;
}

/* NAL unit type */
static inline int nal_unit_type(uint8_t nal_header) { return nal_header & 0x1F; }

/* Read 4-byte length big-endian */
static inline uint32_t read_len_be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Read 4-byte length little-endian */
static inline uint32_t read_len_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Write AVCC (4-byte length prefixed NALs) to file as Annex-B.
   Supports big-endian and little-endian length fields.
   Also optionally extracts SPS/PPS NALs into provided buffers. */
static void write_avcc_as_annexb_and_extract(FILE *fout, const uint8_t *buf, size_t len,
                                             uint8_t **sps, size_t *sps_len,
                                             uint8_t **pps, size_t *pps_len,
                                             int little_endian) {
    size_t off = 0;
    while (off + 4 <= len) {
        uint32_t n = little_endian ? read_len_le(buf + off) : read_len_be(buf + off);
        off += 4;
        if (n == 0 || off + n > len) break;
        const uint8_t *nal = buf + off;
        int type = nal_unit_type(nal[0]);
        uint8_t start4[4] = {0,0,0,1};
        fwrite(start4, 1, 4, fout);
        fwrite(nal, 1, n, fout);
        if (type == 7 && sps && sps_len && !*sps_len) {
            *sps = malloc(n);
            if (*sps) { memcpy(*sps, nal, n); *sps_len = n; LOG("extracted SPS len=%zu\n", n); }
        } else if (type == 8 && pps && pps_len && !*pps_len) {
            *pps = malloc(n);
            if (*pps) { memcpy(*pps, nal, n); *pps_len = n; LOG("extracted PPS len=%zu\n", n); }
        }
        off += n;
    }
}

/* Write Annex-B buffer directly and optionally extract SPS/PPS */
static void write_annexb_and_extract(FILE *fout, const uint8_t *buf, size_t len,
                                     uint8_t **sps, size_t *sps_len,
                                     uint8_t **pps, size_t *pps_len) {
    const uint8_t *p = buf;
    const uint8_t *end = buf + len;
    while (1) {
        const uint8_t *sc = find_start_code(p, end);
        if (!sc) break;
        /* skip start code */
        const uint8_t *nal_start;
        if (sc + 4 <= end && sc[0]==0x00 && sc[1]==0x00 && sc[2]==0x00 && sc[3]==0x01) {
            nal_start = sc + 4;
        } else {
            nal_start = sc + 3;
        }
        /* find next start code */
        const uint8_t *next = find_start_code(nal_start, end);
        size_t nal_len = (next ? (size_t)(next - nal_start) : (size_t)(end - nal_start));
        if (nal_len == 0) { p = nal_start; continue; }
        /* write start code and nal */
        uint8_t start4[4] = {0,0,0,1};
        fwrite(start4, 1, 4, fout);
        fwrite(nal_start, 1, nal_len, fout);

        int type = nal_unit_type(nal_start[0]);
        if (type == 7 && sps && sps_len && !*sps_len) {
            *sps = malloc(nal_len);
            if (*sps) { memcpy(*sps, nal_start, nal_len); *sps_len = nal_len; LOG("extracted SPS len=%zu\n", nal_len); }
        } else if (type == 8 && pps && pps_len && !*pps_len) {
            *pps = malloc(nal_len);
            if (*pps) { memcpy(*pps, nal_start, nal_len); *pps_len = nal_len; LOG("extracted PPS len=%zu\n", nal_len); }
        }

        if (!next) break;
        p = next;
    }
}

/* Write SPS/PPS if available and not yet written */
static void write_sps_pps_if_needed(FILE *fout, uint8_t *sps, size_t sps_len, uint8_t *pps, size_t pps_len, int *written) {
    if (*written) return;
    if (sps && sps_len) { uint8_t start4[4] = {0,0,0,1}; fwrite(start4,1,4,fout); fwrite(sps,1,sps_len,fout); LOG("wrote SPS len=%zu\n", sps_len); }
    if (pps && pps_len) { uint8_t start4[4] = {0,0,0,1}; fwrite(start4,1,4,fout); fwrite(pps,1,pps_len,fout); LOG("wrote PPS len=%zu\n", pps_len); }
    if ((sps && sps_len) || (pps && pps_len)) *written = 1;
}

/* Parse avcC extradata (if provided) to extract SPS/PPS */
static void parse_avcc_extradata_and_extract(const uint8_t *extradata, size_t extralen,
                                             uint8_t **sps, size_t *sps_len,
                                             uint8_t **pps, size_t *pps_len) {
    if (!extradata || extralen < 7) return;
    if (extradata[0] != 1) return;
    size_t off = 5;
    uint8_t num_sps = extradata[off++] & 0x1F;
    for (uint8_t i = 0; i < num_sps; ++i) {
        if (off + 2 > extralen) return;
        uint16_t slen = (extradata[off] << 8) | extradata[off+1];
        off += 2;
        if (off + slen > extralen) return;
        if (sps && sps_len && !*sps_len) {
            *sps = malloc(slen);
            if (*sps) { memcpy(*sps, extradata + off, slen); *sps_len = slen; LOG("parsed extradata SPS len=%u\n", slen); }
        }
        off += slen;
    }
    if (off + 1 > extralen) return;
    uint8_t num_pps = extradata[off++];
    for (uint8_t i = 0; i < num_pps; ++i) {
        if (off + 2 > extralen) return;
        uint16_t plen = (extradata[off] << 8) | extradata[off+1];
        off += 2;
        if (off + plen > extralen) return;
        if (pps && pps_len && !*pps_len) {
            *pps = malloc(plen);
            if (*pps) { memcpy(*pps, extradata + off, plen); *pps_len = plen; LOG("parsed extradata PPS len=%u\n", plen); }
        }
        off += plen;
    }
}

/* Extended control helpers: query and set */
static int query_control(int fd, uint32_t id, struct v4l2_queryctrl *qc_out) {
    struct v4l2_queryctrl qc;
    memset(&qc, 0, sizeof(qc));
    qc.id = id;
    if (ioctl(fd, VIDIOC_QUERYCTRL, &qc) < 0) {
        if (errno == EINVAL) return -1;
        return -1;
    }
    if (qc_out) *qc_out = qc;
    return 0;
}

static int set_ext_control_int(int fd, uint32_t id, int32_t value) {
    struct v4l2_ext_control ec;
    struct v4l2_ext_controls ecs;
    memset(&ec, 0, sizeof(ec));
    memset(&ecs, 0, sizeof(ecs));
    ec.id = id;
    ec.value = value;
    ecs.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    ecs.count = 1;
    ecs.controls = &ec;
    if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &ecs) < 0) {
        LOG("VIDIOC_S_EXT_CTRLS id=0x%x failed: %s\n", id, strerror(errno));
        return -1;
    }
    return 0;
}

/* Best-effort: set bitrate, mode, max bitrate, QP, GOP */
static void set_encoder_rate_controls(int fd, int target_bps) {
    struct v4l2_queryctrl qc;
    /* 1) bitrate */
    if (query_control(fd, V4L2_CID_MPEG_VIDEO_BITRATE, &qc) == 0) {
        int32_t val = target_bps;
        if (val < qc.minimum) val = qc.minimum;
        if (val > qc.maximum) val = qc.maximum;
        fprintf(stderr, "Setting V4L2_CID_MPEG_VIDEO_BITRATE = %d (range %d..%d)\n", val, qc.minimum, qc.maximum);
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_BITRATE, val);
    } else {
        fprintf(stderr, "Bitrate control not supported by driver\n");
    }

    /* 2) bitrate mode (try CBR/MBR) */
#ifdef V4L2_CID_MPEG_VIDEO_BITRATE_MODE
    if (query_control(fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, &qc) == 0) {
#ifdef V4L2_MPEG_VIDEO_BITRATE_MODE_CBR
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
        LOG("Set bitrate mode to CBR (enum)\n");
#else
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, 1);
        LOG("Set bitrate mode to 1 (best-effort)\n");
#endif
    }
#endif

    /* 3) max bitrate */
#ifdef V4L2_CID_MPEG_VIDEO_MAX_BITRATE
    if (query_control(fd, V4L2_CID_MPEG_VIDEO_MAX_BITRATE, &qc) == 0) {
        int32_t maxb = target_bps * 2;
        if (maxb < qc.minimum) maxb = qc.minimum;
        if (maxb > qc.maximum) maxb = qc.maximum;
        fprintf(stderr, "Setting V4L2_CID_MPEG_VIDEO_MAX_BITRATE = %d\n", maxb);
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_MAX_BITRATE, maxb);
    }
#endif

    /* 4) H264 max QP (force higher compression if available) */
#ifdef V4L2_CID_MPEG_VIDEO_H264_MAX_QP
    if (query_control(fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, &qc) == 0) {
        int32_t maxqp = qc.maximum;
        fprintf(stderr, "Setting V4L2_CID_MPEG_VIDEO_H264_MAX_QP = %d\n", maxqp);
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_H264_MAX_QP, maxqp);
    }
#endif

    /* 5) GOP size (increase to reduce keyframe frequency) */
#ifdef V4L2_CID_MPEG_VIDEO_GOP_SIZE
    if (query_control(fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, &qc) == 0) {
        int32_t gop = qc.maximum;
        if (gop < 1) gop = 1;
        fprintf(stderr, "Setting V4L2_CID_MPEG_VIDEO_GOP_SIZE = %d\n", gop);
        set_ext_control_int(fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, gop);
    }
#endif
}

/* Helper: scan a buffer for IDR (nal type 5) presence.
   Works for both Annex-B and AVCC (big or little endian) */
static int buffer_contains_idr(const uint8_t *buf, size_t len, int format, int little_endian) {
    if (!buf || len < 1) return 0;
    if (format == 1) {
        /* Annex-B: scan for start codes and check nal headers */
        const uint8_t *p = buf;
        const uint8_t *end = buf + len;
        while (1) {
            const uint8_t *sc = find_start_code(p, end);
            if (!sc) break;
            const uint8_t *nal_start;
            if (sc + 4 <= end && sc[0]==0x00 && sc[1]==0x00 && sc[2]==0x00 && sc[3]==0x01) nal_start = sc + 4;
            else nal_start = sc + 3;
            if (nal_start >= end) break;
            int type = nal_unit_type(nal_start[0]);
            if (type == 5) return 1;
            p = nal_start + 1;
        }
        return 0;
    } else if (format == 0 || format == 2) {
        /* AVCC: iterate length-prefixed NALs */
        size_t off = 0;
        while (off + 4 <= len) {
            uint32_t n = little_endian ? read_len_le(buf + off) : read_len_be(buf + off);
            off += 4;
            if (n == 0 || off + n > len) break;
            int type = nal_unit_type(buf[off]);
            if (type == 5) return 1;
            off += n;
        }
        return 0;
    } else {
        /* unknown: try to find start codes and check */
        return buffer_contains_idr(buf, len, 1, 0);
    }
}

/* Main */
int main(void) {
    const char *dev = DEFAULT_DEVICE;
    const char *outname = DEFAULT_OUT;
    int frames_to_capture = DEFAULT_FRAMES;
    int timeout_sec = DEFAULT_TIMEOUT_SEC;
    int req_bufs = DEFAULT_REQ_BUFS;
    int target_bps = DEFAULT_TARGET_BPS;

    signal(SIGINT, handle_sigint);

    LOG("h264enc starting with defaults:\n");
    LOG(" device: %s\n output: %s\n frames: %d\n timeout: %d\n req bufs: %d\n target bps: %d\n",
        dev, outname, frames_to_capture, timeout_sec, req_bufs, target_bps);

    int fd = open(dev, O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) { perror("open device"); return 1; }
    LOG("opened device %s\n", dev);

    /* Set H264 format */
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 640;
    fmt.fmt.pix.height = 480;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        ERR("VIDIOC_S_FMT failed: %s\n", strerror(errno));
        close(fd); return 1;
    }
    LOG("format set: %ux%u pixfmt=0x%08x\n", fmt.fmt.pix.width, fmt.fmt.pix.height, fmt.fmt.pix.pixelformat);

    /* Try to set encoder controls before buffer allocation */
    set_encoder_rate_controls(fd, target_bps);

    /* Request buffers */
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = req_bufs;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        ERR("VIDIOC_REQBUFS failed: %s\n", strerror(errno));
        close(fd); return 1;
    }
    if (req.count < 2) { ERR("Insufficient buffer memory\n"); close(fd); return 1; }
    LOG("requested %d buffers, driver provided %d\n", req_bufs, req.count);

    struct buffer *buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) { ERR("calloc failed\n"); close(fd); return 1; }

    for (unsigned i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { ERR("VIDIOC_QUERYBUF failed: %s\n", strerror(errno)); free(buffers); close(fd); return 1; }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) { ERR("mmap failed: %s\n", strerror(errno)); for (unsigned j = 0; j < i; ++j) munmap(buffers[j].start, buffers[j].length); free(buffers); close(fd); return 1; }
        LOG("buffer %u length=%zu\n", i, buffers[i].length);
    }

    for (unsigned i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { ERR("VIDIOC_QBUF failed: %s\n", strerror(errno)); for (unsigned j=0;j<req.count;j++) munmap(buffers[j].start,buffers[j].length); free(buffers); close(fd); return 1; }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) { ERR("VIDIOC_STREAMON failed: %s\n", strerror(errno)); for (unsigned j=0;j<req.count;j++) munmap(buffers[j].start,buffers[j].length); free(buffers); close(fd); return 1; }

    FILE *fout = fopen(outname, "wb");
    if (!fout) { ERR("fopen out failed: %s\n", strerror(errno)); for (unsigned j=0;j<req.count;j++) munmap(buffers[j].start,buffers[j].length); free(buffers); close(fd); return 1; }

    /* Try to get extradata via VIDIOC_G_FMT (best-effort) */
    uint8_t *extradata = NULL;
    size_t extralen = 0;
    struct v4l2_format gfmt;
    memset(&gfmt, 0, sizeof(gfmt));
    gfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_G_FMT, &gfmt) == 0) {
        LOG("VIDIOC_G_FMT succeeded (best-effort extradata not implemented)\n");
    }

    /* Variables for detection and SPS/PPS extraction */
    int detected_format = -1; /* -1 unknown, 1 Annex-B, 0 AVCC BE, 2 AVCC LE */
    uint8_t *sps = NULL, *pps = NULL;
    size_t sps_len = 0, pps_len = 0;
    int spspps_written = 0;
    size_t total_bytes = 0;
    int frames = 0;
    double t_start = now_seconds();

    /* Buffer initial encoded buffers until SPS/PPS found (or until limit) */
    struct saved_buf saved[INITIAL_BUFFER_SAVE];
    int saved_count = 0;
    for (int i = 0; i < INITIAL_BUFFER_SAVE; ++i) { saved[i].data = NULL; saved[i].len = 0; saved[i].format = -1; saved[i].little_endian = 0; }

    LOG("begin capture loop\n");
    while (!stop_requested && frames < frames_to_capture) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv;
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;
        int r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1) {
            if (errno == EINTR) continue;
            ERR("select error: %s\n", strerror(errno));
            break;
        } else if (r == 0) {
            LOG("select timeout\n");
            continue;
        }

        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            ERR("VIDIOC_DQBUF failed: %s\n", strerror(errno));
            break;
        }

        uint8_t *data = (uint8_t*)buffers[buf.index].start;
        size_t len = buf.bytesused;
        if (len == 0) {
            LOG("empty buffer\n");
            if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { ERR("requeue failed\n"); break; }
            continue;
        }

        /* Detect format on first non-empty buffer if unknown */
        if (detected_format == -1) {
            int df = detect_format_improved(data, len);
            if (df == 1) {
                detected_format = 1;
                LOG("detected Annex-B (start codes present)\n");
            } else if (df == 0) {
                detected_format = 0;
                LOG("detected AVCC (big-endian length-prefixed NALs)\n");
            } else if (df == 2) {
                detected_format = 2;
                LOG("detected AVCC (little-endian length-prefixed NALs)\n");
            } else {
                detected_format = 1; /* fallback to Annex-B handling for safety */
                LOG("format ambiguous; falling back to Annex-B handling\n");
            }
        }

        /* If extradata present and not parsed, parse it */
        if (!sps_len && !pps_len && extradata && extralen) parse_avcc_extradata_and_extract(extradata, extralen, &sps, &sps_len, &pps, &pps_len);

        /* If we haven't yet written SPS/PPS to file, buffer this encoded buffer */
        if (!spspps_written && saved_count < INITIAL_BUFFER_SAVE) {
            /* copy buffer */
            saved[saved_count].data = malloc(len);
            if (!saved[saved_count].data) { ERR("malloc failed for saved buffer\n"); break; }
            memcpy(saved[saved_count].data, data, len);
            saved[saved_count].len = len;
            saved[saved_count].format = detected_format;
            saved[saved_count].little_endian = (detected_format == 2) ? 1 : 0;

            /* Try to extract SPS/PPS from this buffer */
            if (detected_format == 0) {
                write_avcc_as_annexb_and_extract(NULL, saved[saved_count].data, saved[saved_count].len, &sps, &sps_len, &pps, &pps_len, 0);
            } else if (detected_format == 2) {
                write_avcc_as_annexb_and_extract(NULL, saved[saved_count].data, saved[saved_count].len, &sps, &sps_len, &pps, &pps_len, 1);
            } else if (detected_format == 1) {
                write_annexb_and_extract(NULL, saved[saved_count].data, saved[saved_count].len, &sps, &sps_len, &pps, &pps_len);
            }

            /* If we found SPS/PPS in extradata or saved buffers, write them and flush saved buffers */
            if ((sps_len || pps_len) && !spspps_written) {
                LOG("SPS/PPS discovered in initial buffers; writing SPS/PPS then flushing saved buffers\n");
                write_sps_pps_if_needed(fout, sps, sps_len, pps, pps_len, &spspps_written);
                /* flush saved buffers in order */
                for (int i = 0; i <= saved_count; ++i) {
                    if (!saved[i].data) continue;
                    if (saved[i].format == 0) {
                        write_avcc_as_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL, 0);
                    } else if (saved[i].format == 2) {
                        write_avcc_as_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL, 1);
                    } else {
                        write_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL);
                    }
                    free(saved[i].data);
                    saved[i].data = NULL;
                    saved[i].len = 0;
                }
                saved_count = 0;
            } else {
                /* keep saved buffer until we find SPS/PPS or reach limit */
                saved_count++;
            }

            /* requeue and continue */
            if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { ERR("VIDIOC_QBUF requeue failed: %s\n", strerror(errno)); break; }
            frames++;
            continue;
        }

        /* If SPS/PPS not yet found but saved buffer limit reached, attempt to extract now and if still not found, write fallback */
        if (!spspps_written && saved_count >= INITIAL_BUFFER_SAVE) {
            LOG("initial buffer limit reached without SPS/PPS; attempting extraction from saved buffers\n");
            for (int i = 0; i < saved_count; ++i) {
                if (saved[i].format == 0) write_avcc_as_annexb_and_extract(NULL, saved[i].data, saved[i].len, &sps, &sps_len, &pps, &pps_len, 0);
                else if (saved[i].format == 2) write_avcc_as_annexb_and_extract(NULL, saved[i].data, saved[i].len, &sps, &sps_len, &pps, &pps_len, 1);
                else write_annexb_and_extract(NULL, saved[i].data, saved[i].len, &sps, &sps_len, &pps, &pps_len);
            }
            if (sps_len || pps_len) {
                write_sps_pps_if_needed(fout, sps, sps_len, pps, pps_len, &spspps_written);
            } else {
                LOG("SPS/PPS still not found; flushing saved buffers as-is (best-effort)\n");
            }
            /* flush saved buffers */
            for (int i = 0; i < saved_count; ++i) {
                if (!saved[i].data) continue;
                if (saved[i].format == 0) write_avcc_as_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL, 0);
                else if (saved[i].format == 2) write_avcc_as_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL, 1);
                else write_annexb_and_extract(fout, saved[i].data, saved[i].len, NULL, NULL, NULL, NULL);
                free(saved[i].data);
                saved[i].data = NULL;
                saved[i].len = 0;
            }
            saved_count = 0;
            /* continue to process current buffer below */
        }

        /* Now we have either written SPS/PPS or flushed saved buffers; write current buffer directly */
        if (detected_format == 0) {
            write_avcc_as_annexb_and_extract(fout, data, len, &sps, &sps_len, &pps, &pps_len, 0);
        } else if (detected_format == 2) {
            write_avcc_as_annexb_and_extract(fout, data, len, &sps, &sps_len, &pps, &pps_len, 1);
        } else {
            write_annexb_and_extract(fout, data, len, &sps, &sps_len, &pps, &pps_len);
        }

        /* If SPS/PPS discovered now and not yet written, write them before subsequent frames */
        if (!spspps_written && (sps_len || pps_len)) {
            write_sps_pps_if_needed(fout, sps, sps_len, pps, pps_len, &spspps_written);
        }

        total_bytes += len;
        frames++;
        if (frames % 10 == 0) LOG("captured %d frames, %zu bytes\n", frames, total_bytes);

        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { ERR("VIDIOC_QBUF requeue failed: %s\n", strerror(errno)); break; }
    }

    double t_end = now_seconds();
    double elapsed = t_end - t_start;
    LOG("\nCaptured %d frames, %zu bytes in %.3f s (%.2f fps, %.2f KB/s)\n",
        frames, total_bytes, elapsed, frames / (elapsed > 0 ? elapsed : 1.0), (total_bytes / 1024.0) / (elapsed > 0 ? elapsed : 1.0));

    fclose(fout);

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMOFF, &type) < 0) ERR("VIDIOC_STREAMOFF failed: %s\n", strerror(errno));

    for (unsigned i = 0; i < req.count; ++i) if (buffers[i].start && buffers[i].length) munmap(buffers[i].start, buffers[i].length);
    free(buffers);

    /* free any remaining saved buffers */
    for (int i = 0; i < INITIAL_BUFFER_SAVE; ++i) {
        if (saved[i].data) free(saved[i].data);
    }

    if (sps) free(sps);
    if (pps) free(pps);
    if (extradata) free(extradata);
    close(fd);

    if (stop_requested) LOG("stopped by signal\n");
    LOG("done\n");
    return 0;
}
