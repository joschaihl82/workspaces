// tiny_v4l2_jos_encoder_compressed.c
// Capture /dev/video0 640x480@30fps, write out.jos with aggressive JPEG compression.
// Build: gcc -O2 -o v4l2_recorder_compressed tiny_v4l2_jos_encoder_compressed.c -ljpeg
// Run: sudo ./v4l2_recorder_compressed out.jos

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
#include <jpeglib.h>
#include <setjmp.h>

#define DEVICE "/dev/video0"
#define WIDTH 640
#define HEIGHT 480
#define FPS 30
#define THRESHOLD 12

// Aggressive compression settings
#define KEY_QUALITY 8          // very low quality for keyframe (smaller = more compression)
#define MIN_DIFF_QUALITY 6     // minimum quality for diffs when few changes
#define MAX_DIFF_QUALITY 40    // upper bound when many changes

struct buffer { void *start; size_t length; };

struct my_error_mgr { struct jpeg_error_mgr pub; jmp_buf setjmp_buffer; };
typedef struct my_error_mgr * my_error_ptr;
METHODDEF(void) my_error_exit(j_common_ptr cinfo) {
    my_error_ptr myerr = (my_error_ptr) cinfo->err;
    (*cinfo->err->output_message)(cinfo);
    longjmp(myerr->setjmp_buffer, 1);
}

// Convert YUYV to RGB
static int yuyv_to_rgb(unsigned char *yuyv, unsigned char *rgb, int w, int h) {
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
    return 0;
}

// Encode RGB to JPEG in memory with aggressive compression options
static unsigned char *encode_jpeg_mem_aggressive(unsigned char *rgb, int width, int height, int quality, unsigned long *outsize) {
    struct jpeg_compress_struct cinfo;
    struct my_error_mgr jerr;
    unsigned char *outbuf = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_error_exit;
    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_compress(&cinfo);
        if (outbuf) free(outbuf);
        return NULL;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &outbuf, outsize);

    cinfo.image_width = width;
    cinfo.image_height = height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);

    // Enable optimized Huffman coding
    cinfo.optimize_coding = TRUE;

    // Request progressive JPEG (smaller for many encoders)
    jpeg_simple_progression(&cinfo);

    // Force chroma subsampling to 4:2:0 for stronger compression
    // comp_info indices: 0 = Y, 1 = Cb, 2 = Cr
    cinfo.comp_info[0].h_samp_factor = 2;
    cinfo.comp_info[0].v_samp_factor = 2;
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;

    // Set quality (allow non-baseline if needed)
    jpeg_set_quality(&cinfo, quality, FALSE);

    // Optionally enable smoothing to reduce high-frequency detail (helps compression)
    cinfo.smoothing_factor = 1;

    jpeg_start_compress(&cinfo, TRUE);
    int row_stride = width * 3;
    JSAMPROW row_pointer[1];
    while (cinfo.next_scanline < cinfo.image_height) {
        row_pointer[0] = &rgb[cinfo.next_scanline * row_stride];
        jpeg_write_scanlines(&cinfo, row_pointer, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    return outbuf;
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
    uint32_t frame_count_pos = ftell(out);
    u32 = 0; fwrite(&u32, 4, 1, out); // placeholder for frame_count

    unsigned char *prev_rgb = malloc(WIDTH * HEIGHT * 3);
    unsigned char *cur_rgb = malloc(WIDTH * HEIGHT * 3);
    unsigned char *diff_rgb = malloc(WIDTH * HEIGHT * 3);
    unsigned char *mask_bits = malloc(WIDTH * HEIGHT);
    if (!prev_rgb || !cur_rgb || !diff_rgb || !mask_bits) { fprintf(stderr, "OOM\n"); return 1; }

    int frames_written = 0;
    int first_frame = 1;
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
            // Encode full JPEG keyframe with aggressive compression
            unsigned long keysize = 0;
            unsigned char *keyjpeg = encode_jpeg_mem_aggressive(cur_rgb, WIDTH, HEIGHT, KEY_QUALITY, &keysize);
            if (!keyjpeg) { fprintf(stderr, "Failed to encode keyframe\n"); break; }
            // write key size + bytes
            u32 = (uint32_t)keysize; fwrite(&u32, 4, 1, out);
            fwrite(keyjpeg, 1, keysize, out);
            free(keyjpeg);
            memcpy(prev_rgb, cur_rgb, WIDTH * HEIGHT * 3);
            frames_written = 1;
            first_frame = 0;
            printf("Wrote compressed keyframe\n");
        } else {
            // Build mask and diff
            int changed_pixels = 0;
            int np = WIDTH * HEIGHT;
            for (int p = 0; p < np; ++p) {
                int idx = p * 3;
                int dr = abs((int)cur_rgb[idx+0] - (int)prev_rgb[idx+0]);
                int dg = abs((int)cur_rgb[idx+1] - (int)prev_rgb[idx+1]);
                int db = abs((int)cur_rgb[idx+2] - (int)prev_rgb[idx+2]);
                int changed = (dr > THRESHOLD) || (dg > THRESHOLD) || (db > THRESHOLD);
                mask_bits[p] = changed ? 1 : 0;
                if (changed) {
                    diff_rgb[idx+0] = cur_rgb[idx+0];
                    diff_rgb[idx+1] = cur_rgb[idx+1];
                    diff_rgb[idx+2] = cur_rgb[idx+2];
                    changed_pixels++;
                } else {
                    diff_rgb[idx+0] = 0;
                    diff_rgb[idx+1] = 0;
                    diff_rgb[idx+2] = 0;
                }
            }

            // Pack mask bits row-wise
            int bytes_per_row = (WIDTH + 7) / 8;
            int mask_bytes_len = bytes_per_row * HEIGHT;
            unsigned char *mask_bytes = malloc(mask_bytes_len);
            if (!mask_bytes) { fprintf(stderr, "OOM mask\n"); break; }
            memset(mask_bytes, 0, mask_bytes_len);
            for (int y = 0; y < HEIGHT; ++y) {
                for (int x = 0; x < WIDTH; ++x) {
                    int p = y * WIDTH + x;
                    if (mask_bits[p]) {
                        int byte_index = y * bytes_per_row + (x / 8);
                        int bit = 7 - (x % 8);
                        mask_bytes[byte_index] |= (1 << bit);
                    }
                }
            }

            // Choose diff quality adaptively but keep it low
            int np_changed = changed_pixels;
            int quality;
            if (np_changed == 0) quality = 1;
            else {
                // scale quality between MIN_DIFF_QUALITY and MAX_DIFF_QUALITY
                int frac = (np_changed * 100) / (WIDTH * HEIGHT);
                if (frac < 5) quality = MIN_DIFF_QUALITY;
                else if (frac > 50) quality = MAX_DIFF_QUALITY;
                else quality = MIN_DIFF_QUALITY + (frac * (MAX_DIFF_QUALITY - MIN_DIFF_QUALITY) / 50);
            }

            // Encode diff image as JPEG with aggressive settings
            unsigned long diff_jpeg_size = 0;
            unsigned char *diff_jpeg = encode_jpeg_mem_aggressive(diff_rgb, WIDTH, HEIGHT, quality, &diff_jpeg_size);
            if (!diff_jpeg) { fprintf(stderr, "Failed to encode diff\n"); free(mask_bytes); break; }

            // Write mask and diff chunk
            u32 = (uint32_t)mask_bytes_len; fwrite(&u32, 4, 1, out);
            fwrite(mask_bytes, 1, mask_bytes_len, out);
            u32 = (uint32_t)diff_jpeg_size; fwrite(&u32, 4, 1, out);
            fwrite(diff_jpeg, 1, diff_jpeg_size, out);

            free(mask_bytes);
            free(diff_jpeg);

            // advance prev
            memcpy(prev_rgb, cur_rgb, WIDTH * HEIGHT * 3);
            frames_written++;
            if ((frames_written % 30) == 0) {
                printf("Frames written: %d\n", frames_written);
                fflush(stdout);
            }
        }

        // Requeue buffer
        if (ioctl(fd, VIDIOC_QBUF, &buf) < 0) { perror("VIDIOC_QBUF"); break; }
    }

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
    free(prev_rgb); free(cur_rgb); free(diff_rgb); free(mask_bits);
    close(fd);
    printf("Stopped. Total frames: %d\n", frames_written);
    return 0;
}
