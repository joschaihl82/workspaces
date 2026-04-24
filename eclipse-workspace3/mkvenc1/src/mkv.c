// v4l2_minih264_to_mkv_temp.c
// Capture 640x480 from /dev/video0 -> encode with minih264 -> write temp .h264 -> mkvmerge -> remove temp .h264
// Usage: ./v4l2_minih264_to_mkv_temp [output.mkv]
// Requires minih264e.h in the same directory and mkvmerge installed.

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
#include <sys/stat.h>
#define MINIH264_IMPLEMENTATION
#include "minih264e.h" // place your minih264 header/implementation here

static volatile int stop_flag = 0;
static void handle_sigint(int s) { (void)s; stop_flag = 1; }

struct buffer { void *start; size_t length; };

static int xioctl(int fd, int request, void *arg) {
    int r;
    do { r = ioctl(fd, request, arg); } while (r == -1 && errno == EINTR);
    return r;
}

/* Convert YUYV -> I420 (YUV420p) */
static void yuyv_to_i420(const uint8_t *src, uint8_t *dst, int width, int height) {
    uint8_t *y_plane = dst;
    uint8_t *u_plane = y_plane + width * height;
    uint8_t *v_plane = u_plane + (width/2)*(height/2);

    // Y plane
    for (int row = 0; row < height; ++row) {
        const uint8_t *s = src + row * width * 2;
        uint8_t *y = y_plane + row * width;
        for (int col = 0; col < width; col += 2) {
            y[col + 0] = s[0];
            y[col + 1] = s[2];
            s += 4;
        }
    }

    // U/V planes (4:2:0)
    for (int row = 0; row < height; row += 2) {
        const uint8_t *s0 = src + row * width * 2;
        const uint8_t *s1 = src + (row + 1) * width * 2;
        uint8_t *u = u_plane + (row/2) * (width/2);
        uint8_t *v = v_plane + (row/2) * (width/2);
        for (int col = 0; col < width; col += 2) {
            uint8_t u0 = s0[1];
            uint8_t v0 = s0[3];
            uint8_t u1 = s1[1];
            uint8_t v1 = s1[3];
            u[col/2] = (uint8_t)(((int)u0 + (int)u1) >> 1);
            v[col/2] = (uint8_t)(((int)v0 + (int)v1) >> 1);
            s0 += 4;
            s1 += 4;
        }
    }
}

/* Create a unique temporary filename in /tmp and return malloc'd string. Caller must free. */
static char *make_temp_h264_name(void) {
    char *path = malloc(256);
    if (!path) return NULL;
    pid_t pid = getpid();
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    snprintf(path, 256, "/tmp/v4l2_minih264_%d_%ld.h264", (int)pid, ts.tv_nsec % 1000000);
    return path;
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

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 640;
    fmt.fmt.pix.height = 480;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        perror("VIDIOC_S_FMT");
        close(fd);
        return 1;
    }

    int width = fmt.fmt.pix.width;
    int height = fmt.fmt.pix.height;
    size_t frame_yuyv = width * height * 2;
    size_t frame_i420 = width * height * 3 / 2;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0) { perror("VIDIOC_REQBUFS"); close(fd); return 1; }

    struct buffer *buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) { perror("calloc"); close(fd); return 1; }

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { perror("VIDIOC_QUERYBUF"); close(fd); return 1; }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) { perror("mmap"); close(fd); return 1; }
    }

    for (unsigned int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); close(fd); return 1; }
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) { perror("VIDIOC_STREAMON"); close(fd); return 1; }

    // --- minih264 setup ---
    H264E_create_param_t create_param;
    H264E_run_param_t run_param;
    H264E_io_yuv_t yuv;
    uint8_t *i420_buf = NULL;
    uint8_t *coded_data = NULL;
    int sizeof_coded_data = 0;

    memset(&create_param, 0, sizeof(create_param));
    create_param.width = width;
    create_param.height = height;
    create_param.gop = 30;
    create_param.fine_rate_control_flag = 0;
    create_param.const_input_flag = 1;
    create_param.vbv_size_bytes = 0;
    create_param.temporal_denoise_flag = 0;
    create_param.max_long_term_reference_frames = 0;

    int sizeof_persist = 0, sizeof_scratch = 0;
    int err = H264E_sizeof(&create_param, &sizeof_persist, &sizeof_scratch);
    if (err) { fprintf(stderr, "H264E_sizeof error %d\n", err); goto cleanup_v4l; }

    void *persist = aligned_alloc(64, (size_t)sizeof_persist);
    void *scratch = aligned_alloc(64, (size_t)sizeof_scratch);
    if (!persist || !scratch) { perror("aligned_alloc"); goto cleanup_v4l; }

    err = H264E_init((H264E_persist_t*)persist, &create_param);
    if (err) { fprintf(stderr, "H264E_init error %d\n", err); goto cleanup_enc; }

    i420_buf = aligned_alloc(64, frame_i420);
    if (!i420_buf) { perror("aligned_alloc i420"); goto cleanup_enc; }

    yuv.yuv[0] = i420_buf;
    yuv.yuv[1] = i420_buf + width*height;
    yuv.yuv[2] = i420_buf + width*height + (width/2)*(height/2);
    yuv.stride[0] = width;
    yuv.stride[1] = width/2;
    yuv.stride[2] = width/2;

    // create temp h264 filename
    char *temp_h264 = make_temp_h264_name();
    if (!temp_h264) { perror("malloc temp name"); goto cleanup_enc; }

    FILE *fout = fopen(temp_h264, "wb");
    if (!fout) { perror("fopen temp"); goto cleanup_tempname; }

    memset(&run_param, 0, sizeof(run_param));
    run_param.frame_type = 0;
    run_param.encode_speed = 0;
    run_param.qp_min = 20;
    run_param.qp_max = 40;
    run_param.desired_frame_bytes = 0;

    fprintf(stderr, "Recording %dx%d from %s -> (temp h264) -> %s\n", width, height, device, outmkv);
    fprintf(stderr, "Temporary file: %s (deleted after mux). Press Ctrl+C to stop.\n", temp_h264);

    // Main loop
    while (!stop_flag) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv = {2, 0};
        int r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1) { if (errno == EINTR) continue; perror("select"); break; }
        if (r == 0) continue;

        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) { if (errno == EAGAIN) continue; perror("VIDIOC_DQBUF"); break; }

        // Convert and encode
        yuyv_to_i420((const uint8_t*)buffers[buf.index].start, i420_buf, width, height);

        int ret = H264E_encode((H264E_persist_t*)persist, (H264E_scratch_t*)scratch, &run_param, &yuv, &coded_data, &sizeof_coded_data);
        if (ret) { fprintf(stderr, "H264E_encode error %d\n", ret); break; }

        if (sizeof_coded_data > 0 && coded_data) {
            if (fwrite(coded_data, 1, (size_t)sizeof_coded_data, fout) != (size_t)sizeof_coded_data) {
                perror("fwrite");
                break;
            }
            fflush(fout);
        }

        if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
    }

    // close temp h264 file
    fclose(fout);

    // Run mkvmerge to create final MKV, then delete temp file
    {
        char cmd[1024];
        // Use mkvmerge to read raw h264 and create mkv.
        // We pass the temp file as input; mkvmerge will parse Annex-B and set codec private data.
        // Overwrite output if exists.
        snprintf(cmd, sizeof(cmd), "mkvmerge -o \"%s\" \"%s\" 2>&1", outmkv, temp_h264);
        int rc = system(cmd);
        if (rc != 0) {
            fprintf(stderr, "mkvmerge failed (rc=%d). You can run: mkvmerge -o \"%s\" \"%s\"\n", rc, outmkv, temp_h264);
        } else {
            fprintf(stderr, "Created %s\n", outmkv);
        }
        // remove temp file regardless of mkvmerge success
        if (unlink(temp_h264) != 0) {
            perror("unlink temp_h264");
        } else {
            fprintf(stderr, "Removed temporary file %s\n", temp_h264);
        }
    }

cleanup_tempname:
    free(temp_h264);

cleanup_enc:
    if (i420_buf) free(i420_buf);
    if (persist) free(persist);
    if (scratch) free(scratch);

cleanup_v4l:
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    xioctl(fd, VIDIOC_STREAMOFF, &t);
    if (buffers) {
        for (unsigned int i = 0; i < req.count; ++i) {
            if (buffers[i].start && buffers[i].length)
                munmap(buffers[i].start, buffers[i].length);
        }
        free(buffers);
    }
    close(fd);

    fprintf(stderr, "Stopped.\n");
    return 0;
}
