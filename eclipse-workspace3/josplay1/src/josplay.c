// tvc2_play.c
// Player for .jos files produced by tiny_v4l2_turbo_rec_optimized.c
// Pure C version (no C++ features)
//
// Build:
//   gcc -O2 -o tvc2_play tvc2_play.c -lSDL2 -lturbojpeg -lz
//
// Usage:
//   ./tvc2_play movie.jos

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>
#include <turbojpeg.h>
#include <SDL2/SDL.h>

#define DEFAULT_FPS 15

static int read_u32(FILE *f, uint32_t *out) {
    return fread(out, 4, 1, f) == 1;
}

static unsigned char *decode_gray_jpeg(unsigned char *jpegBuf,
                                       unsigned long jpegSize,
                                       int *w, int *h)
{
    tjhandle tj = tjInitDecompress();
    if (!tj) return NULL;

    int width, height, subsamp, colorspace;
    if (tjDecompressHeader3(tj, jpegBuf, jpegSize,
                            &width, &height, &subsamp, &colorspace) != 0) {
        tjDestroy(tj);
        return NULL;
    }

    unsigned char *gray = (unsigned char*)malloc(width * height);
    if (!gray) {
        tjDestroy(tj);
        return NULL;
    }

    if (tjDecompress2(tj, jpegBuf, jpegSize,
                      gray, width, width, height,
                      TJPF_GRAY, TJFLAG_FASTDCT) != 0) {
        free(gray);
        tjDestroy(tj);
        return NULL;
    }

    tjDestroy(tj);
    *w = width;
    *h = height;
    return gray;
}

static void upload_gray_to_texture(SDL_Texture *tex,
                                   unsigned char *gray,
                                   uint32_t width,
                                   uint32_t height)
{
    void *pixels;
    int pitch;

    if (SDL_LockTexture(tex, NULL, &pixels, &pitch) != 0) {
        fprintf(stderr, "SDL_LockTexture: %s\n", SDL_GetError());
        return;
    }

    unsigned char *dst = (unsigned char*)pixels;
    uint32_t y, x;

    for (y = 0; y < height; ++y) {
        unsigned char *row_dst = dst + y * pitch;
        unsigned char *row_src = gray + y * width;

        for (x = 0; x < width; ++x) {
            unsigned char g = row_src[x];
            row_dst[3*x + 0] = g;
            row_dst[3*x + 1] = g;
            row_dst[3*x + 2] = g;
        }
    }

    SDL_UnlockTexture(tex);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s movie.jos\n", argv[0]);
        return 1;
    }

    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        perror("fopen");
        return 1;
    }

    // --- Read header ---
    char magic[4];
    if (fread(magic, 1, 4, f) != 4) {
        fprintf(stderr, "Bad file\n");
        fclose(f);
        return 1;
    }

    if (memcmp(magic, "TVC2", 4) != 0) {
        fprintf(stderr, "Not a TVC2 file\n");
        fclose(f);
        return 1;
    }

    uint32_t width, height, frame_count;
    if (!read_u32(f, &width) ||
        !read_u32(f, &height) ||
        !read_u32(f, &frame_count)) {
        fprintf(stderr, "Header read error\n");
        fclose(f);
        return 1;
    }

    printf("Movie: %ux%u, stored frames: %u\n",
           width, height, frame_count);

    // --- Read keyframe ---
    uint32_t keysize;
    if (!read_u32(f, &keysize)) {
        fprintf(stderr, "Keyframe size missing\n");
        fclose(f);
        return 1;
    }

    unsigned char *keyjpeg = (unsigned char*)malloc(keysize);
    if (!keyjpeg) {
        fprintf(stderr, "OOM keyjpeg\n");
        fclose(f);
        return 1;
    }

    if (fread(keyjpeg, 1, keysize, f) != keysize) {
        fprintf(stderr, "Keyframe read error\n");
        free(keyjpeg);
        fclose(f);
        return 1;
    }

    int k_w, k_h;
    unsigned char *frame_gray = decode_gray_jpeg(keyjpeg, keysize, &k_w, &k_h);
    free(keyjpeg);

    if (!frame_gray) {
        fprintf(stderr, "Keyframe decode failed\n");
        fclose(f);
        return 1;
    }

    if ((uint32_t)k_w != width || (uint32_t)k_h != height) {
        fprintf(stderr, "Keyframe size mismatch\n");
        free(frame_gray);
        fclose(f);
        return 1;
    }

    // --- SDL init ---
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        free(frame_gray);
        fclose(f);
        return 1;
    }

    SDL_Window *win = SDL_CreateWindow(
        "TVC2 Player",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_SHOWN
    );

    if (!win) {
        fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_Quit();
        free(frame_gray);
        fclose(f);
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    if (!ren) {
        fprintf(stderr, "SDL_CreateRenderer: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        free(frame_gray);
        fclose(f);
        return 1;
    }

    SDL_Texture *tex = SDL_CreateTexture(
        ren,
        SDL_PIXELFORMAT_RGB24,
        SDL_TEXTUREACCESS_STREAMING,
        width, height
    );

    if (!tex) {
        fprintf(stderr, "SDL_CreateTexture: %s\n", SDL_GetError());
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        free(frame_gray);
        fclose(f);
        return 1;
    }

    // --- Show keyframe ---
    upload_gray_to_texture(tex, frame_gray, width, height);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);

    uint32_t stored_seen = 1;
    uint32_t fps = DEFAULT_FPS;
    uint32_t frame_ms = 1000 / fps;
    uint32_t last_tick = SDL_GetTicks();

    int running = 1;

    // --- Playback loop ---
    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE)
                running = 0;
        }

        uint32_t skip_counter;
        if (!read_u32(f, &skip_counter))
            break; // EOF

        uint32_t block_w, block_h, blocks_x, blocks_y, comp_len;
        if (!read_u32(f, &block_w) ||
            !read_u32(f, &block_h) ||
            !read_u32(f, &blocks_x) ||
            !read_u32(f, &blocks_y) ||
            !read_u32(f, &comp_len)) {
            break;
        }

        unsigned char *comp_mask = (unsigned char*)malloc(comp_len);
        if (!comp_mask) break;
        if (fread(comp_mask, 1, comp_len, f) != comp_len) {
            free(comp_mask);
            break;
        }
        free(comp_mask);

        uint32_t changed_blocks;
        if (!read_u32(f, &changed_blocks))
            break;

        // --- Show skipped frames ---
        uint32_t s;
        for (s = 0; s < skip_counter && running; ++s) {
            uint32_t now = SDL_GetTicks();
            uint32_t elapsed = now - last_tick;
            if (elapsed < frame_ms) SDL_Delay(frame_ms - elapsed);
            last_tick = SDL_GetTicks();

            upload_gray_to_texture(tex, frame_gray, width, height);
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, NULL, NULL);
            SDL_RenderPresent(ren);

            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT ||
                    (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_ESCAPE))
                    running = 0;
            }
        }

        if (!running) break;

        // --- Apply changed blocks ---
        uint32_t i;
        for (i = 0; i < changed_blocks; ++i) {
            uint32_t x0, y0, bw, bh, jpeg_size;

            if (!read_u32(f, &x0) ||
                !read_u32(f, &y0) ||
                !read_u32(f, &bw) ||
                !read_u32(f, &bh) ||
                !read_u32(f, &jpeg_size)) {
                running = 0;
                break;
            }

            unsigned char *bjpeg = (unsigned char*)malloc(jpeg_size);
            if (!bjpeg) { running = 0; break; }

            if (fread(bjpeg, 1, jpeg_size, f) != jpeg_size) {
                free(bjpeg);
                running = 0;
                break;
            }

            int bw_dec, bh_dec;
            unsigned char *bgray = decode_gray_jpeg(bjpeg, jpeg_size,
                                                    &bw_dec, &bh_dec);
            free(bjpeg);

            if (!bgray) { running = 0; break; }
            if ((uint32_t)bw_dec != bw || (uint32_t)bh_dec != bh) {
                free(bgray);
                running = 0;
                break;
            }

            uint32_t yy, xx;
            for (yy = 0; yy < bh; ++yy) {
                uint32_t dst_y = y0 + yy;
                if (dst_y >= height) break;

                unsigned char *dst_row = frame_gray + dst_y * width;
                unsigned char *src_row = bgray + yy * bw;

                for (xx = 0; xx < bw; ++xx) {
                    uint32_t dst_x = x0 + xx;
                    if (dst_x >= width) break;
                    dst_row[dst_x] = src_row[xx];
                }
            }

            free(bgray);
        }

        if (!running) break;

        // --- Present updated frame ---
        {
            uint32_t now = SDL_GetTicks();
            uint32_t elapsed = now - last_tick;
            if (elapsed < frame_ms) SDL_Delay(frame_ms - elapsed);
            last_tick = SDL_GetTicks();
        }

        upload_gray_to_texture(tex, frame_gray, width, height);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);

        stored_seen++;
    }

    printf("Playback finished. Stored frames seen: %u\n", stored_seen);

    free(frame_gray);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    fclose(f);

    return 0;
}
