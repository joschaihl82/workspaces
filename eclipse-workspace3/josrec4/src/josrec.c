// tiny_v4l2_turbo_rec_color.c
// OPTIMIZED for HIGH COMPRESSION (color variant)
// - Color (RGB) encoding using libjpeg-turbo
// - Smaller blocks (16x16) to preserve color detail
// - Motion detection on luma (Y) to remain efficient
// Build: gcc -O3 -o v4l2_turbo_color tiny_v4l2_turbo_rec_color.c -lturbojpeg -lz
// Run: sudo ./v4l2_turbo_color out.jos

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/videodev2.h>
#include <errno.h>
#include <zlib.h>
#include <turbojpeg.h>

#define DEVICE "/dev/video0"
#define WIDTH 640
#define HEIGHT 480
#define FPS 30
#define THRESHOLD 20

#define BLOCK_W 16
#define BLOCK_H 16

#define KEY_QUALITY 30
#define DIFF_QUALITY 20

struct buffer { void *start; size_t length; };

// Convert YUYV to both grayscale (Y) and RGB
static void yuyv_to_gray_and_rgb(unsigned char *yuyv, unsigned char *gray, unsigned char *rgb, int w, int h) {
    int pixels = w * h;
    unsigned char *src = yuyv;
    unsigned char *g = gray;
    unsigned char *r = rgb;
    for (int i = 0; i < pixels; i += 2) {
        // Y0 U0 Y1 V0
        int Y0 = src[0];
        int U  = src[1];
        int Y1 = src[2];
        int V  = src[3];

        // store luma
        g[0] = (unsigned char)Y0;
        g[1] = (unsigned char)Y1;

        // convert YUV to RGB for pixel 0
        int C = Y0 - 16;
        int D = U - 128;
        int E = V - 128;
        int R0 = (298 * C + 409 * E + 128) >> 8;
        int G0 = (298 * C - 100 * D - 208 * E + 128) >> 8;
        int B0 = (298 * C + 516 * D + 128) >> 8;
        if (R0 < 0) R0 = 0; if (R0 > 255) R0 = 255;
        if (G0 < 0) G0 = 0; if (G0 > 255) G0 = 255;
        if (B0 < 0) B0 = 0; if (B0 > 255) B0 = 255;

        // pixel 1
        C = Y1 - 16;
        int R1 = (298 * C + 409 * E + 128) >> 8;
        int G1 = (298 * C - 100 * D - 208 * E + 128) >> 8;
        int B1 = (298 * C + 516 * D + 128) >> 8;
        if (R1 < 0) R1 = 0; if (R1 > 255) R1 = 255;
        if (G1 < 0) G1 = 0; if (G1 > 255) G1 = 255;
        if (B1 < 0) B1 = 0; if (B1 > 255) B1 = 255;

        // write RGB (pixel 0)
        r[0] = (unsigned char)R0;
        r[1] = (unsigned char)G0;
        r[2] = (unsigned char)B0;
        // write RGB (pixel 1)
        r[3] = (unsigned char)R1;
        r[4] = (unsigned char)G1;
        r[5] = (unsigned char)B1;

        src += 4;
        g += 2;
        r += 6;
    }
}

// Encode RGB to JPEG using libjpeg-turbo
static unsigned char *tj_encode_rgb_to_jpeg(unsigned char *rgb, int width, int height, int quality, unsigned long *jpegSize) {
    tjhandle tj = tjInitCompress();
    if (!tj) return NULL;
    unsigned char *jpegBuf = NULL;
    int pitch = width * 3;
    int subsamp = TJSAMP_420; // good color/size tradeoff
    int flags = TJFLAG_FASTDCT;

    if (tjCompress2(tj, rgb, width, pitch, height, TJPF_RGB,
                    &jpegBuf, jpegSize, subsamp, quality, flags) != 0) {
        tjDestroy(tj);
        if (jpegBuf) tjFree(jpegBuf);
        return NULL;
    }
    tjDestroy(tj);
    return jpegBuf;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s out.jos\n", argv[0]);
        return 1;
    }
    const char *outname = argv[1];

    int fd = open(DEVICE, O_RDWR);
    if (fd < 0) { perror("open device"); return 1; }

    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = WIDTH;
    fmt.fmt.pix.height = HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { perror("VIDIOC_S_FMT"); close(fd); return 1; }

    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = FPS;
    ioctl(fd, VIDIOC_S_PARM, &parm);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) { perror("VIDIOC_REQBUFS"); close(fd); return 1; }

    struct buffer *buffers = calloc(req.count, sizeof(*buffers));
    for (int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) { perror("VIDIOC_QUERYBUF"); close(fd); return 1; }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffers[i].start == MAP_FAILED) { perror("mmap"); close(fd); return 1; }
    }

    for (int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); close(fd); return 1; }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) { perror("VIDIOC_STREAMON"); close(fd); return 1; }

    FILE *out = fopen(outname, "wb+");
    if (!out) { perror("fopen out"); close(fd); return 1; }

    // Header: TVC3 (version 3 for color)
    fwrite("TVC3", 1, 4, out);
    uint32_t u32 = WIDTH; fwrite(&u32, 4, 1, out);
    u32 = HEIGHT; fwrite(&u32, 4, 1, out);
    long frame_count_pos = ftell(out);
    u32 = 0; fwrite(&u32, 4, 1, out); // placeholder

    // Buffers
    unsigned char *prev_gray = malloc(WIDTH * HEIGHT);
    unsigned char *cur_gray = malloc(WIDTH * HEIGHT);
    unsigned char *cur_rgb = malloc(WIDTH * HEIGHT * 3);
    if (!prev_gray || !cur_gray || !cur_rgb) { fprintf(stderr, "OOM\n"); return 1; }

    const int blocks_x = (WIDTH + BLOCK_W - 1) / BLOCK_W;
    const int blocks_y = (HEIGHT + BLOCK_H - 1) / BLOCK_H;
    const int blocks_total = blocks_x * blocks_y;
    unsigned char *block_mask = calloc(blocks_total, 1);
    if (!block_mask) { fprintf(stderr, "OOM mask\n"); return 1; }

    int frames_written = 0;
    int first_frame = 1;
    uint32_t skip_counter = 0;
    printf("Recording COMPRESSED (Color RGB) to %s\n", outname);

    while (1) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
            if (errno == EAGAIN) continue;
            perror("VIDIOC_DQBUF"); break;
        }
        unsigned char *yuyv = buffers[buf.index].start;

        // Convert to GRAY (Y) and RGB
        yuyv_to_gray_and_rgb(yuyv, cur_gray, cur_rgb, WIDTH, HEIGHT);

        if (first_frame) {
            unsigned long keysize = 0;
            unsigned char *keyjpeg = tj_encode_rgb_to_jpeg(cur_rgb, WIDTH, HEIGHT, KEY_QUALITY, &keysize);
            if (!keyjpeg) { fprintf(stderr, "Failed to encode keyframe\n"); break; }
            u32 = (uint32_t)keysize; fwrite(&u32, 4, 1, out);
            fwrite(keyjpeg, 1, keysize, out);
            tjFree(keyjpeg);
            memcpy(prev_gray, cur_gray, WIDTH * HEIGHT);
            frames_written = 1;
            first_frame = 0;
            skip_counter = 0;
            printf("Wrote Keyframe (Color)\n");
        } else {
            memset(block_mask, 0, blocks_total);

            // Motion Detection on Luma
            for (int by = 0; by < blocks_y; ++by) {
                for (int bx = 0; bx < blocks_x; ++bx) {
                    int block_index = by * blocks_x + bx;
                    int x0 = bx * BLOCK_W;
                    int y0 = by * BLOCK_H;
                    int x1 = x0 + BLOCK_W; if (x1 > WIDTH) x1 = WIDTH;
                    int y1 = y0 + BLOCK_H; if (y1 > HEIGHT) y1 = HEIGHT;
                    int changed = 0;

                    for (int y = y0; y < y1 && !changed; ++y) {
                        for (int x = x0; x < x1; ++x) {
                            int p = y * WIDTH + x;
                            int diff = abs((int)cur_gray[p] - (int)prev_gray[p]);
                            if (diff > THRESHOLD) { changed = 1; break; }
                        }
                    }
                    block_mask[block_index] = changed ? 1 : 0;
                }
            }

            int changed_blocks = 0;
            for (int i = 0; i < blocks_total; ++i) if (block_mask[i]) ++changed_blocks;

            if (changed_blocks < 3) {
                skip_counter++;
                if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
                continue;
            }

            int mask_bytes_len = (blocks_total + 7) / 8;
            unsigned char *mask_bytes = malloc(mask_bytes_len);
            memset(mask_bytes, 0, mask_bytes_len);
            for (int i = 0; i < blocks_total; ++i) {
                if (block_mask[i]) {
                    mask_bytes[i / 8] |= (1 << (7 - (i % 8)));
                }
            }

            uLongf comp_bound = compressBound(mask_bytes_len);
            unsigned char *comp_mask = malloc(comp_bound);
            int zres = compress2(comp_mask, &comp_bound, mask_bytes, mask_bytes_len, Z_BEST_COMPRESSION);

            u32 = (uint32_t)skip_counter; fwrite(&u32, 4, 1, out);
            skip_counter = 0;
            u32 = (uint32_t)BLOCK_W; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)BLOCK_H; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)blocks_x; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)blocks_y; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)comp_bound; fwrite(&u32, 4, 1, out);
            fwrite(comp_mask, 1, comp_bound, out);
            free(mask_bytes); free(comp_mask);

            u32 = (uint32_t)changed_blocks; fwrite(&u32, 4, 1, out);

            int max_block_pixels = BLOCK_W * BLOCK_H;
            unsigned char *block_rgb = malloc(max_block_pixels * 3);
            if (!block_rgb) { fprintf(stderr, "OOM block\n"); break; }

            for (int by = 0; by < blocks_y; ++by) {
                for (int bx = 0; bx < blocks_x; ++bx) {
                    int block_index = by * blocks_x + bx;
                    if (!block_mask[block_index]) continue;
                    int x0 = bx * BLOCK_W;
                    int y0 = by * BLOCK_H;
                    int x1 = x0 + BLOCK_W; if (x1 > WIDTH) x1 = WIDTH;
                    int y1 = y0 + BLOCK_H; if (y1 > HEIGHT) y1 = HEIGHT;
                    int bw = x1 - x0;
                    int bh = y1 - y0;

                    // copy RGB block (row by row)
                    for (int yy = 0; yy < bh; ++yy) {
                        int src_y = y0 + yy;
                        unsigned char *src_row = &cur_rgb[(src_y * WIDTH + x0) * 3];
                        unsigned char *dst_row = &block_rgb[yy * bw * 3];
                        memcpy(dst_row, src_row, bw * 3);
                    }

                    unsigned long block_jpeg_size = 0;
                    unsigned char *block_jpeg = tj_encode_rgb_to_jpeg(block_rgb, bw, bh, DIFF_QUALITY, &block_jpeg_size);

                    u32 = (uint32_t)x0; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)y0; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)bw; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)bh; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)block_jpeg_size; fwrite(&u32, 4, 1, out);
                    fwrite(block_jpeg, 1, block_jpeg_size, out);
                    tjFree(block_jpeg);
                }
            }
            free(block_rgb);
            memcpy(prev_gray, cur_gray, WIDTH * HEIGHT);
            frames_written++;
            if ((frames_written % 15) == 0) {
                printf("Stored frames: %d\n", frames_written);
                fflush(stdout);
            }
        }
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
    }

cleanup:
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(fd, VIDIOC_STREAMOFF, &type);
    fseek(out, frame_count_pos, SEEK_SET);
    u32 = (uint32_t)frames_written;
    fwrite(&u32, 4, 1, out);
    fclose(out);
    for (int i = 0; i < req.count; ++i) munmap(buffers[i].start, buffers[i].length);
    free(buffers);
    free(prev_gray); free(cur_gray); free(cur_rgb); free(block_mask);
    close(fd);
    printf("Done.\n");
    return 0;
}
