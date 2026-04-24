/*
 * v4l2_to_mp4_amalgamated.c
 *
 * Single-file program that captures H.264 from a V4L2 device (/dev/video0)
 * at 640x480@25fps and muxes into an MP4 file using minimp4.
 *
 * Requirements:
 *  - minimp4.h must be available in the include path (this file uses the
 *    minimp4 API: MP4E_open, MP4E_close, mp4_h26x_write_init,
 *    mp4_h26x_write_nal, mp4_h26x_write_close).
 *
 * Build:
 *   gcc -O2 -o v4l2_to_mp4_amalgamated v4l2_to_mp4_amalgamated.c
 *
 * Run:
 *   ./v4l2_to_mp4_amalgamated /dev/video0 out.mp4 [seconds]
 *
 * Notes:
 *  - The V4L2 device must output H.264 (V4L2_PIX_FMT_H264). If it outputs raw
 *    frames, you need an encoder before muxing.
 *  - This program detects Annex-B (start-code) and AVCC (length-prefixed)
 *    formats and converts AVCC to Annex-B before passing NALs to minimp4.
 *  - SPS/PPS NALs are buffered and written to the MP4 writer before frames.
 */

#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <signal.h>
#include <linux/videodev2.h>
#include <time.h>
#include <sys/select.h>

#define VIDEO_FPS 25
#define WIDTH 640
#define HEIGHT 480
#define TIMESCALE 90000

static volatile int keep_running = 1;
static void sigint_handler(int sig) { (void)sig; keep_running = 0; }

typedef struct {
    void *start;
    size_t length;
} Buffer;

static int32_t get_nal_size_annexb(uint8_t *buf, int32_t size)
{
    int32_t pos = 3;
    while ((size - pos) > 3)
    {
        if (buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 1)
            return pos;
        if (buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 0 && buf[pos + 3] == 1)
            return pos;
        pos++;
    }
    return size;
}

static int start_code_len(const uint8_t *ptr, int32_t remaining)
{
    if (remaining >= 4 && ptr[0] == 0x00 && ptr[1] == 0x00 && ptr[2] == 0x00 && ptr[3] == 0x01) return 4;
    if (remaining >= 3 && ptr[0] == 0x00 && ptr[1] == 0x00 && ptr[2] == 0x01) return 3;
    return 0;
}

static int h264_nal_type(const uint8_t *nal, int32_t nal_size, int sc_len)
{
    if (nal_size <= sc_len) return -1;
    uint8_t header = nal[sc_len];
    return header & 0x1F;
}

/* Simple NAL buffer for SPS/PPS */
typedef struct {
    uint8_t *data;
    int32_t size;
} NAL_BUF;

static void nalbuf_init(NAL_BUF *b) { b->data = NULL; b->size = 0; }
static void nalbuf_free(NAL_BUF *b) { if (b->data) free(b->data); b->data = NULL; b->size = 0; }
static int nalbuf_set(NAL_BUF *b, const uint8_t *src, int32_t sz)
{
    nalbuf_free(b);
    if (sz <= 0) return 0;
    b->data = (uint8_t*)malloc(sz);
    if (!b->data) return -1;
    memcpy(b->data, src, sz);
    b->size = sz;
    return 0;
}

/* MP4 writer wrapper */
typedef struct {
    MP4E_mux_t *mux;
    mp4_h26x_writer_t writer;
    FILE *fout;
} MP4WriterCtx;

static int write_callback_file(int64_t offset, const void *buffer, size_t size, void *token)
{
    FILE *f = (FILE*)token;
    if (!f) return 1;
    if (fseek(f, offset, SEEK_SET) != 0) return 1;
    size_t r = fwrite(buffer, 1, size, f);
    return r != size;
}

static int write_one_nal(mp4_h26x_writer_t *mp4wr, uint8_t *ptr, int32_t nal_size)
{
    if (nal_size <= 0) return -1;
    if (MP4E_STATUS_OK != mp4_h26x_write_nal(mp4wr, ptr, nal_size, TIMESCALE / VIDEO_FPS)) {
        return -1;
    }
    return 0;
}

/* Parse avcC (AVCDecoderConfigurationRecord) to extract SPS/PPS if present.
 * ptr points to avcC data, size is available bytes.
 * On success, sets sps and pps (allocated with start codes included) and returns 0.
 * On failure returns -1.
 */
static int parse_avcc_and_extract_sps_pps(const uint8_t *ptr, int32_t size, NAL_BUF *sps, NAL_BUF *pps)
{
    if (!ptr || size < 7) return -1;
    const uint8_t *p = ptr;
    if (p[0] != 0x01) return -1; // not avcC
    int pos = 5; // skip configurationVersion..lengthSizeMinusOne
    if (pos >= size) return -1;
    int num_sps = p[pos++] & 0x1F;
    for (int i = 0; i < num_sps; ++i) {
        if (pos + 2 > size) return -1;
        int sps_len = (p[pos] << 8) | p[pos + 1];
        pos += 2;
        if (pos + sps_len > size) return -1;
        int total = 4 + sps_len;
        uint8_t *tmp = (uint8_t*)malloc(total);
        if (!tmp) return -1;
        tmp[0] = 0x00; tmp[1] = 0x00; tmp[2] = 0x00; tmp[3] = 0x01;
        memcpy(tmp + 4, p + pos, sps_len);
        if (nalbuf_set(sps, tmp, total) < 0) { free(tmp); return -1; }
        free(tmp);
        pos += sps_len;
    }
    if (pos >= size) return -1;
    int num_pps = p[pos++];
    for (int i = 0; i < num_pps; ++i) {
        if (pos + 2 > size) return -1;
        int pps_len = (p[pos] << 8) | p[pos + 1];
        pos += 2;
        if (pos + pps_len > size) return -1;
        int total = 4 + pps_len;
        uint8_t *tmp = (uint8_t*)malloc(total);
        if (!tmp) return -1;
        tmp[0] = 0x00; tmp[1] = 0x00; tmp[2] = 0x00; tmp[3] = 0x01;
        memcpy(tmp + 4, p + pos, pps_len);
        if (nalbuf_set(pps, tmp, total) < 0) { free(tmp); return -1; }
        free(tmp);
        pos += pps_len;
    }
    return 0;
}

/* Main: capture from V4L2 and mux into MP4 using minimp4 */
int main(int argc, char **argv)
{
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "Usage: %s /dev/videoX output.mp4 [seconds]\n", argv[0]);
        return 1;
    }

    const char *devname = argv[1];
    const char *outname = argv[2];
    int capture_seconds = 0;
    if (argc == 4) capture_seconds = atoi(argv[3]);

    signal(SIGINT, sigint_handler);

    int fd = open(devname, O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) {
        perror("open device");
        return 1;
    }

    struct v4l2_capability cap;
    if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        perror("VIDIOC_QUERYCAP");
        close(fd);
        return 1;
    }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = WIDTH;
    fmt.fmt.pix.height = HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264; // device must support H264
    fmt.fmt.pix.field = V4L2_FIELD_ANY;

    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        return 1;
    }

    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = VIDEO_FPS;
    if (ioctl(fd, VIDIOC_S_PARM, &parm) < 0) {
        // Not fatal
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        return 1;
    }
    if (req.count < 2) {
        fprintf(stderr, "Insufficient buffer memory\n");
        close(fd);
        return 1;
    }

    Buffer *buffers = calloc(req.count, sizeof(Buffer));
    if (!buffers) {
        perror("calloc buffers");
        close(fd);
        return 1;
    }

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            perror("VIDIOC_QUERYBUF");
            for (unsigned int j = 0; j < i; ++j)
                munmap(buffers[j].start, buffers[j].length);
            free(buffers);
            close(fd);
            return 1;
        }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) {
            perror("mmap");
            for (unsigned int j = 0; j < i; ++j)
                munmap(buffers[j].start, buffers[j].length);
            free(buffers);
            close(fd);
            return 1;
        }
    }

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
        }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        for (unsigned int i = 0; i < req.count; ++i)
            munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    FILE *fout = fopen(outname, "wb");
    if (!fout) {
        perror("open output file");
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < req.count; ++i)
            munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    MP4WriterCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fout = fout;
    ctx.mux = MP4E_open(1 /*sequential*/, 0 /*fragmentation*/, fout, write_callback_file);
    if (!ctx.mux) {
        fprintf(stderr, "MP4E_open failed\n");
        fclose(fout);
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < req.count; ++i)
            munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }
    if (MP4E_STATUS_OK != mp4_h26x_write_init(&ctx.writer, ctx.mux, WIDTH, HEIGHT, 0 /*is_hevc*/)) {
        fprintf(stderr, "mp4_h26x_write_init failed\n");
        MP4E_close(ctx.mux);
        fclose(fout);
        ioctl(fd, VIDIOC_STREAMOFF, &type);
        for (unsigned int i = 0; i < req.count; ++i)
            munmap(buffers[i].start, buffers[i].length);
        free(buffers);
        close(fd);
        return 1;
    }

    NAL_BUF sps = {0}, pps = {0};
    nalbuf_init(&sps);
    nalbuf_init(&pps);
    int sps_pps_written = 0;
    int avcc_parsed = 0;

    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    while (keep_running) {
        if (capture_seconds > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double elapsed = (now.tv_sec - start_ts.tv_sec) + (now.tv_nsec - start_ts.tv_nsec) / 1e9;
            if (elapsed >= capture_seconds)
                break;
        }

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (r == 0) continue;

        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        uint8_t *data = (uint8_t*)buffers[buf.index].start;
        int32_t data_len = buf.bytesused;
        if (data_len <= 0) {
            if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
                perror("VIDIOC_QBUF requeue");
                break;
            }
            continue;
        }

        uint8_t *ptr = data;
        int32_t remaining = data_len;

        // Detect Annex-B vs AVCC
        int is_annexb = 0;
        if (remaining >= 4 && ptr[0] == 0x00 && ptr[1] == 0x00 && ptr[2] == 0x00 && ptr[3] == 0x01)
            is_annexb = 1;
        else if (remaining >= 3 && ptr[0] == 0x00 && ptr[1] == 0x00 && ptr[2] == 0x01)
            is_annexb = 1;

        if (!avcc_parsed && !is_annexb) {
            // Check if this buffer contains avcC (configuration record) at start (first byte == 0x01)
            if (remaining >= 7 && ptr[0] == 0x01) {
                if (parse_avcc_and_extract_sps_pps(ptr, remaining, &sps, &pps) == 0) {
                    avcc_parsed = 1;
                    // requeue and continue
                    if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
                        perror("VIDIOC_QBUF requeue");
                        break;
                    }
                    continue;
                }
            }
        }

        if (is_annexb) {
            while (remaining > 0) {
                int sc_len = start_code_len(ptr, remaining);
                if (!sc_len) {
                    ptr++; remaining--;
                    continue;
                }
                uint8_t *nal_start = ptr;
                int32_t nal_buf_size = remaining;
                int32_t nal_total_size = get_nal_size_annexb(nal_start, nal_buf_size);
                if (nal_total_size <= sc_len) {
                    ptr += sc_len;
                    remaining -= sc_len;
                    continue;
                }
                int nal_type = h264_nal_type(nal_start, nal_total_size, sc_len);

                if (nal_type == 7) { // SPS
                    if (nalbuf_set(&sps, nal_start, nal_total_size) < 0) {
                        fprintf(stderr, "Failed to store SPS\n");
                    }
                } else if (nal_type == 8) { // PPS
                    if (nalbuf_set(&pps, nal_start, nal_total_size) < 0) {
                        fprintf(stderr, "Failed to store PPS\n");
                    }
                } else {
                    if (!sps_pps_written && sps.data && pps.data) {
                        if (write_one_nal(&ctx.writer, sps.data, sps.size) < 0 ||
                            write_one_nal(&ctx.writer, pps.data, pps.size) < 0) {
                            fprintf(stderr, "mp4_h26x_write_nal failed while writing SPS/PPS\n");
                            keep_running = 0;
                            break;
                        }
                        sps_pps_written = 1;
                    }
                    if (!sps_pps_written && !(sps.data && pps.data)) {
                        // drop until SPS/PPS available
                    } else {
                        if (write_one_nal(&ctx.writer, nal_start, nal_total_size) < 0) {
                            fprintf(stderr, "mp4_h26x_write_nal failed (annexb nal_type=%d len=%d)\n", nal_type, nal_total_size);
                            keep_running = 0;
                            break;
                        }
                    }
                }

                ptr += nal_total_size;
                remaining -= nal_total_size;
            }
        } else {
            // AVCC: length-prefixed NALs (4-byte big-endian length)
            while (remaining > 4) {
                uint32_t nal_len = (ptr[0] << 24) | (ptr[1] << 16) | (ptr[2] << 8) | ptr[3];
                if (nal_len == 0 || nal_len > (uint32_t)(remaining - 4)) {
                    // corrupted or incomplete length; abort parsing this buffer
                    break;
                }
                uint8_t *nal_payload = ptr + 4;
                int nal_type = nal_payload[0] & 0x1F;

                int total_size = 4 + nal_len;
                uint8_t *tmp = (uint8_t*)malloc(total_size);
                if (!tmp) {
                    fprintf(stderr, "malloc failed\n");
                    keep_running = 0;
                    break;
                }
                tmp[0] = 0x00; tmp[1] = 0x00; tmp[2] = 0x00; tmp[3] = 0x01;
                memcpy(tmp + 4, nal_payload, nal_len);

                if (nal_type == 7) { // SPS
                    if (nalbuf_set(&sps, tmp, total_size) < 0) {
                        fprintf(stderr, "Failed to store SPS (AVCC)\n");
                    }
                    free(tmp);
                } else if (nal_type == 8) { // PPS
                    if (nalbuf_set(&pps, tmp, total_size) < 0) {
                        fprintf(stderr, "Failed to store PPS (AVCC)\n");
                    }
                    free(tmp);
                } else {
                    if (!sps_pps_written && sps.data && pps.data) {
                        if (write_one_nal(&ctx.writer, sps.data, sps.size) < 0 ||
                            write_one_nal(&ctx.writer, pps.data, pps.size) < 0) {
                            fprintf(stderr, "mp4_h26x_write_nal failed while writing SPS/PPS (AVCC)\n");
                            free(tmp);
                            keep_running = 0;
                            break;
                        }
                        sps_pps_written = 1;
                    }
                    if (!sps_pps_written && !(sps.data && pps.data)) {
                        // drop frame until SPS/PPS available
                        free(tmp);
                    } else {
                        if (write_one_nal(&ctx.writer, tmp, total_size) < 0) {
                            fprintf(stderr, "mp4_h26x_write_nal failed (avcc nal_type=%d len=%d)\n", nal_type, total_size);
                            free(tmp);
                            keep_running = 0;
                            break;
                        }
                        free(tmp);
                    }
                }

                ptr += 4 + nal_len;
                remaining -= 4 + nal_len;
            }
        }

        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF requeue");
            break;
        }
    }

    // Finalize: if SPS/PPS were buffered but not written, write them now
    if (!sps_pps_written && sps.data && pps.data) {
        write_one_nal(&ctx.writer, sps.data, sps.size);
        write_one_nal(&ctx.writer, pps.data, pps.size);
    }

    // Close writer and mux
    mp4_h26x_write_close(&ctx.writer);
    MP4E_close(ctx.mux);

    if (fout) fclose(fout);

    ioctl(fd, VIDIOC_STREAMOFF, &type);
    for (unsigned int i = 0; i < req.count; ++i)
        munmap(buffers[i].start, buffers[i].length);
    free(buffers);
    nalbuf_free(&sps);
    nalbuf_free(&pps);
    close(fd);

    return 0;
}
