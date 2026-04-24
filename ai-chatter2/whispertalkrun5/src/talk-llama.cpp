// main.cpp
// Amalgamated, refactored "Talk with AI" program in a single file.
// The main loop has been split into small helper functions and includes
// a working autoregressive generation loop that dynamically resolves
// available sampler APIs at runtime.

#include "common-sdl.h"
#include "common.h"
#include "common-whisper.h"
#include "whisper.h"
#include "llama.h"

#include <alsa/asoundlib.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <dlfcn.h>
#include <unistd.h>

// ----------------------------- ALSA helper functions -----------------------------

static snd_mixer_t *mixer_open_attach(const char *card) {
    snd_mixer_t *handle = nullptr;
    int err = snd_mixer_open(&handle, 0);
    if (err < 0) return nullptr;
    if ((err = snd_mixer_attach(handle, card)) < 0) {
        snd_mixer_close(handle);
        return nullptr;
    }
    if ((err = snd_mixer_selem_register(handle, NULL, NULL)) < 0) {
        snd_mixer_close(handle);
        return nullptr;
    }
    if ((err = snd_mixer_load(handle)) < 0) {
        snd_mixer_close(handle);
        return nullptr;
    }
    return handle;
}

static void mixer_close_safe(snd_mixer_t *handle) {
    if (handle) snd_mixer_close(handle);
}

static bool set_elem_capture_db(snd_mixer_elem_t *elem, long requested_db) {
    long min_db = 0, max_db = 0;
    if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) != 0) {
        return false;
    }
    long set_db = requested_db;
    if (set_db < min_db) set_db = min_db;
    if (set_db > max_db) set_db = max_db;

    snd_mixer_selem_channel_id_t channels[] = {
        SND_MIXER_SCHN_MONO,
        SND_MIXER_SCHN_FRONT_LEFT,
        SND_MIXER_SCHN_FRONT_RIGHT
    };

    bool changed = false;
    for (auto ch : channels) {
        if (snd_mixer_selem_set_capture_dB(elem, ch, set_db, 0) == 0) {
            changed = true;
        }
    }
    return changed;
}

static bool set_elem_capture_raw(snd_mixer_elem_t *elem, long requested_db) {
    long vol_min = 0, vol_max = 0;
    if (snd_mixer_selem_get_capture_volume_range(elem, &vol_min, &vol_max) != 0 || vol_max <= vol_min) {
        return false;
    }

    long raw_value = vol_min;
    long min_db = 0, max_db = 0;
    if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) == 0 && max_db > min_db) {
        double ratio = (double)(requested_db - min_db) / (double)(max_db - min_db);
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        raw_value = vol_min + (long)((vol_max - vol_min) * ratio + 0.5);
    } else {
        raw_value = vol_min + (long)((vol_max - vol_min) * 0.10 + 0.5);
    }

    if (snd_mixer_selem_set_capture_volume_all(elem, raw_value) == 0) {
        return true;
    }
    return false;
}

static bool enable_elem_capture_switch(snd_mixer_elem_t *elem) {
    if (snd_mixer_selem_has_capture_switch(elem)) {
        return snd_mixer_selem_set_capture_switch_all(elem, 1) == 0;
    }
    return false;
}

static void print_elem_name(snd_mixer_elem_t *elem) {
    snd_mixer_selem_id_t *sid = nullptr;
    if (snd_mixer_selem_id_malloc(&sid) == 0 && sid) {
        snd_mixer_selem_get_id(elem, sid);
        printf("Applied capture settings to element '%s'\n", snd_mixer_selem_id_get_name(sid));
        snd_mixer_selem_id_free(sid);
    } else {
        printf("Applied capture settings to an element\n");
    }
}

/*
 * setInputLoudness
 *   Sets microphone/capture controls that support dB to -60.00 dB (requested).
 *   Returns 0 if at least one control was successfully set, -1 on fatal error.
 */
int setInputLoudness(void) {
    const char *card = "default";
    const long requested_db = -6000; /* -60.00 dB in hundredths of dB */

    snd_mixer_t *handle = mixer_open_attach(card);
    if (!handle) {
        fprintf(stderr, "snd_mixer_open/attach/register/load error\n");
        return -1;
    }

    int any_set = 0;
    for (snd_mixer_elem_t *elem = snd_mixer_first_elem(handle); elem; elem = snd_mixer_elem_next(elem)) {
        if (!snd_mixer_selem_is_active(elem)) continue;

        bool changed = false;
        changed |= set_elem_capture_db(elem, requested_db);
        changed |= set_elem_capture_raw(elem, requested_db);
        changed |= enable_elem_capture_switch(elem);

        if (changed) {
            any_set = 1;
            print_elem_name(elem);
        }
    }

    mixer_close_safe(handle);

    if (!any_set) {
        fprintf(stderr, "No capture element with dB/volume support was found or nothing changed.\n");
        return -1;
    }
    return 0;
}

// ----------------------------- LLaMA token helpers -----------------------------

static std::vector<llama_token> llama_tokenize_wrap(struct llama_context *ctx, const std::string &text, bool add_bos) {
    const llama_model *model = llama_get_model(ctx);
    const llama_vocab *vocab = llama_model_get_vocab(model);

    int n_tokens = text.length() + (add_bos ? 1 : 0);
    std::vector<llama_token> result(n_tokens);
    n_tokens = llama_tokenize(vocab, text.data(), text.length(), result.data(), result.size(), add_bos, false);
    if (n_tokens < 0) {
        result.resize(-n_tokens);
        int check = llama_tokenize(vocab, text.data(), text.length(), result.data(), result.size(), add_bos, false);
        GGML_ASSERT(check == -n_tokens);
    } else {
        result.resize(n_tokens);
    }
    return result;
}

static std::string llama_token_to_piece_wrap(const struct llama_context *ctx, llama_token token) {
    const llama_model *model = llama_get_model(ctx);
    const llama_vocab *vocab = llama_model_get_vocab(model);

    std::vector<char> result(8, 0);
    int n = llama_token_to_piece(vocab, token, result.data(), result.size(), 0, false);
    if (n < 0) {
        result.resize(-n);
        int check = llama_token_to_piece(vocab, token, result.data(), result.size(), 0, false);
        GGML_ASSERT(check == -n);
    } else {
        result.resize(n);
    }
    return std::string(result.data(), result.size());
}

// ----------------------------- Whisper helpers -----------------------------

struct whisper_params {
    int32_t n_threads = std::min(4, (int)std::thread::hardware_concurrency());
    int32_t voice_ms = 10000;
    int32_t capture_id = -1;
    int32_t max_tokens = 32;
    int32_t audio_ctx = 0;
    int32_t n_gpu_layers = 999;
    float vad_thold = 0.6f;
    float freq_thold = 100.0f;
    bool translate = false;
    bool print_special = false;
    bool print_energy = false;
    bool no_timestamps = true;
    bool verbose_prompt = false;
    bool use_gpu = false;
    bool flash_attn = false;
    std::string person = "Georgi";
    std::string bot_name = "LLaMA";
    std::string wake_cmd = "";
    std::string heard_ok = "";
    std::string language = "en";
    std::string model_wsp = "/home/josh/whisper.cpp/models/ggml-base-q8_0.bin";
    std::string model_llama = "/dat/ai-models/tinyllama-1.1b-chat-v1.0.Q4_0.gguf";
    std::string speak = "speak";
    std::string speak_file = "to_speak.txt";
    std::string prompt = "";
    std::string fname_out;
    std::string path_session = "";
};

void whisper_print_usage(int argc, char **argv, const whisper_params &params);

static bool whisper_params_parse(int argc, char **argv, whisper_params &params) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            whisper_print_usage(argc, argv, params);
            exit(0);
        } else if (arg == "-t" || arg == "--threads") {
            params.n_threads = std::stoi(argv[++i]);
        } else if (arg == "-vms" || arg == "--voice-ms") {
            params.voice_ms = std::stoi(argv[++i]);
        } else if (arg == "-c" || arg == "--capture") {
            params.capture_id = std::stoi(argv[++i]);
        } else if (arg == "-mt" || arg == "--max-tokens") {
            params.max_tokens = std::stoi(argv[++i]);
        } else if (arg == "-ac" || arg == "--audio-ctx") {
            params.audio_ctx = std::stoi(argv[++i]);
        } else if (arg == "-ngl" || arg == "--n-gpu-layers") {
            params.n_gpu_layers = std::stoi(argv[++i]);
        } else if (arg == "-vth" || arg == "--vad-thold") {
            params.vad_thold = std::stof(argv[++i]);
        } else if (arg == "-fth" || arg == "--freq-thold") {
            params.freq_thold = std::stof(argv[++i]);
        } else if (arg == "-tr" || arg == "--translate") {
            params.translate = true;
        } else if (arg == "-ps" || arg == "--print-special") {
            params.print_special = true;
        } else if (arg == "-pe" || arg == "--print-energy") {
            params.print_energy = true;
        } else if (arg == "-vp" || arg == "--verbose-prompt") {
            params.verbose_prompt = true;
        } else if (arg == "-ng" || arg == "--no-gpu") {
            params.use_gpu = false;
        } else if (arg == "-fa" || arg == "--flash-attn") {
            params.flash_attn = true;
        } else if (arg == "-p" || arg == "--person") {
            params.person = argv[++i];
        } else if (arg == "-bn" || arg == "--bot-name") {
            params.bot_name = argv[++i];
        } else if (arg == "--session") {
            params.path_session = argv[++i];
        } else if (arg == "-w" || arg == "--wake-command") {
            params.wake_cmd = argv[++i];
        } else if (arg == "-ho" || arg == "--heard-ok") {
            params.heard_ok = argv[++i];
        } else if (arg == "-l" || arg == "--language") {
            params.language = argv[++i];
        } else if (arg == "-mw" || arg == "--model-whisper") {
            params.model_wsp = argv[++i];
        } else if (arg == "-ml" || arg == "--model-llama") {
            params.model_llama = argv[++i];
        } else if (arg == "-s" || arg == "--speak") {
            params.speak = argv[++i];
        } else if (arg == "-sf" || arg == "--speak-file") {
            params.speak_file = argv[++i];
        } else if (arg == "--prompt-file") {
            std::ifstream file(argv[++i]);
            params.prompt.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            if (!params.prompt.empty() && params.prompt.back() == '\n') params.prompt.pop_back();
        } else if (arg == "-f" || arg == "--file") {
            params.fname_out = argv[++i];
        } else {
            fprintf(stderr, "error: unknown argument: %s\n", arg.c_str());
            whisper_print_usage(argc, argv, params);
            exit(0);
        }
    }
    return true;
}

void whisper_print_usage(int /*argc*/, char **argv, const whisper_params &params) {
    fprintf(stderr, "\nusage: %s [options]\n\n", argv[0]);
    fprintf(stderr, "options:\n");
    fprintf(stderr, "  -t N, --threads N      [%-7d] number of threads\n", params.n_threads);
    fprintf(stderr, "  -vms N, --voice-ms N   [%-7d] voice duration ms\n", params.voice_ms);
    fprintf(stderr, "  -c ID, --capture ID    [%-7d] capture device ID\n", params.capture_id);
    fprintf(stderr, "  -mt N, --max-tokens N  [%-7d] max tokens per audio chunk\n", params.max_tokens);
    fprintf(stderr, "  -l LANG, --language    [%-7s] spoken language\n", params.language.c_str());
    fprintf(stderr, "  -mw FILE, --model-whisper  [%-7s] whisper model file\n", params.model_wsp.c_str());
    fprintf(stderr, "  -ml FILE, --model-llama    [%-7s] llama model file\n", params.model_llama.c_str());
    fprintf(stderr, "\n");
}

// ----------------------------- Transcription helpers -----------------------------

static std::vector<std::string> split_words(const std::string &txt) {
    std::vector<std::string> words;
    std::istringstream iss(txt);
    std::string w;
    while (iss >> w) words.push_back(w);
    return words;
}

static std::string sanitize_heard_text(std::string text) {
    // Compile regexes once for performance
    static const std::regex bracket_regex(R"(

\[.*?\]

)");
    static const std::regex paren_regex(R"(\(.*?\))");
    static const std::regex char_filter_regex(R"([^a-zA-Z0-9\.,\?!\s\:\'\-\"])");
    static const std::regex newline_regex(R"(\r?\n)");
    static const std::regex multi_space_regex(R"(\s{2,})");
    static const std::regex leading_ws_regex(R"(^\s+)");
    static const std::regex trailing_ws_regex(R"(\s+$)");

    // 1) Normalize common unicode punctuation to ASCII equivalents
    for (size_t i = 0; i + 2 < text.size(); ++i) {
        unsigned char c0 = static_cast<unsigned char>(text[i]);
        unsigned char c1 = static_cast<unsigned char>(text[i + 1]);
        unsigned char c2 = static_cast<unsigned char>(text[i + 2]);
        // UTF-8 sequences starting with 0xE2 for common punctuation
        if (c0 == 0xE2 && c1 == 0x80) {
            if (c2 == 0x9C || c2 == 0x9D) { // “ or ”
                text[i] = '"';
                text.erase(i + 1, 2);
            } else if (c2 == 0x94 || c2 == 0x93) { // — or –
                text[i] = '-';
                text.erase(i + 1, 2);
            } else if (c2 == 0x98 || c2 == 0x99) { // ‘ or ’
                text[i] = '\'';
                text.erase(i + 1, 2);
            }
        }
    }

    // 2) Remove bracketed [text] and parenthetical (text)
    text = std::regex_replace(text, bracket_regex, "");
    text = std::regex_replace(text, paren_regex, "");

    // 3) Remove control characters and normalize newlines to a single '\n'
    text = std::regex_replace(text, std::regex(R"([\x00-\x08\x0B\x0C\x0E-\x1F])"), "");
    text = std::regex_replace(text, newline_regex, "\n");

    // 4) Truncate at the first newline (keep only the first line)
    size_t pos = text.find('\n');
    if (pos != std::string::npos) {
        text.erase(pos);
    }

    // 5) Filter out unwanted characters but keep common punctuation and quotes
    text = std::regex_replace(text, char_filter_regex, "");

    // 6) Collapse multiple spaces into a single space
    text = std::regex_replace(text, multi_space_regex, " ");

    // 7) Trim leading and trailing whitespace
    text = std::regex_replace(text, leading_ws_regex, "");
    text = std::regex_replace(text, trailing_ws_regex, "");

    // 8) Final safety: limit length to a reasonable maximum (e.g., 1024 chars)
    const size_t MAX_LEN = 1024;
    if (text.size() > MAX_LEN) {
        text.resize(MAX_LEN);
        // trim trailing partial word or punctuation
        while (!text.empty() && !std::isspace(static_cast<unsigned char>(text.back())) &&
               text.back() != '.' && text.back() != '!' && text.back() != '?') {
            text.pop_back();
        }
        text = std::regex_replace(text, trailing_ws_regex, "");
    }

    return text;
}

static std::string transcribe(whisper_context *ctx, const whisper_params &params, const std::vector<float> &pcmf32, float &prob, int64_t &t_ms) {
    const auto t_start = std::chrono::high_resolution_clock::now();
    prob = 0.0f;
    t_ms = 0;

    whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    wparams.print_progress = false;
    wparams.print_special = params.print_special;
    wparams.print_realtime = false;
    wparams.print_timestamps = !params.no_timestamps;
    wparams.translate = params.translate;
    wparams.no_context = true;
    wparams.single_segment = true;
    wparams.max_tokens = params.max_tokens;
    wparams.language = params.language.c_str();
    wparams.n_threads = params.n_threads;

    std::vector<whisper_token> prompt_tokens;
    prompt_tokens.resize(1024);
    prompt_tokens.resize(whisper_tokenize(ctx, params.bot_name.c_str(), prompt_tokens.data(), prompt_tokens.size()));

    wparams.prompt_tokens = prompt_tokens.empty() ? nullptr : prompt_tokens.data();
    wparams.prompt_n_tokens = prompt_tokens.empty() ? 0 : prompt_tokens.size();
    wparams.audio_ctx = params.audio_ctx;

    if (whisper_full(ctx, wparams, pcmf32.data(), pcmf32.size()) != 0) {
        return "";
    }

    int prob_n = 0;
    std::string result;
    const int n_segments = whisper_full_n_segments(ctx);
    for (int i = 0; i < n_segments; ++i) {
        const char *text = whisper_full_get_segment_text(ctx, i);
        result += text;
        const int n_tokens = whisper_full_n_tokens(ctx, i);
        for (int j = 0; j < n_tokens; ++j) {
            const auto token = whisper_full_get_token_data(ctx, i, j);
            prob += token.p;
            ++prob_n;
        }
    }
    if (prob_n > 0) prob /= prob_n;
    const auto t_end = std::chrono::high_resolution_clock::now();
    t_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();
    return result;
}

// ----------------------------- High-level initialization helpers -----------------------------

static whisper_context *init_whisper_model(const whisper_params &params) {
    struct whisper_context_params cparams = whisper_context_default_params();
    cparams.use_gpu = params.use_gpu;
    cparams.flash_attn = params.flash_attn;
    return whisper_init_from_file_with_params(params.model_wsp.c_str(), cparams);
}

static llama_context *init_llama_model(const whisper_params &params, llama_model **out_model) {
    llama_backend_init();
    auto lmparams = llama_model_default_params();
    if (!params.use_gpu) lmparams.n_gpu_layers = 0;
    else lmparams.n_gpu_layers = params.n_gpu_layers;

    *out_model = llama_model_load_from_file(params.model_llama.c_str(), lmparams);
    if (!*out_model) return nullptr;

    llama_context_params lcparams = llama_context_default_params();
    lcparams.n_ctx = 2048;
    lcparams.n_threads = params.n_threads;
    lcparams.flash_attn = params.flash_attn;

    return llama_init_from_model(*out_model, lcparams);
}

static std::string build_prompt_llama(const whisper_params &params) {
    const std::string k_prompt_llama =
        R"(Text transcript of a never ending dialog, where {0} interacts with an AI assistant named {1}.
{1} is helpful, kind, honest, friendly, good at writing and never fails to answer {0}’s requests immediately and with details and precision.
There are no annotations like (30 seconds passed...) or (to himself), just what {0} and {1} say aloud to each other.
The transcript only includes text, it does not include markup like HTML and Markdown.
{1} responds with short and concise answers.

{0}{4} Hello, {1}!
{1}{4} Hello {0}! How may I help you today?
{0}{4} What time is it?
{1}{4} It is {2} o'clock.
{0}{4} What year is it?
{1}{4} We are in {3}.
{0}{4} What is a cat?
{1}{4} A cat is a domestic species of small carnivorous mammal. It is the only domesticated species in the family Felidae.
{0}{4} Name a color.
{1}{4} Blue
{0}{4})";

    std::string prompt = params.prompt.empty() ? k_prompt_llama : params.prompt;
    prompt.insert(0, 1, ' ');
    prompt = ::replace(prompt, "{0}", params.person);
    prompt = ::replace(prompt, "{1}", params.bot_name);

    {
        time_t t = time(0);
        struct tm *now = localtime(&t);
        char buf[128];
        strftime(buf, sizeof(buf), "%H:%M", now);
        prompt = ::replace(prompt, "{2}", buf);
    }
    {
        time_t t = time(0);
        struct tm *now = localtime(&t);
        char buf[128];
        strftime(buf, sizeof(buf), "%Y", now);
        prompt = ::replace(prompt, "{3}", buf);
    }
    prompt = ::replace(prompt, "{4}", ":");
    return prompt;
}

// ----------------------------- Main-loop subfunctions -----------------------------

// Detect speech using VAD and return a short captured buffer if speech is present.
// Returns true if speech was detected and out_pcm contains the captured audio.
static bool detect_speech_frame(audio_async &audio, const whisper_params &params, std::vector<float> &out_pcm) {
    out_pcm.clear();
    audio.get(2000, out_pcm);
    if (!::vad_simple(out_pcm, WHISPER_SAMPLE_RATE, 1250, params.vad_thold, params.freq_thold, params.print_energy)) {
        return false;
    }
    audio.get(params.voice_ms, out_pcm);
    return true;
}

// Validate wake command (if configured) and extract the spoken text after the wake phrase.
// Returns true if the wake command is satisfied (or not configured) and out_text contains the user text.
static bool validate_wake_and_extract(const whisper_params &params, const std::string &all_heard, std::string &out_text) {
    out_text.clear();
    if (all_heard.empty()) return false;

    auto words = split_words(all_heard);
    int wake_len = split_words(params.wake_cmd).size();

    std::string wake_heard, text_heard;
    for (int i = 0; i < (int)words.size(); ++i) {
        if (i < wake_len) wake_heard += words[i] + " ";
        else text_heard += words[i] + " ";
    }

    if (!params.wake_cmd.empty()) {
        float sim = similarity(wake_heard, params.wake_cmd);
        if (sim < 0.7f || text_heard.empty()) return false;
    } else {
        text_heard = all_heard;
    }

    out_text = sanitize_heard_text(text_heard);
    return !out_text.empty();
}

// Prepare LLaMA tokens for the given text (adds leading space and bot prompt suffix).
static std::vector<llama_token> prepare_llama_tokens(struct llama_context *ctx_llama, const whisper_params &params, const std::string &text_heard) {
    std::string t = text_heard;
    t.insert(0, 1, ' ');
    t += "\n" + params.bot_name + ":"; // chat_symb is ':'
    return llama_tokenize_wrap(ctx_llama, t, false);
}

// Append tokens to session vector (if session is used). Returns true on success.
static bool append_to_session(std::vector<llama_token> &session_tokens, const std::vector<llama_token> &tokens) {
    if (tokens.empty()) return false;
    session_tokens.insert(session_tokens.end(), tokens.begin(), tokens.end());
    return true;
}

// Prepare batch and call llama_decode for one step. Returns false on decode error.
static bool decode_and_generate_step(struct llama_context *ctx_llama, llama_batch &batch, std::vector<llama_token> &embd, int &n_past, int n_ctx, int n_keep, int n_prev, const std::vector<llama_token> &embd_inp) {
    if (embd.empty()) return true;

    if (n_past + (int)embd.size() > n_ctx) {
        n_past = n_keep;
        if ((int)embd_inp.size() > n_prev) {
            embd.insert(embd.begin(), embd_inp.begin() + embd_inp.size() - n_prev, embd_inp.end());
        } else {
            embd.insert(embd.begin(), embd_inp.begin(), embd_inp.end());
        }
    }

    batch.n_tokens = embd.size();
    for (int i = 0; i < batch.n_tokens; ++i) {
        batch.token[i] = embd[i];
        batch.pos[i] = n_past + i;
        batch.n_seq_id[i] = 1;
        batch.seq_id[i][0] = 0;
        batch.logits[i] = i == batch.n_tokens - 1;
    }

    if (llama_decode(ctx_llama, batch)) {
        fprintf(stderr, "decode_and_generate_step: llama_decode failed\n");
        return false;
    }

    n_past += batch.n_tokens;
    return true;
}

// Try to sample a token using whichever sampler API is available at runtime.
// Returns 0 on failure or if no token sampled; returns non-zero on success and sets *out_token.
static int sample_token_dynamic(llama_sampler *smpl, struct llama_context *ctx, llama_token *out_token, int n_past) {
    if (!out_token) return -1;
    *out_token = 0;

    // 1) Try sampler-chain API: int llama_sampler_chain_sample(llama_sampler*, llama_context*, llama_token*, int)
    typedef int (*fn_chain_sample_t)(llama_sampler*, llama_context*, llama_token*, int);
    fn_chain_sample_t fn_chain = (fn_chain_sample_t)dlsym(RTLD_DEFAULT, "llama_sampler_chain_sample");
    if (fn_chain) {
        int r = fn_chain(smpl, ctx, out_token, n_past);
        if (r == 0 || *out_token != 0) return 1;
        return r;
    }

    // 2) Try legacy single-call sampler: llama_token llama_sample_token(llama_context*, int seed, int top_k, float top_p, float temp)
    typedef llama_token (*fn_sample_token_t)(llama_context*, int, int, float, float);
    fn_sample_token_t fn_sample = (fn_sample_token_t)dlsym(RTLD_DEFAULT, "llama_sample_token");
    if (fn_sample) {
        const int seed = 0;
        const int top_k = 5;
        const float top_p = 0.80f;
        const float temp = 0.30f;
        llama_token tok = fn_sample(ctx, seed, top_k, top_p, temp);
        if (tok != 0) {
            *out_token = tok;
            return 1;
        }
        return 0;
    }

    // 3) Try greedy argmax using logits if available
    typedef const float *(*fn_get_logits_t)(llama_context*);
    fn_get_logits_t fn_get_logits = (fn_get_logits_t)dlsym(RTLD_DEFAULT, "llama_get_logits");
    if (fn_get_logits) {
        const float *logits = fn_get_logits(ctx);
        if (!logits) return 0;
        typedef int (*fn_n_vocab_t)(llama_context*);
        fn_n_vocab_t fn_n_vocab = (fn_n_vocab_t)dlsym(RTLD_DEFAULT, "llama_n_vocab");
        int n_vocab = 0;
        if (fn_n_vocab) n_vocab = fn_n_vocab(ctx);
        if (n_vocab <= 0) return 0;
        int best = 0;
        float bestv = logits[0];
        for (int i = 1; i < n_vocab; ++i) {
            if (logits[i] > bestv) {
                bestv = logits[i];
                best = i;
            }
        }
        *out_token = (llama_token)best;
        return 1;
    }

    return 0;
}

// Generate a response using the sampler chain and llama_decode to advance state.
// Prints tokens as they are produced and returns the assembled reply string.
static std::string generate_response(struct llama_context *ctx_llama,
                                     llama_sampler *smpl,
                                     llama_batch &batch,
                                     std::vector<llama_token> &embd,
                                     const std::vector<llama_token> &embd_inp,
                                     int &n_past, int n_ctx, int n_keep, int n_prev,
                                     const std::vector<std::string> &antiprompts,
                                     const whisper_params &params) {
    std::string reply;
    const int max_gen = 512;

    // 1) decode any pending input tokens
    if (!embd.empty()) {
        if (!decode_and_generate_step(ctx_llama, batch, embd, n_past, n_ctx, n_keep, n_prev, embd_inp)) {
            return reply;
        }
        embd.clear();
    }

    // 2) sample tokens one-by-one
    for (int gen = 0; gen < max_gen; ++gen) {
        llama_token sampled = 0;

        int sample_ok = sample_token_dynamic(smpl, ctx_llama, &sampled, n_past);
        if (sample_ok == 0 || sampled == 0) {
            break;
        }

        std::string piece = llama_token_to_piece_wrap(ctx_llama, sampled);
        if (piece.empty()) {
            break;
        }

        reply += piece;
        fprintf(stdout, "%s", piece.c_str());
        fflush(stdout);

        batch.n_tokens = 1;
        batch.token[0] = sampled;
        batch.pos[0] = n_past;
        batch.n_seq_id[0] = 1;
        batch.seq_id[0][0] = 0;
        batch.logits[0] = true;

        if (llama_decode(ctx_llama, batch)) {
            fprintf(stderr, "generate_response: llama_decode failed while advancing sampled token\n");
            break;
        }

        n_past += 1;

        for (const auto &ap : antiprompts) {
            if (!ap.empty() && reply.size() >= ap.size()) {
                if (reply.compare(reply.size() - ap.size(), ap.size(), ap) == 0) {
                    return reply;
                }
            }
        }

        if (!reply.empty() && reply.back() == '\n') {
            break;
        }
    }

    return reply;
}

// Handle generated text (print newline and optionally TTS).
static void handle_post_generation(const std::string &generated_text, const whisper_params &params) {
    if (generated_text.empty()) {
        fprintf(stdout, "\n");
        fflush(stdout);
        return;
    }
    if (generated_text.back() != '\n') {
        fprintf(stdout, "\n");
    }
    fflush(stdout);

    if (!params.speak.empty()) {
        std::ofstream ofs(params.speak_file);
        if (ofs) {
            ofs << generated_text;
            ofs.close();
            speak_with_file(params.speak, params.speak_file, params.speak_file, 2);
        }
    }
}

// ----------------------------- Main loop (orchestrator) -----------------------------

static void run_main_loop(whisper_context *ctx_wsp, llama_context *ctx_llama, llama_sampler *smpl, llama_model *model_llama, whisper_params &params) {
    audio_async audio(30 * 1000);
    if (!audio.init(params.capture_id, WHISPER_SAMPLE_RATE)) {
        fprintf(stderr, "audio.init() failed!\n");
        return;
    }
    audio.resume();
    audio.clear();

    std::string prompt_whisper = ::replace(R"(A conversation with a person called {1}.)", "{1}", params.bot_name);
    std::string prompt_llama = build_prompt_llama(params);

    auto embd_inp = llama_tokenize_wrap(ctx_llama, prompt_llama, true);
    llama_batch batch = llama_batch_init(llama_n_ctx(ctx_llama), 0, 1);
    batch.n_tokens = embd_inp.size();
    for (int i = 0; i < batch.n_tokens; ++i) {
        batch.token[i] = embd_inp[i];
        batch.pos[i] = i;
        batch.n_seq_id[i] = 1;
        batch.seq_id[i][0] = 0;
        batch.logits[i] = i == batch.n_tokens - 1;
    }
    if (llama_decode(ctx_llama, batch)) {
        fprintf(stderr, "failed to decode initial prompt\n");
        return;
    }

    printf("\n%s : done! start speaking in the microphone\n", __func__);
    if (!params.wake_cmd.empty()) {
        printf("%s : the wake-up command is: '%s%s%s'\n", __func__, "\033[1m", params.wake_cmd.c_str(), "\033[0m");
    }
    printf("\n%s%s", params.person.c_str(), ":");
    fflush(stdout);

    bool is_running = true;
    bool force_speak = false;
    float prob0 = 0.0f;
    const std::string chat_symb = ":";

    std::vector<float> pcmf32_cur;
    std::vector<llama_token> embd;
    std::vector<llama_token> session_tokens;
    std::vector<std::string> antiprompts = { params.person + chat_symb };
    const int voice_id = 2;
    const int n_keep = embd_inp.size();
    const int n_ctx = llama_n_ctx(ctx_llama);
    int n_past = n_keep;
    int n_prev = 64;

    while (is_running) {
        is_running = sdl_poll_events();
        if (!is_running) break;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        if (!detect_speech_frame(audio, params, pcmf32_cur) && !force_speak) {
            continue;
        }

        std::string all_heard;
        if (!force_speak) {
            int64_t t_ms = 0;
            all_heard = ::trim(transcribe(ctx_wsp, params, pcmf32_cur, prob0, t_ms));
        }

        std::string text_heard;
        if (!validate_wake_and_extract(params, all_heard, text_heard) && !force_speak) {
            audio.clear();
            continue;
        }

        if (!params.heard_ok.empty()) {
            speak_with_file(params.speak, params.heard_ok, params.speak_file, voice_id);
        }

        auto tokens = prepare_llama_tokens(ctx_llama, params, text_heard);
        if (tokens.empty() && !force_speak) {
            audio.clear();
            continue;
        }

        append_to_session(session_tokens, tokens);

        std::string display_text = " " + text_heard + "\n" + params.bot_name + chat_symb;
        fprintf(stdout, "%s%s%s", "\033[1m", display_text.c_str(), "\033[0m");
        fflush(stdout);

        embd = tokens;

        std::string generated_text = generate_response(ctx_llama, smpl, batch, embd, embd_inp, n_past, n_ctx, n_keep, n_prev, antiprompts, params);

        handle_post_generation(generated_text, params);

        audio.clear();
        force_speak = false;
    }

    audio.pause();
}

// ----------------------------- main() -----------------------------

extern "C" {
int nanotts(int argc, char **argv);
}

int main(int argc, char **argv) {
    if (setInputLoudness() != 0) {
        fprintf(stderr, "Warning: setInputLoudness failed or made no changes.\n");
    }

    whisper_params params;
    char *av[] = { (char*)"nanotts", (char*)"-v", (char*)"en-US", (char*)"-i", (char*)"Hello", (char*)"-p" };
    ::nanotts(6, av);

    if (!whisper_params_parse(argc, argv, params)) {
        return 1;
    }

    if (params.language != "auto" && whisper_lang_id(params.language.c_str()) == -1) {
        fprintf(stderr, "error: unknown language '%s'\n", params.language.c_str());
        whisper_print_usage(argc, argv, params);
        return 1;
    }

    whisper_context *ctx_wsp = init_whisper_model(params);
    if (!ctx_wsp) {
        fprintf(stderr, "No whisper.cpp model specified or failed to load.\n");
        return 1;
    }

    llama_model *model_llama = nullptr;
    llama_context *ctx_llama = init_llama_model(params, &model_llama);
    if (!ctx_llama) {
        fprintf(stderr, "No llama.cpp model specified or failed to load.\n");
        return 1;
    }

    // Initialize sampler chain (defaults similar to original program)
    auto sparams = llama_sampler_chain_default_params();
    llama_sampler *smpl = llama_sampler_chain_init(sparams);
    llama_sampler_chain_add(smpl, llama_sampler_init_top_k(5));
    llama_sampler_chain_add(smpl, llama_sampler_init_top_p(0.80f, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_temp(0.30f));
    llama_sampler_chain_add(smpl, llama_sampler_init_dist(0));

    run_main_loop(ctx_wsp, ctx_llama, smpl, model_llama, params);

    return 0;
}
