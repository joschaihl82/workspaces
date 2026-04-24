// v4l2_h264.c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>

struct buffer { void *start; size_t length; };

static int xioctl(int fd, int request, void *arg) {
    int r;
    do r = ioctl(fd, request, arg);
    while (r == -1 && errno == EINTR);
    return r;
}

/* Detect whether buffer is Annex-B (start codes) or AVCC (length prefixed).
   Return 1 for Annex-B, 0 for AVCC, -1 unknown. */
static int detect_format(uint8_t *buf, size_t len) {
    if (len >= 4 && buf[0]==0x00 && buf[1]==0x00 && buf[2]==0x00 && buf[3]==0x01) return 1;
    if (len >= 4) {
        /* check if first 4 bytes look like a NAL length (reasonable) */
        uint32_t n = (buf[0]<<24)|(buf[1]<<16)|(buf[2]<<8)|buf[3];
        if (n > 0 && n <= len - 4) return 0;
    }
    return -1;
}

/* Convert AVCC (4-byte length prefixed NALs) to Annex-B in-place into out file */
static void write_avcc_as_annexb(FILE *fout, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off + 4 <= len) {
        uint32_t n = (buf[off]<<24)|(buf[off+1]<<16)|(buf[off+2]<<8)|buf[off+3];
        off += 4;
        if (n == 0 || off + n > len) break;
        uint8_t start[4] = {0,0,0,1};
        fwrite(start,1,4,fout);
        fwrite(buf + off, 1, n, fout);
        off += n;
    }
}

/* Write buffer that already contains Annex-B NALs */
static void write_annexb(FILE *fout, uint8_t *buf, size_t len) {
    fwrite(buf, 1, len, fout);
}

/* Try to extract SPS/PPS from AVCC extradata (if provided via V4L2) */
/* For simplicity we search for NAL type 7/8 in the first captured buffers. */
int main(void) {
    const char *dev = "/dev/video0";
    int fd = open(dev, O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) { perror("open"); return 1; }

    struct v4l2_format fmt;
    memset(&fmt,0,sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 640;
    fmt.fmt.pix.height = 480;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264; // request H264 from device
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        return 1;
    }

    struct v4l2_requestbuffers req;
    memset(&req,0,sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        return 1;
    }

    struct buffer *buffers = calloc(req.count, sizeof(*buffers));
    for (unsigned i=0;i<req.count;i++) {
        struct v4l2_buffer buf;
        memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { perror("VIDIOC_QUERYBUF"); return 1; }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) { perror("mmap"); return 1; }
    }

    for (unsigned i=0;i<req.count;i++) {
        struct v4l2_buffer buf;
        memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); return 1; }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) { perror("VIDIOC_STREAMON"); return 1; }

    FILE *fout = fopen("out.h264","wb");
    if (!fout) { perror("fopen"); return 1; }

    printf("capturing encoded frames...\n");
    int frames = 0;
    int detected = -1; /* -1 unknown, 0 avcc, 1 annexb */
    int wrote_spspps = 0;

    while (frames < 120) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv = {2,0};
        int r = select(fd+1, &fds, NULL, NULL, &tv);
        if (r <= 0) { if (r==0) continue; perror("select"); break; }

        struct v4l2_buffer buf;
        memset(&buf,0,sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF"); break;
        }

        uint8_t *data = (uint8_t*)buffers[buf.index].start;
        size_t len = buf.bytesused;

        if (detected == -1) detected = detect_format(data, len);

        if (detected == 1) {
            /* Annex-B already */
            /* Optionally scan for SPS/PPS and write them before first IDR if needed.
               For simplicity we just write the buffer as-is. */
            write_annexb(fout, data, len);
        } else if (detected == 0) {
            /* AVCC: convert to Annex-B */
            write_avcc_as_annexb(fout, data, len);
        } else {
            /* unknown: write raw */
            fwrite(data,1,len,fout);
        }

        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }

        frames++;
        printf("."); fflush(stdout);
    }

    printf("\nfinished capture\n");
    fclose(fout);

    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    xioctl(fd, VIDIOC_STREAMOFF, &type);
    for (unsigned i=0;i<req.count;i++) munmap(buffers[i].start, buffers[i].length);
    free(buffers);
    close(fd);
    return 0;
}
