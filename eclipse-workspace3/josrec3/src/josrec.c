// tiny_v4l2_turbo_rec_optimized.c
// OPTIMIZED for HIGH COMPRESSION
// - Grayscale only (TJPF_GRAY)
// - Larger blocks (32x32) to reduce JPEG header overhead
// - High motion threshold to ignore noise
// Build: gcc -O3 -o v4l2_turbo_opt tiny_v4l2_turbo_rec_optimized.c -lturbojpeg -lz
// Run: sudo ./v4l2_turbo_opt out.jos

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
#define FPS 30            // Reduced FPS to 15 to save space
#define THRESHOLD 35      // High threshold to ignore sensor noise

// Block size (Increased to 32 to reduce JPEG header overhead)
#define BLOCK_W 32
#define BLOCK_H 32

// JPEG quality settings (Aggressive compression)
#define KEY_QUALITY 10
#define DIFF_QUALITY 5

struct buffer { void *start; size_t length; };

// Extract Y (Grayscale) from YUYV
// YUYV format is: Y0 U0 Y1 V0
// We only want Y0 and Y1.
static void yuyv_to_gray(unsigned char *yuyv, unsigned char *gray, int w, int h) {
    int pixels = w * h;
    // YUYV is 2 bytes per pixel, Gray is 1 byte per pixel
    // Loop processes 2 pixels (4 bytes input) at a time
    unsigned char *src = yuyv;
    unsigned char *dst = gray;
    for (int i = 0; i < pixels; i += 2) {
        dst[0] = src[0]; // Y0
        dst[1] = src[2]; // Y1
        src += 4;
        dst += 2;
    }
}

// Encode Grayscale to JPEG using libjpeg-turbo
static unsigned char *tj_encode_gray_to_jpeg(unsigned char *gray, int width, int height, int quality, unsigned long *jpegSize) {
    tjhandle tj = tjInitCompress();
    if (!tj) return NULL;
    unsigned char *jpegBuf = NULL;
    int pitch = width * 1; // 1 byte per pixel
    int subsamp = TJSAMP_GRAY;
    int flags = TJFLAG_FASTDCT; // Fast DCT for speed/size trade

    if (tjCompress2(tj, gray, width, pitch, height, TJPF_GRAY,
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

    // Set format
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = WIDTH;
    fmt.fmt.pix.height = HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) { perror("VIDIOC_S_FMT"); close(fd); return 1; }

    // Set framerate
    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = FPS;
    ioctl(fd, VIDIOC_S_PARM, &parm);

    // Request buffers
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

    // Queue buffers
    for (int i = 0; i < req.count; ++i) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); close(fd); return 1; }
    }

    // Start streaming
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) { perror("VIDIOC_STREAMON"); close(fd); return 1; }

    FILE *out = fopen(outname, "wb+");
    if (!out) { perror("fopen out"); close(fd); return 1; }

    // Write header placeholder: TVC2 (version 2 for gray)
    fwrite("TVC2", 1, 4, out);
    uint32_t u32 = WIDTH; fwrite(&u32, 4, 1, out);
    u32 = HEIGHT; fwrite(&u32, 4, 1, out);
    long frame_count_pos = ftell(out);
    u32 = 0; fwrite(&u32, 4, 1, out); // placeholder

    // Buffers (1 byte per pixel for Grayscale)
    unsigned char *prev_gray = malloc(WIDTH * HEIGHT);
    unsigned char *cur_gray = malloc(WIDTH * HEIGHT);
    if (!prev_gray || !cur_gray) { fprintf(stderr, "OOM\n"); return 1; }

    // Block grid
    const int blocks_x = (WIDTH + BLOCK_W - 1) / BLOCK_W;
    const int blocks_y = (HEIGHT + BLOCK_H - 1) / BLOCK_H;
    const int blocks_total = blocks_x * blocks_y;
    unsigned char *block_mask = calloc(blocks_total, 1);
    if (!block_mask) { fprintf(stderr, "OOM mask\n"); return 1; }

    int frames_written = 0;
    int first_frame = 1;
    uint32_t skip_counter = 0;
    printf("Recording COMPRESSED (Grayscale) to %s\n", outname);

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

        // Convert to GRAYSCALE
        yuyv_to_gray(yuyv, cur_gray, WIDTH, HEIGHT);

        if (first_frame) {
            unsigned long keysize = 0;
            // Encode GRAYSCALE keyframe
            unsigned char *keyjpeg = tj_encode_gray_to_jpeg(cur_gray, WIDTH, HEIGHT, KEY_QUALITY, &keysize);
            if (!keyjpeg) { fprintf(stderr, "Failed to encode keyframe\n"); break; }
            u32 = (uint32_t)keysize; fwrite(&u32, 4, 1, out);
            fwrite(keyjpeg, 1, keysize, out);
            tjFree(keyjpeg);
            memcpy(prev_gray, cur_gray, WIDTH * HEIGHT);
            frames_written = 1;
            first_frame = 0;
            skip_counter = 0;
            printf("Wrote Keyframe (Gray)\n");
        } else {
            memset(block_mask, 0, blocks_total);

            // Motion Detection on Grayscale
            for (int by = 0; by < blocks_y; ++by) {
                for (int bx = 0; bx < blocks_x; ++bx) {
                    int block_index = by * blocks_x + bx;
                    int x0 = bx * BLOCK_W;
                    int y0 = by * BLOCK_H;
                    int x1 = x0 + BLOCK_W; if (x1 > WIDTH) x1 = WIDTH;
                    int y1 = y0 + BLOCK_H; if (y1 > HEIGHT) y1 = HEIGHT;
                    int changed = 0;

                    // Stride is WIDTH (1 byte per pixel)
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

            // IGNORE FRAME if minimal motion (wind/noise)
            if (changed_blocks < 3) {
                skip_counter++;
                if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
                continue;
            }

            // Pack mask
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

            // Header for diff frame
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

            // Extract blocks
            int max_block_pixels = BLOCK_W * BLOCK_H;
            unsigned char *block_gray = malloc(max_block_pixels); // 1 byte/px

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

                    for (int yy = 0; yy < bh; ++yy) {
                        int src_y = y0 + yy;
                        // Copy Grayscale row
                        memcpy(&block_gray[yy * bw], &cur_gray[src_y * WIDTH + x0], bw);
                    }

                    unsigned long block_jpeg_size = 0;
                    // Encode Block as Grayscale JPEG
                    unsigned char *block_jpeg = tj_encode_gray_to_jpeg(block_gray, bw, bh, DIFF_QUALITY, &block_jpeg_size);

                    u32 = (uint32_t)x0; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)y0; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)bw; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)bh; fwrite(&u32, 4, 1, out);
                    u32 = (uint32_t)block_jpeg_size; fwrite(&u32, 4, 1, out);
                    fwrite(block_jpeg, 1, block_jpeg_size, out);
                    tjFree(block_jpeg);
                }
            }
            free(block_gray);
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
    free(prev_gray); free(cur_gray); free(block_mask);
    close(fd);
    printf("Done.\n");
    return 0;
}
