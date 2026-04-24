// tiny_v4l2_turbo_rec.c
// Capture /dev/video0 640x480@30fps, write out.jos with libjpeg-turbo, zlib mask compression,
// bounding-box per-block JPEG diffs, and temporal subsampling (skip frames with no motion).
// Build: gcc -O2 -o v4l2_turbo_rec tiny_v4l2_turbo_rec.c -lturbojpeg -lz
// Run: sudo ./v4l2_turbo_rec out.jos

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
#define THRESHOLD 12

// Block size (tune)
#define BLOCK_W 16
#define BLOCK_H 16

// JPEG quality settings (lower = more compression)
#define KEY_QUALITY 8
#define DIFF_QUALITY 20

struct buffer { void *start; size_t length; };

// Convert YUYV to RGB (packed)
static void yuyv_to_rgb(unsigned char *yuyv, unsigned char *rgb, int w, int h) {
    int np = w * h;
    unsigned char *p = yuyv;
    unsigned char *out = rgb;
    for (int i = 0; i < np; i += 2) {
        int y0 = p[0];
        int u  = p[1];
        int y1 = p[2];
        int v  = p[3];
        p += 4;
        int c = y0 - 16;
        int d = u - 128;
        int e = v - 128;
        int r = (298 * c + 409 * e + 128) >> 8;
        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        int b = (298 * c + 516 * d + 128) >> 8;
        out[0] = (unsigned char) (r < 0 ? 0 : (r > 255 ? 255 : r));
        out[1] = (unsigned char) (g < 0 ? 0 : (g > 255 ? 255 : g));
        out[2] = (unsigned char) (b < 0 ? 0 : (b > 255 ? 255 : b));
        c = y1 - 16;
        r = (298 * c + 409 * e + 128) >> 8;
        g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        b = (298 * c + 516 * d + 128) >> 8;
        out[3] = (unsigned char) (r < 0 ? 0 : (r > 255 ? 255 : r));
        out[4] = (unsigned char) (g < 0 ? 0 : (g > 255 ? 255 : g));
        out[5] = (unsigned char) (b < 0 ? 0 : (b > 255 ? 255 : b));
        out += 6;
    }
}

// Encode RGB to JPEG using libjpeg-turbo (tjCompress2)
static unsigned char *tj_encode_rgb_to_jpeg(unsigned char *rgb, int width, int height, int quality, unsigned long *jpegSize) {
    tjhandle tj = tjInitCompress();
    if (!tj) return NULL;
    unsigned char *jpegBuf = NULL;
    int pitch = width * 3;
    int subsamp = TJSAMP_420; // 4:2:0
    int flags = TJFLAG_PROGRESSIVE | TJFLAG_ACCURATEDCT;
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

    // Write header placeholder: TVC1 + width + height + frame_count (0 for now)
    fwrite("TVC1", 1, 4, out);
    uint32_t u32 = WIDTH; fwrite(&u32, 4, 1, out);
    u32 = HEIGHT; fwrite(&u32, 4, 1, out);
    long frame_count_pos = ftell(out);
    u32 = 0; fwrite(&u32, 4, 1, out); // placeholder

    // Buffers
    unsigned char *prev_rgb = malloc(WIDTH * HEIGHT * 3);
    unsigned char *cur_rgb = malloc(WIDTH * HEIGHT * 3);
    if (!prev_rgb || !cur_rgb) { fprintf(stderr, "OOM\n"); return 1; }

    // Block grid
    const int blocks_x = (WIDTH + BLOCK_W - 1) / BLOCK_W;
    const int blocks_y = (HEIGHT + BLOCK_H - 1) / BLOCK_H;
    const int blocks_total = blocks_x * blocks_y;
    unsigned char *block_mask = calloc(blocks_total, 1);
    if (!block_mask) { fprintf(stderr, "OOM mask\n"); return 1; }

    int frames_written = 0;
    int first_frame = 1;
    uint32_t skip_counter = 0; // temporal subsampling counter
    printf("Recording to %s (press Ctrl+C to stop)\n", outname);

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

        // Convert to RGB
        yuyv_to_rgb(yuyv, cur_rgb, WIDTH, HEIGHT);

        if (first_frame) {
            // Encode full JPEG keyframe with libjpeg-turbo
            unsigned long keysize = 0;
            unsigned char *keyjpeg = tj_encode_rgb_to_jpeg(cur_rgb, WIDTH, HEIGHT, KEY_QUALITY, &keysize);
            if (!keyjpeg) { fprintf(stderr, "Failed to encode keyframe\n"); break; }
            // write key size + bytes
            u32 = (uint32_t)keysize; fwrite(&u32, 4, 1, out);
            fwrite(keyjpeg, 1, keysize, out);
            tjFree(keyjpeg);
            memcpy(prev_rgb, cur_rgb, WIDTH * HEIGHT * 3);
            frames_written = 1;
            first_frame = 0;
            skip_counter = 0;
            printf("Wrote keyframe\n");
        } else {
            // Zero block mask
            memset(block_mask, 0, blocks_total);

            // Mark blocks that have any changed pixel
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
                            int p = (y * WIDTH + x) * 3;
                            int dr = abs((int)cur_rgb[p+0] - (int)prev_rgb[p+0]);
                            int dg = abs((int)cur_rgb[p+1] - (int)prev_rgb[p+1]);
                            int db = abs((int)cur_rgb[p+2] - (int)prev_rgb[p+2]);
                            if (dr > THRESHOLD || dg > THRESHOLD || db > THRESHOLD) { changed = 1; break; }
                        }
                    }
                    block_mask[block_index] = changed ? 1 : 0;
                }
            }

            // Count changed blocks
            int changed_blocks = 0;
            for (int i = 0; i < blocks_total; ++i) if (block_mask[i]) ++changed_blocks;

            if (changed_blocks == 0) {
                // No motion: temporal subsampling -> skip storing this frame
                skip_counter++;
                // Requeue and continue
                if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
                continue;
            }

            // Pack block mask bits into bytes
            int mask_bytes_len = (blocks_total + 7) / 8;
            unsigned char *mask_bytes = malloc(mask_bytes_len);
            if (!mask_bytes) { fprintf(stderr, "OOM mask_bytes\n"); break; }
            memset(mask_bytes, 0, mask_bytes_len);
            for (int i = 0; i < blocks_total; ++i) {
                if (block_mask[i]) {
                    int byte_index = i / 8;
                    int bit = 7 - (i % 8);
                    mask_bytes[byte_index] |= (1 << bit);
                }
            }

            // Compress mask with zlib (best compression)
            uLongf comp_bound = compressBound(mask_bytes_len);
            unsigned char *comp_mask = malloc(comp_bound);
            if (!comp_mask) { fprintf(stderr, "OOM comp_mask\n"); free(mask_bytes); break; }
            int zres = compress2(comp_mask, &comp_bound, mask_bytes, mask_bytes_len, Z_BEST_COMPRESSION);
            if (zres != Z_OK) {
                fprintf(stderr, "zlib compress failed: %d\n", zres);
                free(mask_bytes); free(comp_mask); break;
            }

            // Write skip_counter first (frames skipped since last stored frame)
            u32 = (uint32_t)skip_counter; fwrite(&u32, 4, 1, out);
            skip_counter = 0;

            // Write block grid info and compressed mask
            u32 = (uint32_t)BLOCK_W; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)BLOCK_H; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)blocks_x; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)blocks_y; fwrite(&u32, 4, 1, out);
            u32 = (uint32_t)comp_bound; fwrite(&u32, 4, 1, out);
            fwrite(comp_mask, 1, comp_bound, out);
            free(mask_bytes); free(comp_mask);

            // Write changed block count
            u32 = (uint32_t)changed_blocks; fwrite(&u32, 4, 1, out);

            // For each changed block, extract block RGB, encode JPEG, write metadata + bytes
            int max_block_pixels = BLOCK_W * BLOCK_H;
            unsigned char *block_rgb = malloc(max_block_pixels * 3);
            if (!block_rgb) { fprintf(stderr, "OOM block_rgb\n"); break; }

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
                    // copy pixels into block_rgb (top-to-bottom)
                    for (int yy = 0; yy < bh; ++yy) {
                        int src_y = y0 + yy;
                        unsigned char *src = &cur_rgb[(src_y * WIDTH + x0) * 3];
                        unsigned char *dst = &block_rgb[yy * bw * 3];
                        memcpy(dst, src, bw * 3);
                    }
                    // encode block as JPEG using turbojpeg
                    unsigned long block_jpeg_size = 0;
                    unsigned char *block_jpeg = tj_encode_rgb_to_jpeg(block_rgb, bw, bh, DIFF_QUALITY, &block_jpeg_size);
                    if (!block_jpeg) {
                        fprintf(stderr, "Failed to encode block jpeg\n");
                        free(block_rgb);
                        goto cleanup;
                    }
                    // write block metadata and bytes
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

            // advance prev
            memcpy(prev_rgb, cur_rgb, WIDTH * HEIGHT * 3);
            frames_written++;
            if ((frames_written % 30) == 0) {
                printf("Stored frames: %d\n", frames_written);
                fflush(stdout);
            }
        }

        // Requeue buffer
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
    }

cleanup:
    // Stop streaming
    type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(fd, VIDIOC_STREAMOFF, &type);

    // Update frame_count in header
    fseek(out, frame_count_pos, SEEK_SET);
    u32 = (uint32_t)frames_written;
    fwrite(&u32, 4, 1, out);

    // Cleanup
    fclose(out);
    for (int i = 0; i < req.count; ++i) {
        munmap(buffers[i].start, buffers[i].length);
    }
    free(buffers);
    free(prev_rgb); free(cur_rgb); free(block_mask);
    close(fd);
    printf("Stopped. Total stored frames: %d\n", frames_written);
    return 0;
}
