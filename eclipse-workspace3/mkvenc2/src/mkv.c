/*
 mkvenc.c
 Capture 640x480 from /dev/video0 -> I420 -> encode with minih264 -> write valid output.mkv
 Build: gcc -O2 -Wall -o mkvenc mkvenc.c minih264e.c -lm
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
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>
#include <time.h>
#define MINIH264_IMPLEMENTATION
#include "minih264e.h" /* header only; implementation in minih264e.c */

static volatile int stop_flag = 0;
static void handle_sigint(int s){ (void)s; stop_flag = 1; }

struct buffer { void *start; size_t length; };

static int xioctl(int fd, int request, void *arg) {
    int r;
    do { r = ioctl(fd, request, arg); } while (r == -1 && errno == EINTR);
    return r;
}

/* Convert YUYV -> I420 */
static void yuyv_to_i420(const uint8_t *src, uint8_t *dst, int width, int height) {
    uint8_t *y_plane = dst;
    uint8_t *u_plane = y_plane + width * height;
    uint8_t *v_plane = u_plane + (width/2)*(height/2);

    for (int r = 0; r < height; ++r) {
        const uint8_t *s = src + r * width * 2;
        uint8_t *y = y_plane + r * width;
        for (int c = 0; c < width; c += 2) {
            y[c+0] = s[0];
            y[c+1] = s[2];
            s += 4;
        }
    }
    for (int r = 0; r < height; r += 2) {
        const uint8_t *s0 = src + r * width * 2;
        const uint8_t *s1 = src + (r+1) * width * 2;
        uint8_t *u = u_plane + (r/2) * (width/2);
        uint8_t *v = v_plane + (r/2) * (width/2);
        for (int c = 0; c < width; c += 2) {
            uint8_t u0 = s0[1], v0 = s0[3];
            uint8_t u1 = s1[1], v1 = s1[3];
            u[c/2] = (uint8_t)(((int)u0 + (int)u1) >> 1);
            v[c/2] = (uint8_t)(((int)v0 + (int)v1) >> 1);
            s0 += 4; s1 += 4;
        }
    }
}

/* Basic write helpers */
static int write_bytes(FILE *f, const void *buf, size_t len) {
    return fwrite(buf,1,len,f) == len ? 0 : -1;
}
static int write_u8(FILE *f, uint8_t v) { return write_bytes(f,&v,1); }
static int write_be_uint(FILE *f, uint64_t v, int size) {
    for (int i = size-1; i >= 0; --i) {
        uint8_t b = (v >> (i*8)) & 0xFF;
        if (write_u8(f,b) < 0) return -1;
    }
    return 0;
}

/* Write EBML ID (canonical bytes) */
static int write_ebml_id(FILE *f, uint32_t id) {
    /* write canonical length for known IDs (1..4 bytes). We'll write full 4 bytes for 4-byte IDs, 3 for 3-byte, etc. */
    /* Many Matroska IDs are 4 or 3 bytes; choose minimal non-zero leading byte */
    uint8_t b[4];
    b[0] = (id >> 24) & 0xFF;
    b[1] = (id >> 16) & 0xFF;
    b[2] = (id >> 8) & 0xFF;
    b[3] = id & 0xFF;
    int start = 0;
    while (start < 3 && b[start] == 0) start++;
    return write_bytes(f, b + start, 4 - start);
}

/* Write EBML size as VINT (or unknown if size == (uint64_t)-1) */
static int write_ebml_size(FILE *f, uint64_t size) {
    if (size == (uint64_t)-1) {
        uint8_t u[8];
        for (int i = 0; i < 8; ++i) u[i] = 0xFF;
        return write_bytes(f, u, 8);
    }
    if (size < (1ULL<<7)) {
        uint8_t b = 0x80 | (uint8_t)size;
        return write_bytes(f, &b, 1);
    } else if (size < (1ULL<<14)) {
        uint8_t b[2];
        b[0] = 0x40 | (uint8_t)((size >> 8) & 0x3F);
        b[1] = (uint8_t)(size & 0xFF);
        return write_bytes(f, b, 2);
    } else if (size < (1ULL<<21)) {
        uint8_t b[3];
        b[0] = 0x20 | (uint8_t)((size >> 16) & 0x1F);
        b[1] = (uint8_t)((size >> 8) & 0xFF);
        b[2] = (uint8_t)(size & 0xFF);
        return write_bytes(f, b, 3);
    } else if (size < (1ULL<<28)) {
        uint8_t b[4];
        b[0] = 0x10 | (uint8_t)((size >> 24) & 0x0F);
        b[1] = (uint8_t)((size >> 16) & 0xFF);
        b[2] = (uint8_t)((size >> 8) & 0xFF);
        b[3] = (uint8_t)(size & 0xFF);
        return write_bytes(f, b, 4);
    } else {
        uint8_t b[8];
        b[0] = 0x01;
        for (int i = 0; i < 7; ++i) b[1+i] = (size >> ((6-i)*8)) & 0xFF;
        return write_bytes(f, b, 8);
    }
}

/* EBML element helpers */
static int write_ebml_uint_elem(FILE *f, uint32_t id, uint64_t value, int payload_size) {
    if (write_ebml_id(f, id) < 0) return -1;
    if (write_ebml_size(f, payload_size) < 0) return -1;
    return write_be_uint(f, value, payload_size);
}
static int write_ebml_bin_elem(FILE *f, uint32_t id, const void *data, uint64_t len) {
    if (write_ebml_id(f, id) < 0) return -1;
    if (write_ebml_size(f, len) < 0) return -1;
    if (len && write_bytes(f, data, len) < 0) return -1;
    return 0;
}
static int write_ebml_str_elem(FILE *f, uint32_t id, const char *s) {
    uint64_t len = s ? strlen(s) : 0;
    return write_ebml_bin_elem(f, id, s, len);
}

/* Parse Annex-B NALs (0x000001 or 0x00000001) */
static int parse_annexb_nals(const uint8_t *buf, int buf_len, int *offs, int *lens, int max_nals) {
    int nals = 0;
    int i = 0;
    while (i + 3 < buf_len) {
        int start = -1;
        if (buf[i]==0x00 && buf[i+1]==0x00 && buf[i+2]==0x01) { start = i+3; i += 3; }
        else if (i+4 < buf_len && buf[i]==0x00 && buf[i+1]==0x00 && buf[i+2]==0x00 && buf[i+3]==0x01) { start = i+4; i += 4; }
        else { i++; continue; }
        int j = i;
        while (j + 3 < buf_len) {
            if (buf[j]==0x00 && buf[j+1]==0x00 && buf[j+2]==0x01) break;
            if (j+4 < buf_len && buf[j]==0x00 && buf[j+1]==0x00 && buf[j+2]==0x00 && buf[j+3]==0x01) break;
            j++;
        }
        int nal_end = (j + 3 < buf_len) ? j : buf_len;
        if (nals < max_nals) { offs[nals] = start; lens[nals] = nal_end - start; }
        nals++;
        i = j;
    }
    return nals;
}

/* Extract SPS/PPS RBSP (strip NAL header byte) */
static int extract_sps_pps(const uint8_t *buf, int buf_len, uint8_t **sps, int *sps_len, uint8_t **pps, int *pps_len) {
    int max_nals = 64;
    int *offs = malloc(sizeof(int)*max_nals);
    int *lens = malloc(sizeof(int)*max_nals);
    if (!offs || !lens) { free(offs); free(lens); return -1; }
    int nals = parse_annexb_nals(buf, buf_len, offs, lens, max_nals);
    *sps = NULL; *pps = NULL; *sps_len = 0; *pps_len = 0;
    for (int i = 0; i < nals && i < max_nals; ++i) {
        if (lens[i] <= 0) continue;
        const uint8_t *nal = buf + offs[i];
        int nal_type = nal[0] & 0x1F;
        if (nal_type == 7 && *sps == NULL) {
            if (lens[i] - 1 > 0) {
                *sps = malloc(lens[i]-1);
                if (!*sps) break;
                memcpy(*sps, nal+1, lens[i]-1);
                *sps_len = lens[i]-1;
            }
        } else if (nal_type == 8 && *pps == NULL) {
            if (lens[i] - 1 > 0) {
                *pps = malloc(lens[i]-1);
                if (!*pps) break;
                memcpy(*pps, nal+1, lens[i]-1);
                *pps_len = lens[i]-1;
            }
        }
        if (*sps && *pps) break;
    }
    free(offs); free(lens);
    return (*sps && *pps) ? 0 : -1;
}

/* Build avcC from RBSP SPS/PPS */
static uint8_t *build_avcc(const uint8_t *sps, int sps_len, const uint8_t *pps, int pps_len, int *out_len) {
    if (!sps || !pps) return NULL;
    if (sps_len < 3) return NULL;
    uint8_t profile_idc = sps[0];
    uint8_t profile_compat = sps[1];
    uint8_t level_idc = sps[2];
    int len = 7 + 2 + sps_len + 1 + 2 + pps_len;
    uint8_t *out = malloc(len);
    if (!out) return NULL;
    uint8_t *p = out;
    *p++ = 1;
    *p++ = profile_idc;
    *p++ = profile_compat;
    *p++ = level_idc;
    *p++ = 0xFF; /* lengthSizeMinusOne = 3 */
    *p++ = 0xE1; /* numOfSPS = 1 */
    *p++ = (sps_len >> 8) & 0xFF; *p++ = sps_len & 0xFF;
    memcpy(p, sps, sps_len); p += sps_len;
    *p++ = 1; *p++ = (pps_len >> 8) & 0xFF; *p++ = pps_len & 0xFF;
    memcpy(p, pps, pps_len); p += pps_len;
    *out_len = (int)(p - out);
    return out;
}

/* Convert Annex-B to 4-byte length prefixed NALs (AVC1) */
static uint8_t *annexb_to_avc1(const uint8_t *buf, int buf_len, int *out_len) {
    int max_nals = 512;
    int *offs = malloc(sizeof(int)*max_nals);
    int *lens = malloc(sizeof(int)*max_nals);
    if (!offs || !lens) { free(offs); free(lens); return NULL; }
    int nals = parse_annexb_nals(buf, buf_len, offs, lens, max_nals);
    int total = 0;
    for (int i = 0; i < nals && i < max_nals; ++i) if (lens[i] > 0) total += 4 + lens[i];
    uint8_t *out = malloc(total);
    if (!out) { free(offs); free(lens); return NULL; }
    uint8_t *p = out;
    for (int i = 0; i < nals && i < max_nals; ++i) {
        if (lens[i] <= 0) continue;
        uint32_t L = (uint32_t)lens[i];
        p[0] = (L >> 24) & 0xFF; p[1] = (L >> 16) & 0xFF; p[2] = (L >> 8) & 0xFF; p[3] = L & 0xFF;
        p += 4;
        memcpy(p, buf + offs[i], lens[i]);
        p += lens[i];
    }
    *out_len = total;
    free(offs); free(lens);
    return out;
}

/* Write canonical EBML header and Segment with unknown size */
static int write_ebml_header_and_segment(FILE *f) {
    /* EBML header (canonical) */
    if (write_ebml_id(f, 0x1A45DFA3) < 0) return -1;
    /* We'll write a small EBML header payload (DocType "matroska") */
    uint8_t ebml_payload[] = {
        /* EBMLVersion (0x4286) */ 0x42,0x86,0x81,0x01,
        /* EBMLReadVersion (0x42F7) */ 0x42,0xF7,0x81,0x01,
        /* EBMLMaxIDLength (0x42F2) */ 0x42,0xF2,0x81,0x04,
        /* EBMLMaxSizeLength (0x42F3) */ 0x42,0xF3,0x81,0x08,
        /* DocType (0x4282) */ 0x42,0x82, 0x08, 'm','a','t','r','o','s','k','a',
        /* DocTypeVersion (0x4287) */ 0x42,0x87,0x81,0x02,
        /* DocTypeReadVersion (0x4285) */ 0x42,0x85,0x81,0x02
    };
    if (write_ebml_size(f, sizeof(ebml_payload)) < 0) return -1;
    if (write_bytes(f, ebml_payload, sizeof(ebml_payload)) < 0) return -1;

    /* Segment id + unknown size */
    if (write_ebml_id(f, 0x18538067) < 0) return -1;
    if (write_ebml_size(f, (uint64_t)-1) < 0) return -1;
    return 0;
}

/* Write Info and Tracks (with avcC) */
static int write_info_and_tracks(FILE *f, int width, int height, uint64_t timecode_scale, const uint8_t *avcc, int avcc_len) {
    /* Info (0x1549A966) */
    /* Build Info payload in memory */
    uint8_t info_buf[256];
    size_t p = 0;
    /* TimecodeScale (0x2AD7B1) - 8 bytes */
    info_buf[p++] = 0x2A; info_buf[p++] = 0xD7; info_buf[p++] = 0xB1;
    info_buf[p++] = 0x88;
    for (int i = 7; i >= 0; --i) info_buf[p++] = (timecode_scale >> (i*8)) & 0xFF;
    /* MuxingApp (0x4D80) */
    const char *mux = "mkvenc_minimal";
    info_buf[p++] = 0x4D; info_buf[p++] = 0x80;
    size_t alen = strlen(mux);
    info_buf[p++] = 0x80 | (uint8_t)alen;
    memcpy(info_buf + p, mux, alen); p += alen;
    /* WritingApp (0x5741) */
    const char *writeapp = "mkvenc_minimal";
    info_buf[p++] = 0x57; info_buf[p++] = 0x41;
    info_buf[p++] = 0x80 | (uint8_t)strlen(writeapp);
    memcpy(info_buf + p, writeapp, strlen(writeapp)); p += strlen(writeapp);

    if (write_ebml_id(f, 0x1549A966) < 0) return -1;
    if (write_ebml_size(f, p) < 0) return -1;
    if (write_bytes(f, info_buf, p) < 0) return -1;

    /* Tracks (single video track) - write one TrackEntry */
    if (write_ebml_id(f, 0x1654AE6B) < 0) return -1;
    /* We'll compute TrackEntry payload into a buffer */
    uint8_t track_buf[1024];
    size_t tp = 0;
    /* TrackEntry id will be written by caller; here we build payload */
    /* TrackNumber (0xD7) */
    track_buf[tp++] = 0xD7; track_buf[tp++] = 0x81; track_buf[tp++] = 0x01;
    /* TrackUID (0x73C5) */
    track_buf[tp++] = 0x73; track_buf[tp++] = 0xC5; track_buf[tp++] = 0x88;
    uint64_t uid = 1;
    for (int i = 7; i >= 0; --i) track_buf[tp++] = (uid >> (i*8)) & 0xFF;
    /* TrackType (0x83) = 1 (video) */
    track_buf[tp++] = 0x83; track_buf[tp++] = 0x81; track_buf[tp++] = 0x01;
    /* FlagLacing (0x9C) = 0 */
    track_buf[tp++] = 0x9C; track_buf[tp++] = 0x81; track_buf[tp++] = 0x00;
    /* CodecID (0x86) */
    const char *codec = "V_MPEG4/ISO/AVC";
    track_buf[tp++] = 0x86; track_buf[tp++] = 0x80 | (uint8_t)strlen(codec);
    memcpy(track_buf + tp, codec, strlen(codec)); tp += strlen(codec);
    /* CodecPrivate (0x63A2) = avcC */
    track_buf[tp++] = 0x63; track_buf[tp++] = 0xA2;
    if (avcc_len < 127) {
        track_buf[tp++] = 0x80 | (uint8_t)avcc_len;
    } else {
        track_buf[tp++] = 0x40 | (uint8_t)((avcc_len >> 8) & 0x3F);
        track_buf[tp++] = (uint8_t)(avcc_len & 0xFF);
    }
    memcpy(track_buf + tp, avcc, avcc_len); tp += avcc_len;
    /* Video (0xE0) subelement */
    uint8_t video_sub[16]; size_t vp = 0;
    video_sub[vp++] = 0xB0; video_sub[vp++] = 0x82; video_sub[vp++] = (width >> 8) & 0xFF; video_sub[vp++] = width & 0xFF;
    video_sub[vp++] = 0xBA; video_sub[vp++] = 0x82; video_sub[vp++] = (height >> 8) & 0xFF; video_sub[vp++] = height & 0xFF;
    track_buf[tp++] = 0xE0; track_buf[tp++] = 0x80 | (uint8_t)vp;
    memcpy(track_buf + tp, video_sub, vp); tp += vp;

    /* Now write Tracks element: one TrackEntry (AE) */
    /* Tracks size = AE id + AE size + payload */
    uint64_t ae_payload_size = tp;
    uint64_t tracks_size = 1 + 1 + ae_payload_size;
    if (write_ebml_size(f, tracks_size) < 0) return -1;
    /* AE id */
    if (write_bytes(f, "\xAE", 1) < 0) return -1;
    /* AE size as 1-byte VINT (tp < 127 expected) */
    if (tp < 127) {
        uint8_t vs = 0x80 | (uint8_t)tp;
        if (write_bytes(f, &vs, 1) < 0) return -1;
    } else {
        uint8_t vs[2]; vs[0] = 0x40 | (uint8_t)((tp >> 8) & 0x3F); vs[1] = (uint8_t)(tp & 0xFF);
        if (write_bytes(f, vs, 2) < 0) return -1;
    }
    if (write_bytes(f, track_buf, tp) < 0) return -1;
    return 0;
}

/* Write Cluster with Timecode and SimpleBlock (AVC1 payload) */
static int write_cluster_with_frame(FILE *f, uint64_t cluster_timecode_ms, int16_t frame_timecode, const uint8_t *frame_avc1, int frame_len) {
    if (write_ebml_id(f, 0x1F43B675) < 0) return -1;
    if (write_ebml_size(f, (uint64_t)-1) < 0) return -1;

    /* Timecode (0xE7) - write as 2-byte BE */
    if (write_ebml_uint_elem(f, 0xE7, (uint64_t)cluster_timecode_ms, 2) < 0) return -1;

    /* SimpleBlock (0xA3) */
    if (write_ebml_id(f, 0xA3) < 0) return -1;
    uint64_t payload_size = 1 + 2 + 1 + frame_len;
    if (write_ebml_size(f, payload_size) < 0) return -1;
    /* TrackNumber VINT for track 1 */
    if (write_bytes(f, "\x81", 1) < 0) return -1;
    /* Timecode (int16 BE) */
    if (write_be_uint(f, (uint16_t)frame_timecode, 2) < 0) return -1;
    /* Flags */
    uint8_t flags = 0x00;
    if (frame_len >= 5) {
        const uint8_t *nal = frame_avc1 + 4;
        int nal_type = nal[0] & 0x1F;
        if (nal_type == 5) flags |= 0x80;
    }
    if (write_u8(f, flags) < 0) return -1;
    if (write_bytes(f, frame_avc1, frame_len) < 0) return -1;
    return 0;
}

int main(int argc, char **argv) {
    const char *device = "/dev/video0";
    const char *outmkv = "output.mkv";
    if (argc > 1) outmkv = argv[1];

    signal(SIGINT, handle_sigint);

    int fd = open(device, O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) { perror("open"); return 1; }

    struct v4l2_capability cap;
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) { perror("VIDIOC_QUERYCAP"); close(fd); return 1; }

    struct v4l2_format fmt; memset(&fmt,0,sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 640; fmt.fmt.pix.height = 480;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { perror("VIDIOC_S_FMT"); close(fd); return 1; }

    int width = fmt.fmt.pix.width, height = fmt.fmt.pix.height;
    size_t frame_yuyv = width * height * 2;
    size_t frame_i420 = width * height * 3 / 2;

    struct v4l2_requestbuffers req; memset(&req,0,sizeof(req));
    req.count = 4; req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) { perror("VIDIOC_REQBUFS"); close(fd); return 1; }

    struct buffer *buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) { perror("calloc"); close(fd); return 1; }

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf; memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buf.memory = V4L2_MEMORY_MMAP; buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { perror("VIDIOC_QUERYBUF"); close(fd); return 1; }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ|PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) { perror("mmap"); close(fd); return 1; }
    }
    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf; memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buf.memory = V4L2_MEMORY_MMAP; buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); close(fd); return 1; }
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &t) < 0) { perror("VIDIOC_STREAMON"); close(fd); return 1; }

    /* minih264 setup */
    H264E_create_param_t create_param; H264E_run_param_t run_param; H264E_io_yuv_t yuv;
    uint8_t *i420_buf = NULL; uint8_t *coded_data = NULL; int sizeof_coded_data = 0;
    memset(&create_param,0,sizeof(create_param));
    create_param.width = width; create_param.height = height; create_param.gop = 30;
    create_param.const_input_flag = 1;
    int sizeof_persist = 0, sizeof_scratch = 0;
    int err = H264E_sizeof(&create_param, &sizeof_persist, &sizeof_scratch);
    if (err) { fprintf(stderr,"H264E_sizeof error %d\n", err); goto cleanup_v4l; }
    void *persist = aligned_alloc(64, (size_t)sizeof_persist);
    void *scratch = aligned_alloc(64, (size_t)sizeof_scratch);
    if (!persist || !scratch) { perror("aligned_alloc"); goto cleanup_v4l; }
    err = H264E_init((H264E_persist_t*)persist, &create_param);
    if (err) { fprintf(stderr,"H264E_init error %d\n", err); goto cleanup_enc; }
    i420_buf = aligned_alloc(64, frame_i420);
    if (!i420_buf) { perror("aligned_alloc i420"); goto cleanup_enc; }
    yuv.yuv[0] = i420_buf; yuv.yuv[1] = i420_buf + width*height; yuv.yuv[2] = i420_buf + width*height + (width/2)*(height/2);
    yuv.stride[0] = width; yuv.stride[1] = width/2; yuv.stride[2] = width/2;

    FILE *fout = fopen(outmkv, "wb");
    if (!fout) { perror("fopen out"); goto cleanup_enc; }

    /* get SPS/PPS first */
    uint8_t *sps = NULL, *pps = NULL; int sps_len = 0, pps_len = 0; int got_spspps = 0;
    memset(&run_param,0,sizeof(run_param));
    run_param.frame_type = 0; run_param.encode_speed = 0; run_param.qp_min = 20; run_param.qp_max = 40;
    typedef struct { uint8_t *data; int len; } EncFrame;
    EncFrame *enc_frames = NULL; int enc_count = 0, enc_cap = 0;
    int frames_tried = 0;
    fprintf(stderr,"Starting capture/encode. Press Ctrl+C to stop.\n");
    while (!stop_flag && !got_spspps) {
        fd_set fds; FD_ZERO(&fds); FD_SET(fd,&fds);
        struct timeval tv = {2,0};
        int r = select(fd+1, &fds, NULL, NULL, &tv);
        if (r == -1) { if (errno==EINTR) continue; perror("select"); break; }
        if (r == 0) continue;
        struct v4l2_buffer buf; memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) { if (errno==EAGAIN) continue; perror("VIDIOC_DQBUF"); break; }
        yuyv_to_i420((const uint8_t*)buffers[buf.index].start, i420_buf, width, height);
        int ret = H264E_encode((H264E_persist_t*)persist, (H264E_scratch_t*)scratch, &run_param, &yuv, &coded_data, &sizeof_coded_data);
        if (ret) { fprintf(stderr,"H264E_encode error %d\n", ret); break; }
        if (sizeof_coded_data > 0 && coded_data) {
            if (enc_count >= enc_cap) {
                int newcap = enc_cap ? enc_cap*2 : 16;
                EncFrame *tmp = realloc(enc_frames, newcap * sizeof(EncFrame));
                if (!tmp) { perror("realloc"); break; }
                enc_frames = tmp; enc_cap = newcap;
            }
            enc_frames[enc_count].data = malloc(sizeof_coded_data);
            enc_frames[enc_count].len = sizeof_coded_data;
            memcpy(enc_frames[enc_count].data, coded_data, sizeof_coded_data);
            enc_count++;
            if (extract_sps_pps(coded_data, sizeof_coded_data, &sps, &sps_len, &pps, &pps_len) == 0) got_spspps = 1;
        }
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
        frames_tried++;
        if (frames_tried > 300 && !got_spspps) { fprintf(stderr,"Timeout: no SPS/PPS\n"); break; }
    }
    if (!got_spspps) { fprintf(stderr,"Failed to obtain SPS/PPS; aborting.\n"); goto cleanup_file; }
    int avcc_len = 0; uint8_t *avcc = build_avcc(sps, sps_len, pps, pps_len, &avcc_len);
    if (!avcc) { fprintf(stderr,"Failed to build avcC\n"); goto cleanup_file; }

    /* Write EBML header + Segment */
    if (write_ebml_header_and_segment(fout) < 0) { fprintf(stderr,"Failed EBML header\n"); goto cleanup_file; }
    /* Write Info + Tracks */
    uint64_t timecode_scale = 1000000ULL;
    if (write_info_and_tracks(fout, width, height, timecode_scale, avcc, avcc_len) < 0) { fprintf(stderr,"Failed Info/Tracks\n"); goto cleanup_file; }

    /* Write buffered frames as clusters */
    uint64_t cluster_timecode = 0;
    for (int i = 0; i < enc_count; ++i) {
        int out_len = 0;
        uint8_t *avc1 = annexb_to_avc1(enc_frames[i].data, enc_frames[i].len, &out_len);
        if (!avc1) { free(enc_frames[i].data); continue; }
        if (write_cluster_with_frame(fout, cluster_timecode, 0, avc1, out_len) < 0) { free(avc1); free(enc_frames[i].data); break; }
        free(avc1); free(enc_frames[i].data);
        cluster_timecode += 33;
    }
    free(enc_frames); enc_frames = NULL;

    /* Continue capture and write frames */
    while (!stop_flag) {
        fd_set fds; FD_ZERO(&fds); FD_SET(fd,&fds);
        struct timeval tv = {2,0};
        int r = select(fd+1, &fds, NULL, NULL, &tv);
        if (r == -1) { if (errno==EINTR) continue; perror("select"); break; }
        if (r == 0) continue;
        struct v4l2_buffer buf; memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) { if (errno==EAGAIN) continue; perror("VIDIOC_DQBUF"); break; }
        yuyv_to_i420((const uint8_t*)buffers[buf.index].start, i420_buf, width, height);
        int ret = H264E_encode((H264E_persist_t*)persist, (H264E_scratch_t*)scratch, &run_param, &yuv, &coded_data, &sizeof_coded_data);
        if (ret) { fprintf(stderr,"H264E_encode error %d\n", ret); break; }
        if (sizeof_coded_data > 0 && coded_data) {
            int out_len = 0;
            uint8_t *avc1 = annexb_to_avc1(coded_data, sizeof_coded_data, &out_len);
            if (avc1) {
                if (write_cluster_with_frame(fout, cluster_timecode, 0, avc1, out_len) < 0) { free(avc1); break; }
                free(avc1);
                cluster_timecode += 33;
            }
        }
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
    }

    fprintf(stderr,"Recording finished. Closing file.\n");

cleanup_file:
    if (fout) fclose(fout);
    if (avcc) free(avcc);
    if (sps) free(sps);
    if (pps) free(pps);

cleanup_enc:
    if (i420_buf) free(i420_buf);
    if (persist) free(persist);
    if (scratch) free(scratch);

cleanup_v4l:
    enum v4l2_buf_type tt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    xioctl(fd, VIDIOC_STREAMOFF, &tt);
    if (buffers) {
        for (unsigned int i = 0; i < req.count; ++i) {
            if (buffers[i].start && buffers[i].length) munmap(buffers[i].start, buffers[i].length);
        }
        free(buffers);
    }
    close(fd);
    return 0;
}
