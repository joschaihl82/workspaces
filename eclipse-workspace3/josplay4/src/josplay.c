// tvc3_player.c
// SDL2 player for TVC3 color files (keyframe + diff blocks)
// Build: gcc -O3 -o tvc3_player tvc3_player.c -lSDL2 -lturbojpeg -lz

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>
#include <turbojpeg.h>
#include <SDL2/SDL.h>

#define FPS 30

static void fatal(const char *msg) {
    fprintf(stderr, "%s\n", msg);
    exit(1);
}

static uint32_t read_u32(FILE *f) {
    uint32_t v;
    if (fread(&v, 4, 1, f) != 1) fatal("Unexpected EOF reading u32");
    return v;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s file.jos\n", argv[0]);
        return 1;
    }
    const char *fname = argv[1];
    FILE *f = fopen(fname, "rb");
    if (!f) { perror("fopen"); return 1; }

    // Read header
    char magic[5] = {0};
    if (fread(magic, 1, 4, f) != 4) fatal("Failed to read header");
    if (strncmp(magic, "TVC3", 4) != 0) fatal("Not a TVC3 file");

    uint32_t width = read_u32(f);
    uint32_t height = read_u32(f);
    uint32_t frame_count = read_u32(f);

    printf("File: %s  %ux%u  frames (placeholder): %u\n", fname, width, height, frame_count);

    // Allocate frame buffer (RGB24)
    size_t frame_size = width * height * 3;
    unsigned char *frame = malloc(frame_size);
    unsigned char *prev_frame = malloc(frame_size);
    if (!frame || !prev_frame) fatal("OOM allocating frames");

    // Initialize turbojpeg decompressor
    tjhandle tj = tjInitDecompress();
    if (!tj) fatal("tjInitDecompress failed");

    // Init SDL
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *win = SDL_CreateWindow("TVC3 Player", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                       width, height, SDL_WINDOW_SHOWN);
    if (!win) fatal("SDL_CreateWindow failed");
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) fatal("SDL_CreateRenderer failed");

    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STREAMING, width, height);
    if (!tex) fatal("SDL_CreateTexture failed");

    int running = 1;
    SDL_Event ev;

    // Read first keyframe
    uint32_t keysize = read_u32(f);
    unsigned char *keybuf = malloc(keysize);
    if (!keybuf) fatal("OOM keybuf");
    if (fread(keybuf, 1, keysize, f) != keysize) fatal("Failed to read keyframe data");

    // Decompress keyframe JPEG to frame (RGB)
    if (tjDecompress2(tj, keybuf, keysize, frame, width, 0, height, TJPF_RGB, TJFLAG_FASTDCT) != 0) {
        fprintf(stderr, "tjDecompress2 keyframe error: %s\n", tjGetErrorStr());
        fatal("JPEG decompress failed");
    }
    free(keybuf);
    memcpy(prev_frame, frame, frame_size);

    // Display first frame
    SDL_UpdateTexture(tex, NULL, frame, width * 3);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);

    // Main playback loop: read frames until EOF or user quits
    while (running) {
        // Non-blocking event handling
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = 0;
            if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_q) running = 0;
        }

        // Try to read next 4 bytes (skip_counter). If EOF, break.
        uint32_t skip_counter;
        if (fread(&skip_counter, 4, 1, f) != 1) {
            // EOF reached
            break;
        }

        // If skip_counter is zero but file may be corrupted; proceed.
        // Read block metadata
        uint32_t block_w = read_u32(f);
        uint32_t block_h = read_u32(f);
        uint32_t blocks_x = read_u32(f);
        uint32_t blocks_y = read_u32(f);
        uint32_t comp_mask_len = read_u32(f);

        unsigned char *comp_mask = malloc(comp_mask_len);
        if (!comp_mask) fatal("OOM comp_mask");
        if (fread(comp_mask, 1, comp_mask_len, f) != comp_mask_len) fatal("Failed to read comp_mask");

        // Decompress mask
        int blocks_total = blocks_x * blocks_y;
        int mask_bytes_len = (blocks_total + 7) / 8;
        unsigned char *mask_bytes = malloc(mask_bytes_len);
        if (!mask_bytes) fatal("OOM mask_bytes");
        uLongf dest_len = mask_bytes_len;
        if (uncompress(mask_bytes, &dest_len, comp_mask, comp_mask_len) != Z_OK) {
            fprintf(stderr, "Mask uncompress failed\n");
            free(comp_mask); free(mask_bytes);
            break;
        }
        free(comp_mask);

        uint32_t changed_blocks = read_u32(f);

        // For display: show prev_frame for skip_counter frames
        for (uint32_t s = 0; s < skip_counter && running; ++s) {
            SDL_UpdateTexture(tex, NULL, prev_frame, width * 3);
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, NULL, NULL);
            SDL_RenderPresent(ren);
            SDL_Delay(1000 / FPS);

            while (SDL_PollEvent(&ev)) {
                if (ev.type == SDL_QUIT) running = 0;
                if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_q) running = 0;
            }
        }

        // Start from previous frame
        memcpy(frame, prev_frame, frame_size);

        // For each changed block, read and decompress block JPEG and blit into frame
        for (uint32_t b = 0; b < (uint32_t)blocks_total; ++b) {
            int bit = 7 - (b % 8);
            if (!(mask_bytes[b / 8] & (1 << bit))) continue;

            uint32_t x0 = read_u32(f);
            uint32_t y0 = read_u32(f);
            uint32_t bw = read_u32(f);
            uint32_t bh = read_u32(f);
            uint32_t block_jpeg_size = read_u32(f);

            unsigned char *block_jpeg = malloc(block_jpeg_size);
            if (!block_jpeg) fatal("OOM block_jpeg");
            if (fread(block_jpeg, 1, block_jpeg_size, f) != block_jpeg_size) fatal("Failed to read block_jpeg");

            // Decompress block to temporary RGB buffer
            size_t block_rgb_size = bw * bh * 3;
            unsigned char *block_rgb = malloc(block_rgb_size);
            if (!block_rgb) fatal("OOM block_rgb");
            if (tjDecompress2(tj, block_jpeg, block_jpeg_size, block_rgb, bw, 0, bh, TJPF_RGB, TJFLAG_FASTDCT) != 0) {
                fprintf(stderr, "Block decompress error: %s\n", tjGetErrorStr());
                free(block_jpeg); free(block_rgb);
                fatal("JPEG block decompress failed");
            }

            // Blit block_rgb into frame at (x0,y0)
            for (uint32_t yy = 0; yy < bh; ++yy) {
                unsigned char *src = block_rgb + yy * bw * 3;
                unsigned char *dst = frame + ((y0 + yy) * width + x0) * 3;
                memcpy(dst, src, bw * 3);
            }

            free(block_jpeg);
            free(block_rgb);
        }

        free(mask_bytes);

        // Present composed frame
        SDL_UpdateTexture(tex, NULL, frame, width * 3);
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);

        // copy to prev_frame
        memcpy(prev_frame, frame, frame_size);

        // Wait for next frame interval
        SDL_Delay(1000 / FPS);
    }

    // Cleanup
    tjDestroy(tj);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    free(frame);
    free(prev_frame);
    fclose(f);

    printf("Playback finished.\n");
    return 0;
}
