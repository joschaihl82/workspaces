/*
  example_capture_main.c

  Example main() that:
  - Opens X11 display
  - Finds cursor position
  - Captures a region around the cursor using XGetImage
  - Converts XImage to packed RGB (R,G,B) with given stride
  - Uses the mp4enc API (create_encoder, encode_rgb, finalize_encoder) to encode to H.264 in MP4
  - Writes MP4 bytes to a file via write_fn

  Build (example):
    gcc example_capture_main.c mp4enc.c -o capture -lX11 -lm -lpthread -l<your_mp4_h264_libs>

  Notes:
  - Adjust capture region size, fps, and encoder options as needed.
  - This example uses blocking XGetImage; for production use XShm or other accelerated capture.
*/

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

/* Include the header for the mp4enc API (from the amalgamated file).
   If you placed the API in mp4enc.c without a header, declare the functions here. */
typedef int (*write_fn_t)(const void* buffer, uint32_t size, uint32_t offset);
typedef struct {
  uint32_t width;
  uint32_t height;
  float fps;
  int fragmentation;
  int sequential;
  int hevc;
  uint32_t speed;
  uint32_t kbps;
  uint32_t quantizationParameter;
  uint32_t qpMin;
  uint32_t qpMax;
  uint32_t groupOfPictures;
  uint32_t desiredNaluBytes;
  int vbvSize;
  int temporalDenoise;
  int rgbFlipY;
} Options;
typedef uint32_t encoder_handle_t;
typedef uint32_t muxer_handle_t;

/* mp4enc API (from mp4enc.c) */
extern muxer_handle_t create_muxer(const Options* options, write_fn_t write_fn);
extern encoder_handle_t create_encoder(const Options* options, write_fn_t write_fn);
extern void encode_rgb(encoder_handle_t encoder_handle, uintptr_t rgb_buffer_ptr, size_t stride, uintptr_t yuv_buffer_ptr);
extern void finalize_encoder(encoder_handle_t encoder_handle);
extern void finalize_muxer(muxer_handle_t muxer_handle);
extern void mux_nal(muxer_handle_t muxer_handle, uintptr_t nalu_ptr, int nalu_size);

/* Simple file writer state */
typedef struct {
  FILE *f;
  uint32_t offset;
} FileWriterState;

/* write_fn that writes to a FILE* (returns 0 on success) */
static int file_write_fn(const void* buffer, uint32_t size, uint32_t offset) {
  FileWriterState *s = (FileWriterState*)fopen("__mp4_writer_state_placeholder__", "r"); /* not used; we pass via closure below */
  (void)s;
  /* This function will be wrapped below to capture FILE* via a static pointer. */
  return -1;
}

/* We'll implement a small wrapper mechanism so the mp4enc API can call a C function
   that writes to our FILE*. The mp4enc implementation expects a function pointer
   with signature int(const void*, uint32_t, uint32_t). We'll use a static global. */
static FILE *g_out_file = NULL;
static int write_fn_wrapper(const void* buffer, uint32_t size, uint32_t offset) {
  (void)offset;
  if (!g_out_file) return -1;
  size_t written = fwrite(buffer, 1, size, g_out_file);
  return (written == size) ? 0 : -1;
}

/* Helper: sleep for given milliseconds */
static void msleep(long ms) {
  struct timespec req = { ms / 1000, (ms % 1000) * 1000000L };
  nanosleep(&req, NULL);
}

int main(int argc, char **argv) {
  Display *dpy = XOpenDisplay(NULL);
  if (!dpy) {
    fprintf(stderr, "Failed to open X display\n");
    return 1;
  }

  Window root = DefaultRootWindow(dpy);

  /* Capture parameters */
  const int capture_w = 640;   /* width of captured region */
  const int capture_h = 480;   /* height of captured region */
  const float fps = 15.0f;
  const size_t rgb_stride = 3; /* bytes per pixel in packed RGB */

  /* Open output file */
  const char *out_filename = "capture.mp4";
  g_out_file = fopen(out_filename, "wb");
  if (!g_out_file) {
    fprintf(stderr, "Failed to open output file %s\n", out_filename);
    XCloseDisplay(dpy);
    return 1;
  }

  /* Prepare encoder options */
  Options opts;
  memset(&opts, 0, sizeof(opts));
  opts.width = capture_w;
  opts.height = capture_h;
  opts.fps = fps;
  opts.fragmentation = 0;
  opts.sequential = 0;
  opts.hevc = 0;
  opts.speed = 10;
  opts.kbps = 2000; /* target bitrate */
  opts.quantizationParameter = 23;
  opts.qpMin = 10;
  opts.qpMax = 51;
  opts.groupOfPictures = (uint32_t)(fps * 2); /* GOP length */
  opts.desiredNaluBytes = 0;
  opts.vbvSize = -1;
  opts.temporalDenoise = 0;
  opts.rgbFlipY = 0;

  /* Create encoder (which internally creates muxer) */
  encoder_handle_t enc = create_encoder(&opts, &write_fn_wrapper);
  if (!enc) {
    fprintf(stderr, "Failed to create encoder\n");
    fclose(g_out_file);
    XCloseDisplay(dpy);
    return 1;
  }

  /* Allocate buffers:
     - rgb_buf: packed RGB (R,G,B) per pixel, stride = 3
     - yuv_buf: temporary YUV buffer expected by encode_rgb (the mp4enc encode_rgb expects a yuv buffer pointer)
       The original code expects a YUV buffer large enough for YUV420: width*height*3/2 bytes.
  */
  const size_t rgb_buf_size = capture_w * capture_h * rgb_stride;
  const size_t yuv_buf_size = capture_w * capture_h * 3 / 2;
  uint8_t *rgb_buf = (uint8_t*)malloc(rgb_buf_size);
  uint8_t *yuv_buf = (uint8_t*)malloc(yuv_buf_size);
  if (!rgb_buf || !yuv_buf) {
    fprintf(stderr, "Failed to allocate buffers\n");
    finalize_encoder(enc);
    fclose(g_out_file);
    XCloseDisplay(dpy);
    return 1;
  }

  /* Main capture loop: capture N frames or until interrupted */
  const int max_frames = 300; /* e.g., 20 seconds at 15 fps */
  const int frame_delay_ms = (int)(1000.0f / fps);
  int frame = 0;

  while (frame < max_frames) {
    /* Get cursor position */
    Window ret_root, ret_child;
    int root_x, root_y, win_x, win_y;
    unsigned int mask;
    if (!XQueryPointer(dpy, root, &ret_root, &ret_child, &root_x, &root_y, &win_x, &win_y, &mask)) {
      fprintf(stderr, "XQueryPointer failed\n");
      break;
    }

    /* Compute capture rectangle centered on cursor (clamped to screen) */
    int screen_w = DisplayWidth(dpy, DefaultScreen(dpy));
    int screen_h = DisplayHeight(dpy, DefaultScreen(dpy));
    int x0 = root_x - (capture_w / 2);
    int y0 = root_y - (capture_h / 2);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + capture_w > screen_w) x0 = screen_w - capture_w;
    if (y0 + capture_h > screen_h) y0 = screen_h - capture_h;

    /* Grab image */
    XImage *img = XGetImage(dpy, root, x0, y0, (unsigned int)capture_w, (unsigned int)capture_h, AllPlanes, ZPixmap);
    if (!img) {
      fprintf(stderr, "XGetImage failed\n");
      break;
    }

    /* Convert XImage to packed RGB (R,G,B). XImage pixel format varies by server.
       We'll handle common 24/32-bit TrueColor formats. */
    int bpp = img->bits_per_pixel;
    if (bpp != 24 && bpp != 32) {
      fprintf(stderr, "Unsupported bits_per_pixel: %d\n", bpp);
      XDestroyImage(img);
      break;
    }

    /* Extract RGB per pixel */
    for (int yy = 0; yy < capture_h; ++yy) {
      for (int xx = 0; xx < capture_w; ++xx) {
        unsigned long pixel = XGetPixel(img, xx, yy);
        uint8_t r, g, b;
        /* Determine masks and shifts from XImage */
        unsigned long red_mask = img->red_mask;
        unsigned long green_mask = img->green_mask;
        unsigned long blue_mask = img->blue_mask;

        /* Extract components by shifting */
        unsigned int rshift = 0, gshift = 0, bshift = 0;
        unsigned long tmp;
        tmp = red_mask; while ((tmp & 1) == 0) { tmp >>= 1; rshift++; }
        tmp = green_mask; while ((tmp & 1) == 0) { tmp >>= 1; gshift++; }
        tmp = blue_mask; while ((tmp & 1) == 0) { tmp >>= 1; bshift++; }

        r = (uint8_t)((pixel & red_mask) >> rshift);
        g = (uint8_t)((pixel & green_mask) >> gshift);
        b = (uint8_t)((pixel & blue_mask) >> bshift);

        /* If masks are 8-bit aligned, values are 0..255; otherwise scale up/down */
        /* Place into rgb_buf */
        size_t idx = (size_t)(yy * capture_w + xx) * rgb_stride;
        rgb_buf[idx + 0] = r;
        rgb_buf[idx + 1] = g;
        rgb_buf[idx + 2] = b;
      }
    }

    XDestroyImage(img);

    /* Call encode_rgb: pass rgb buffer pointer, stride (bytes per pixel), and yuv buffer pointer */
    encode_rgb(enc, (uintptr_t)rgb_buf, (size_t)rgb_stride, (uintptr_t)yuv_buf);

    /* Wait until next frame */
    msleep(frame_delay_ms);
    frame++;
  }

  /* Finalize encoder (this will finalize muxer and flush MP4) */
  finalize_encoder(enc);

  /* Close file and cleanup */
  fclose(g_out_file);
  free(rgb_buf);
  free(yuv_buf);
  XCloseDisplay(dpy);

  printf("Capture finished, output: %s\n", out_filename);
  return 0;
}
