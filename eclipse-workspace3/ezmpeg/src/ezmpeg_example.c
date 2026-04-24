// v4l2_ezmpeg_capture.c
// Capture from /dev/video0 (V4L2) at 640x480@30fps and encode with ezMPEG

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>
#include <time.h>
#include "ezmpeg.h"

#define DEVICE        "/dev/video0"
#define WIDTH         640
#define HEIGHT        480
#define FPS_NUM       30
#define FPS_DEN       1
#define FRAME_COUNT   300   // number of frames to capture; change as needed
#define CLEAR(x) memset(&(x), 0, sizeof(x))

struct buffer {
    void *start;
    size_t length;
};

static int xioctl(int fd, int request, void *arg)
{
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

/* Convert YUYV (YUY2) to RGB24 */
static void yuyv_to_rgb24(unsigned char *yuyv, unsigned char *rgb, int width, int height)
{
    int i, j;
    int y0, u, y1, v;
    int r, g, b;
    unsigned char *p = yuyv;
    unsigned char *q = rgb;

    for (i = 0; i < height; i++) {
        for (j = 0; j < width; j += 2) {
            y0 = p[0];
            u  = p[1];
            y1 = p[2];
            v  = p[3];

            // pixel 0
            r = (int)(y0 + 1.402 * (v - 128));
            g = (int)(y0 - 0.344136 * (u - 128) - 0.714136 * (v - 128));
            b = (int)(y0 + 1.772 * (u - 128));
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            q[0] = (unsigned char)r;
            q[1] = (unsigned char)g;
            q[2] = (unsigned char)b;

            // pixel 1
            r = (int)(y1 + 1.402 * (v - 128));
            g = (int)(y1 - 0.344136 * (u - 128) - 0.714136 * (v - 128));
            b = (int)(y1 + 1.772 * (u - 128));
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            q[3] = (unsigned char)r;
            q[4] = (unsigned char)g;
            q[5] = (unsigned char)b;

            p += 4;
            q += 6;
        }
    }
}

int main(int argc, char *argv[])
{
    int fd = -1;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_buffer buf;
    enum v4l2_buf_type type;
    struct buffer *buffers = NULL;
    unsigned int n_buffers;
    fd_set fds;
    struct timeval tv;
    int r, i;
    ezMPEGStream ms;
    unsigned char *rgb_frame = NULL;

    /* Open device */
    fd = open(DEVICE, O_RDWR | O_NONBLOCK, 0);
    if (fd == -1) {
        perror("Opening video device");
        return 1;
    }

    /* Set format */
    CLEAR(fmt);
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = WIDTH;
    fmt.fmt.pix.height = HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_INTERLACED;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) == -1) {
        perror("Setting Pixel Format");
        close(fd);
        return 1;
    }

    /* Set frame rate */
    struct v4l2_streamparm streamparm;
    CLEAR(streamparm);
    streamparm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_G_PARM, &streamparm) == -1) {
        perror("VIDIOC_G_PARM");
    } else {
        streamparm.parm.capture.timeperframe.numerator = FPS_DEN;
        streamparm.parm.capture.timeperframe.denominator = FPS_NUM;
        if (xioctl(fd, VIDIOC_S_PARM, &streamparm) == -1) {
            perror("VIDIOC_S_PARM");
        }
    }

    /* Request buffers (MMAP) */
    CLEAR(req);
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) == -1) {
        perror("VIDIOC_REQBUFS");
        close(fd);
        return 1;
    }

    buffers = calloc(req.count, sizeof(*buffers));
    if (!buffers) {
        fprintf(stderr, "Out of memory\n");
        close(fd);
        return 1;
    }

    for (n_buffers = 0; n_buffers < req.count; ++n_buffers) {
        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = n_buffers;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) == -1) {
            perror("VIDIOC_QUERYBUF");
            close(fd);
            return 1;
        }

        buffers[n_buffers].length = buf.length;
        buffers[n_buffers].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[n_buffers].start == MAP_FAILED) {
            perror("mmap");
            close(fd);
            return 1;
        }
    }

    /* Queue the buffers */
    for (i = 0; i < (int)n_buffers; ++i) {
        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) {
            perror("VIDIOC_QBUF");
            close(fd);
            return 1;
        }
    }

    /* Start streaming */
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &type) == -1) {
        perror("VIDIOC_STREAMON");
        close(fd);
        return 1;
    }

    /* Allocate RGB frame buffer for ezMPEG (RGB24) */
    rgb_frame = malloc(3 * WIDTH * HEIGHT);
    if (!rgb_frame) {
        fprintf(stderr, "Failed to allocate RGB buffer\n");
        close(fd);
        return 1;
    }

    /* Initialize ezMPEG */
    if (!ezMPEG_Init(&ms, "ezmpeg_capture.mpeg", WIDTH, HEIGHT, FPS_NUM, 30, 2))
        fprintf(stderr, "ezMPEG_Init error: %s\n", ezMPEG_GetLastError(&ms));
    if (!ezMPEG_Start(&ms))
        fprintf(stderr, "ezMPEG_Start error: %s\n", ezMPEG_GetLastError(&ms));

    /* Capture loop */
    for (i = 0; i < FRAME_COUNT; ++i) {
        FD_ZERO(&fds);
        FD_SET(fd, &fds);

        /* Timeout: 2 seconds */
        tv.tv_sec = 2;
        tv.tv_usec = 0;

        r = select(fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1) {
            if (EINTR == errno)
                continue;
            perror("select");
            break;
        }
        if (r == 0) {
            fprintf(stderr, "select timeout\n");
            break;
        }

        /* Dequeue buffer */
        CLEAR(buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd, VIDIOC_DQBUF, &buf) == -1) {
            if (errno == EAGAIN)
                continue;
            perror("VIDIOC_DQBUF");
            break;
        }

        /* Convert YUYV to RGB24 */
        yuyv_to_rgb24((unsigned char *)buffers[buf.index].start, rgb_frame, WIDTH, HEIGHT);

        /* Add frame to ezMPEG */
        if (!ezMPEG_Add(&ms, rgb_frame))
            fprintf(stderr, "ezMPEG_Add error: %s\n", ezMPEG_GetLastError(&ms));

        /* Re-queue buffer */
        if (xioctl(fd, VIDIOC_QBUF, &buf) == -1) {
            perror("VIDIOC_QBUF");
            break;
        }
    }

    /* Stop streaming */
    if (xioctl(fd, VIDIOC_STREAMOFF, &type) == -1)
        perror("VIDIOC_STREAMOFF");

    /* Finalize ezMPEG */
    if (!ezMPEG_Finalize(&ms))
        fprintf(stderr, "ezMPEG_Finalize error: %s\n", ezMPEG_GetLastError(&ms));

    /* Cleanup */
    for (i = 0; i < (int)n_buffers; ++i)
        munmap(buffers[i].start, buffers[i].length);
    free(buffers);
    free(rgb_frame);
    close(fd);

    return 0;
}
