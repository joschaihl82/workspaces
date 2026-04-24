/*
 * beamformer_rt.c
 *
 * Amalgamierte Single-file Version:
 *  - PulseAudio capture (2 mics)
 *  - STFT / iSTFT via FFTW3
 *  - ONNX Runtime C API mask inference (mit ausführlicher OrtStatus-Fehlerausgabe)
 *  - Mask-weighted PSD, 2x2 MVDR beamformer (analytic inversion)
 *  - Mono WAV output (beamformed)
 *
 * Wichtig: Passe model_path an (masknet.onnx). Dieses Programm gibt
 * ONNX Runtime Fehlermeldungen direkt aus (OrtStatus -> GetErrorMessage).
 *
 * Compile:
 *   gcc -std=c99 -O2 -o beamformer_rt beamformer_rt.c \
 *     -lpulse-simple -lpulse -lfftw3 -lonnxruntime -lm
 *
 * Hinweis: Dies ist ein Prototyp. Für Produktion: Threading, robustes Error-Handling,
 * Realtime-Prioritäten und optimierte ONNX SessionOptions hinzufügen.
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <stdint.h>
#include <math.h>
#include <errno.h>

#include <pulse/simple.h>
#include <pulse/error.h>

#include <fftw3.h>
#include <onnxruntime_c_api.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Configuration */
#define CHANNELS 2
#define FFT_SIZE 512
#define HOP (FFT_SIZE/2)
#define FREQ_BINS (FFT_SIZE/2 + 1)
#define MASK_TIME_CONTEXT 4
#define DIAG_EPS 1e-6
#define SAMPLE_RATE_DEFAULT 16000
#define OUT_WAV "beamformed.wav"

/* Signal handling */
static volatile sig_atomic_t global_done = 0;
static void handle_sigint(int s) { (void)s; global_done = 1; }

/* Simple complex struct and ops */
typedef struct { double re, im; } cplx;
static cplx c_add(cplx a, cplx b){ return (cplx){a.re+b.re, a.im+b.im}; }
static cplx c_sub(cplx a, cplx b){ return (cplx){a.re-b.re, a.im-b.im}; }
static cplx c_mul(cplx a, cplx b){ return (cplx){a.re*b.re - a.im*b.im, a.re*b.im + a.im*b.re}; }
static cplx c_conj(cplx a){ return (cplx){a.re, -a.im}; }
static cplx c_scale(cplx a, double s){ return (cplx){a.re*s, a.im*s}; }

/* Analytic 2x2 inversion */
static int invert_2x2(cplx *a00, cplx *a01, cplx *a10, cplx *a11) {
    cplx det = c_sub(c_mul(*a00, *a11), c_mul(*a01, *a10));
    double det_mag = det.re*det.re + det.im*det.im;
    if (det_mag < 1e-20) return -1;
    cplx inv00 = *a11;
    cplx inv01 = c_scale(*a01, -1.0);
    cplx inv10 = c_scale(*a10, -1.0);
    cplx inv11 = *a00;
    cplx det_conj = c_conj(det);
    cplx tmp00 = c_mul(inv00, det_conj);
    cplx tmp01 = c_mul(inv01, det_conj);
    cplx tmp10 = c_mul(inv10, det_conj);
    cplx tmp11 = c_mul(inv11, det_conj);
    double denom = det_mag;
    *a00 = c_scale(tmp00, 1.0/denom);
    *a01 = c_scale(tmp01, 1.0/denom);
    *a10 = c_scale(tmp10, 1.0/denom);
    *a11 = c_scale(tmp11, 1.0/denom);
    return 0;
}

/* ONNX Runtime wrapper with OrtStatus error printing */
static const OrtApi* ort = NULL;
typedef struct {
    OrtEnv* env;
    OrtSessionOptions* opts;
    OrtSession* sess;
    OrtAllocator* alloc;
    char* input_name;
    char* output_name;
} ONNXCtx;

static void print_ort_status_and_release(OrtStatus* status) {
    if (!status) return;
    const char *msg = ort->GetErrorMessage(status);
    if (msg) fprintf(stderr, "ONNX Runtime error: %s\n", msg);
    ort->ReleaseStatus(status);
}

/* free context */
static void onnx_free(ONNXCtx *ctx) {
    if (!ctx) return;
    if (ctx->input_name) free(ctx->input_name);
    if (ctx->output_name) free(ctx->output_name);
    if (ctx->sess) ort->ReleaseSession(ctx->sess);
    if (ctx->opts) ort->ReleaseSessionOptions(ctx->opts);
    if (ctx->env) ort->ReleaseEnv(ctx->env);
    free(ctx);
}

/* Initialize ONNX Runtime and print detailed errors on failure */
static ONNXCtx* onnx_init(const char *model_path) {
    ONNXCtx *ctx = (ONNXCtx*)calloc(1, sizeof(ONNXCtx));
    if (!ctx) return NULL;
    ort = OrtGetApiBase()->GetApi(ORT_API_VERSION);
    if (!ort) { free(ctx); return NULL; }

    OrtStatus* status = NULL;

    status = ort->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "masknet", &ctx->env);
    if (status != NULL) {
        print_ort_status_and_release(status);
        onnx_free(ctx);
        return NULL;
    }

    status = ort->CreateSessionOptions(&ctx->opts);
    if (status != NULL) {
        print_ort_status_and_release(status);
        onnx_free(ctx);
        return NULL;
    }
    ort->SetIntraOpNumThreads(ctx->opts, 1);

    /* Create session and check status */
    status = ort->CreateSession(ctx->env, model_path, ctx->opts, &ctx->sess);
    if (status != NULL) {
        fprintf(stderr, "ONNX CreateSession failed for '%s'\n", model_path);
        print_ort_status_and_release(status);
        onnx_free(ctx);
        return NULL;
    }

    /* allocator */
    status = ort->GetAllocatorWithDefaultOptions(&ctx->alloc);
    if (status != NULL) {
        print_ort_status_and_release(status);
        onnx_free(ctx);
        return NULL;
    }

    /* input/output names and counts */
    size_t ni = 0, no = 0;
    status = ort->SessionGetInputCount(ctx->sess, &ni);
    if (status != NULL) { print_ort_status_and_release(status); onnx_free(ctx); return NULL; }
    status = ort->SessionGetOutputCount(ctx->sess, &no);
    if (status != NULL) { print_ort_status_and_release(status); onnx_free(ctx); return NULL; }
    if (ni < 1 || no < 1) {
        fprintf(stderr, "ONNX model must have >=1 input and >=1 output (found %zu/%zu)\n", ni, no);
        onnx_free(ctx);
        return NULL;
    }

    char *inname = NULL, *outname = NULL;
    status = ort->SessionGetInputName(ctx->sess, 0, ctx->alloc, &inname);
    if (status != NULL) { print_ort_status_and_release(status); onnx_free(ctx); return NULL; }
    status = ort->SessionGetOutputName(ctx->sess, 0, ctx->alloc, &outname);
    if (status != NULL) { print_ort_status_and_release(status); if (inname) ort->AllocatorFree(ctx->alloc, inname); onnx_free(ctx); return NULL; }

    if (inname) ctx->input_name = strdup(inname);
    if (outname) ctx->output_name = strdup(outname);

    /* Some runtimes require freeing the names via allocator; attempt if available */
    if (inname) ort->AllocatorFree(ctx->alloc, inname);
    if (outname) ort->AllocatorFree(ctx->alloc, outname);

    return ctx;
}

/* Run inference: input mag (double) of size F*T -> output mask float F*T */
static float* onnx_infer_mask(ONNXCtx *ctx, const double *mag, int F, int T) {
    if (!ctx || !mag) return NULL;
    size_t total = (size_t)F * (size_t)T;
    float *inbuf = (float*)malloc(sizeof(float) * total);
    if (!inbuf) return NULL;
    for (size_t i = 0; i < total; ++i) inbuf[i] = (float)mag[i];

    int64_t dims[3] = {1, F, T};
    OrtValue* input_tensor = NULL;
    OrtMemoryInfo* mem_info = NULL;
    OrtStatus* status = ort->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem_info);
    if (status != NULL) { print_ort_status_and_release(status); free(inbuf); return NULL; }
    status = ort->CreateTensorWithDataAsOrtValue(mem_info, inbuf, sizeof(float)*total, dims, 3, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &input_tensor);
    if (status != NULL) { print_ort_status_and_release(status); ort->ReleaseMemoryInfo(mem_info); free(inbuf); return NULL; }
    ort->ReleaseMemoryInfo(mem_info);

    const char* input_names[1] = { ctx->input_name };
    const char* output_names[1] = { ctx->output_name };
    OrtValue* output_tensor = NULL;
    status = ort->Run(ctx->sess, NULL, input_names, (const OrtValue**)&input_tensor, 1, output_names, 1, &output_tensor);
    if (status != NULL) {
        fprintf(stderr, "ONNX Run failed\n");
        print_ort_status_and_release(status);
        ort->ReleaseValue(input_tensor);
        free(inbuf);
        return NULL;
    }

    float *outptr = NULL;
    status = ort->GetTensorMutableData(output_tensor, (void**)&outptr);
    if (status != NULL) {
        print_ort_status_and_release(status);
        ort->ReleaseValue(input_tensor);
        ort->ReleaseValue(output_tensor);
        free(inbuf);
        return NULL;
    }

    float *mask = (float*)malloc(sizeof(float) * total);
    if (mask) memcpy(mask, outptr, sizeof(float) * total);

    ort->ReleaseValue(input_tensor);
    ort->ReleaseValue(output_tensor);
    free(inbuf);
    return mask;
}

/* STFT helpers using FFTW */
typedef struct {
    int nfft;
    fftw_plan p_fwd, p_inv;
    double *inbuf;
    fftw_complex *outbuf;
    fftw_complex *ifft_in;
    double *ifft_out;
    double *window;
} STFTCtx;

static void make_hann(double *w, int N) {
    for (int n = 0; n < N; ++n) w[n] = 0.5 * (1.0 - cos(2.0 * M_PI * n / (N - 1)));
}

static STFTCtx* stft_init(int nfft) {
    STFTCtx *s = (STFTCtx*)calloc(1, sizeof(STFTCtx));
    if (!s) return NULL;
    s->nfft = nfft;
    s->inbuf = (double*)fftw_malloc(sizeof(double) * nfft);
    s->outbuf = (fftw_complex*)fftw_malloc(sizeof(fftw_complex) * (nfft/2+1));
    s->ifft_in = (fftw_complex*)fftw_malloc(sizeof(fftw_complex) * nfft);
    s->ifft_out = (double*)fftw_malloc(sizeof(double) * nfft);
    s->window = (double*)malloc(sizeof(double) * nfft);
    make_hann(s->window, nfft);
    s->p_fwd = fftw_plan_dft_r2c_1d(nfft, s->inbuf, s->outbuf, FFTW_MEASURE);
    s->p_inv = fftw_plan_dft_c2r_1d(nfft, s->ifft_in, s->ifft_out, FFTW_MEASURE);
    return s;
}
static void stft_free(STFTCtx *s) {
    if (!s) return;
    fftw_destroy_plan(s->p_fwd);
    fftw_destroy_plan(s->p_inv);
    fftw_free(s->inbuf);
    fftw_free(s->outbuf);
    fftw_free(s->ifft_in);
    fftw_free(s->ifft_out);
    free(s->window);
    free(s);
}
static void stft_forward(STFTCtx *s, const double *time_in, cplx *spec_out) {
    for (int i = 0; i < s->nfft; ++i) s->inbuf[i] = time_in[i] * s->window[i];
    fftw_execute(s->p_fwd);
    int F = s->nfft/2 + 1;
    for (int k = 0; k < F; ++k) {
        spec_out[k].re = s->outbuf[k][0];
        spec_out[k].im = s->outbuf[k][1];
    }
}
static void stft_inverse(STFTCtx *s, const cplx *spec_in, double *time_out) {
    int N = s->nfft;
    int F = N/2 + 1;
    for (int k = 0; k < F; ++k) {
        s->ifft_in[k][0] = spec_in[k].re;
        s->ifft_in[k][1] = spec_in[k].im;
    }
    for (int k = F; k < N; ++k) {
        s->ifft_in[k][0] = spec_in[N-k].re;
        s->ifft_in[k][1] = -spec_in[N-k].im;
    }
    fftw_execute(s->p_inv);
    for (int i = 0; i < N; ++i) time_out[i] = s->ifft_out[i] / (double)N;
}

/* WAV header helpers */
typedef struct {
    char riff[4];
    uint32_t overall_size;
    char wave[4];
    char fmt_chunk_marker[4];
    uint32_t length_of_fmt;
    uint16_t format_type;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t byterate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char data_chunk_header[4];
    uint32_t data_size;
} wav_header_t;

static void write_wav_header(FILE *f, int channels, int sample_rate, int bits_per_sample) {
    wav_header_t h;
    memcpy(h.riff, "RIFF", 4);
    h.overall_size = 0;
    memcpy(h.wave, "WAVE", 4);
    memcpy(h.fmt_chunk_marker, "fmt ", 4);
    h.length_of_fmt = 16;
    h.format_type = 1;
    h.channels = (uint16_t)channels;
    h.sample_rate = (uint32_t)sample_rate;
    h.bits_per_sample = (uint16_t)bits_per_sample;
    h.byterate = h.sample_rate * h.channels * (h.bits_per_sample / 8);
    h.block_align = h.channels * (h.bits_per_sample / 8);
    memcpy(h.data_chunk_header, "data", 4);
    h.data_size = 0;
    fwrite(&h, sizeof(h), 1, f);
}
static int finalize_wav_header(FILE *f) {
    long file_size = ftell(f);
    if (file_size < 0) return -1;
    uint32_t data_size = (uint32_t)(file_size - sizeof(wav_header_t));
    uint32_t overall_size = (uint32_t)(file_size - 8);
    if (fseek(f, 4, SEEK_SET) != 0) return -1;
    if (fwrite(&overall_size, sizeof(overall_size), 1, f) != 1) return -1;
    if (fseek(f, 40, SEEK_SET) != 0) return -1;
    if (fwrite(&data_size, sizeof(data_size), 1, f) != 1) return -1;
    fflush(f);
    return 0;
}

/* Main */
int main(int argc, char **argv) {
    signal(SIGINT, handle_sigint);

    const char *model_path = "masknet.onnx";
    const char *out_wav = OUT_WAV;
    int sample_rate = SAMPLE_RATE_DEFAULT;
    if (argc >= 2) model_path = argv[1];
    if (argc >= 3) out_wav = argv[2];
    if (argc >= 4) sample_rate = atoi(argv[3]);

    /* Init ONNX */
    ONNXCtx *onnx = onnx_init(model_path);
    if (!onnx) {
        fprintf(stderr, "ONNX Runtime not initialized; aborting.\n");
        return 1;
    }

    /* PulseAudio */
    pa_sample_spec ss;
    ss.format = PA_SAMPLE_S16NE;
    ss.channels = CHANNELS;
    ss.rate = sample_rate;
    int err;
    pa_simple *pa = pa_simple_new(NULL, "beamformer_rt", PA_STREAM_RECORD, NULL, "record", &ss, NULL, NULL, &err);
    if (!pa) {
        fprintf(stderr, "pa_simple_new failed: %s\n", pa_strerror(err));
        onnx_free(onnx);
        return 1;
    }

    /* STFT */
    STFTCtx *stft = stft_init(FFT_SIZE);
    if (!stft) { fprintf(stderr,"stft_init failed\n"); pa_simple_free(pa); onnx_free(onnx); return 1; }

    /* Buffers */
    double *buf_ch0 = (double*)calloc(FFT_SIZE, sizeof(double));
    double *buf_ch1 = (double*)calloc(FFT_SIZE, sizeof(double));
    double *overlap = (double*)calloc(FFT_SIZE, sizeof(double));
    int T = MASK_TIME_CONTEXT;
    int F = FREQ_BINS;
    cplx *X_frames = (cplx*)calloc((size_t)T * F * CHANNELS, sizeof(cplx));
    int frames_in_buffer = 0;
    double *mag = (double*)malloc(sizeof(double) * F * T);
    float *mask = NULL;
    cplx *spec0 = (cplx*)malloc(sizeof(cplx) * F);
    cplx *spec1 = (cplx*)malloc(sizeof(cplx) * F);
    cplx *out_spec = (cplx*)malloc(sizeof(cplx) * F);
    double *time_out = (double*)malloc(sizeof(double) * FFT_SIZE);
    int16_t *readbuf = (int16_t*)malloc(sizeof(int16_t) * HOP * CHANNELS);

    if (!buf_ch0 || !buf_ch1 || !overlap || !X_frames || !mag || !spec0 || !spec1 || !out_spec || !time_out || !readbuf) {
        fprintf(stderr,"Out of memory\n");
        goto cleanup;
    }

    /* Output WAV (mono) */
    FILE *out = fopen(out_wav, "wb+");
    if (!out) { fprintf(stderr,"Failed to open %s: %s\n", out_wav, strerror(errno)); goto cleanup; }
    write_wav_header(out, 1, sample_rate, 16);

    fprintf(stderr, "Recording and beamforming to '%s' (model=%s). Ctrl+C to stop.\n", out_wav, model_path);

    /* Main loop */
    while (!global_done) {
        ssize_t bytes_to_read = (ssize_t)(HOP * CHANNELS * sizeof(int16_t));
        if (pa_simple_read(pa, readbuf, (size_t)bytes_to_read, &err) < 0) {
            if (global_done) break;
            fprintf(stderr,"pa_simple_read error: %s\n", pa_strerror(err));
            break;
        }
        /* shift and append */
        memmove(buf_ch0, buf_ch0 + HOP, sizeof(double) * (FFT_SIZE - HOP));
        memmove(buf_ch1, buf_ch1 + HOP, sizeof(double) * (FFT_SIZE - HOP));
        for (int j = 0, i = 0; j < HOP; ++j, i += 2) {
            buf_ch0[FFT_SIZE - HOP + j] = (double)readbuf[i];
            buf_ch1[FFT_SIZE - HOP + j] = (double)readbuf[i+1];
        }

        /* STFT */
        stft_forward(stft, buf_ch0, spec0);
        stft_forward(stft, buf_ch1, spec1);

        /* push into circular buffer */
        if (frames_in_buffer < T) {
            cplx *dest = X_frames + (size_t)frames_in_buffer * F * CHANNELS;
            for (int f = 0; f < F; ++f) {
                dest[f*CHANNELS + 0] = spec0[f];
                dest[f*CHANNELS + 1] = spec1[f];
            }
            frames_in_buffer++;
        } else {
            memmove(X_frames, X_frames + (size_t)F * CHANNELS, sizeof(cplx) * (size_t)(T-1) * F * CHANNELS);
            cplx *dest = X_frames + (size_t)(T-1) * F * CHANNELS;
            for (int f = 0; f < F; ++f) {
                dest[f*CHANNELS + 0] = spec0[f];
                dest[f*CHANNELS + 1] = spec1[f];
            }
        }

        /* when buffer full, run mask inference and MVDR */
        if (frames_in_buffer == T) {
            /* build magnitude F x T (average across channels) */
            for (int t = 0; t < T; ++t) {
                cplx *frame_ptr = X_frames + (size_t)t * F * CHANNELS;
                for (int f = 0; f < F; ++f) {
                    cplx a = frame_ptr[f*CHANNELS + 0];
                    cplx b = frame_ptr[f*CHANNELS + 1];
                    double mag0 = sqrt(a.re*a.re + a.im*a.im);
                    double mag1 = sqrt(b.re*b.re + b.im*b.im);
                    mag[f*T + t] = 0.5 * (mag0 + mag1);
                }
            }
            if (mask) { free(mask); mask = NULL; }
            mask = onnx_infer_mask(onnx, mag, F, T);
            if (!mask) {
                fprintf(stderr,"ONNX inference failed; skipping frame\n");
                continue;
            }

            /* per-frequency PSDs and MVDR */
            for (int f = 0; f < F; ++f) {
                cplx s00={0,0}, s01={0,0}, s10={0,0}, s11={0,0};
                cplx n00={0,0}, n01={0,0}, n10={0,0}, n11={0,0};
                double sum_s=0.0, sum_n=0.0;
                for (int t = 0; t < T; ++t) {
                    cplx *frame_ptr = X_frames + (size_t)t * F * CHANNELS;
                    cplx x0 = frame_ptr[f*CHANNELS + 0];
                    cplx x1 = frame_ptr[f*CHANNELS + 1];
                    cplx x0x0 = c_mul(x0, c_conj(x0));
                    cplx x0x1 = c_mul(x0, c_conj(x1));
                    cplx x1x0 = c_mul(x1, c_conj(x0));
                    cplx x1x1 = c_mul(x1, c_conj(x1));
                    double m = mask[f*T + t];
                    s00 = c_add(s00, c_scale(x0x0, m));
                    s01 = c_add(s01, c_scale(x0x1, m));
                    s10 = c_add(s10, c_scale(x1x0, m));
                    s11 = c_add(s11, c_scale(x1x1, m));
                    n00 = c_add(n00, c_scale(x0x0, 1.0 - m));
                    n01 = c_add(n01, c_scale(x0x1, 1.0 - m));
                    n10 = c_add(n10, c_scale(x1x0, 1.0 - m));
                    n11 = c_add(n11, c_scale(x1x1, 1.0 - m));
                    sum_s += m;
                    sum_n += (1.0 - m);
                }
                if (sum_s > 0.0) {
                    s00 = c_scale(s00, 1.0 / sum_s);
                    s01 = c_scale(s01, 1.0 / sum_s);
                    s10 = c_scale(s10, 1.0 / sum_s);
                    s11 = c_scale(s11, 1.0 / sum_s);
                }
                if (sum_n > 0.0) {
                    n00 = c_scale(n00, 1.0 / sum_n);
                    n01 = c_scale(n01, 1.0 / sum_n);
                    n10 = c_scale(n10, 1.0 / sum_n);
                    n11 = c_scale(n11, 1.0 / sum_n);
                }
                /* diagonal loading */
                double trace = n00.re + n11.re;
                double eps = DIAG_EPS * (trace + 1.0);
                n00.re += eps; n11.re += eps;

                /* invert noise PSD */
                cplx inv00 = n00, inv01 = n01, inv10 = n10, inv11 = n11;
                if (invert_2x2(&inv00, &inv01, &inv10, &inv11) != 0) {
                    inv00 = (cplx){1.0,0.0}; inv01 = (cplx){0.0,0.0};
                    inv10 = (cplx){0.0,0.0}; inv11 = (cplx){1.0,0.0};
                }

                /* reference vector u = [1, 0]^T */
                cplx num0 = inv00;
                cplx num1 = inv10;
                cplx denom = inv00;
                double denom_mag = denom.re*denom.re + denom.im*denom.im;
                if (denom_mag < 1e-12) denom_mag = 1e-12;
                cplx denom_conj = c_conj(denom);
                cplx w0 = c_scale(c_mul(num0, denom_conj), 1.0 / denom_mag);
                cplx w1 = c_scale(c_mul(num1, denom_conj), 1.0 / denom_mag);

                /* apply weights to current frame (last frame) */
                cplx *cur_frame = X_frames + (size_t)(T-1) * F * CHANNELS;
                cplx x0 = cur_frame[f*CHANNELS + 0];
                cplx x1 = cur_frame[f*CHANNELS + 1];
                cplx y0 = c_mul(c_conj(w0), x0);
                cplx y1 = c_mul(c_conj(w1), x1);
                out_spec[f] = c_add(y0, y1);
            } /* freq loop */

            /* inverse STFT */
            stft_inverse(stft, out_spec, time_out);

            /* overlap-add and write HOP samples (mono) */
            int16_t out16[HOP];
            for (int i = 0; i < HOP; ++i) {
                double sample = time_out[i] + overlap[i];
                if (sample > INT16_MAX) sample = INT16_MAX;
                if (sample < INT16_MIN) sample = INT16_MIN;
                out16[i] = (int16_t)lrint(sample);
            }
            memmove(overlap, time_out + HOP, sizeof(double) * (FFT_SIZE - HOP));
            memset(overlap + (FFT_SIZE - HOP), 0, sizeof(double) * HOP);

            /* write to WAV */
            if (fwrite(out16, sizeof(int16_t), HOP, out) != (size_t)HOP) {
                fprintf(stderr,"WAV write error\n");
                break;
            }
        } /* end if frames_in_buffer == T */
    } /* main loop */

    /* finalize WAV */
    fflush(out);
    if (finalize_wav_header(out) != 0) {
        fprintf(stderr,"Failed to finalize WAV header\n");
    } else {
        fprintf(stderr,"WAV finalized: %s\n", out_wav);
    }

cleanup:
    if (mask) free(mask);
    free(mag);
    free(X_frames);
    free(spec0); free(spec1); free(out_spec); free(time_out);
    free(readbuf);
    free(buf_ch0); free(buf_ch1); free(overlap);
    stft_free(stft);
    if (pa) pa_simple_free(pa);
    if (onnx) onnx_free(onnx);
    if (out) fclose(out);
    return 0;
}
