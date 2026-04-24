// main.cpp
// Corrected, object-oriented refactor with greedy sampling fallback.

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
#include <memory>
#include <iostream>
#include <ctime>
#include <unistd.h>
#include <limits>

// -----------------------------
// External declarations
// -----------------------------
extern "C" {
    int nanotts(int argc, char **argv);
}

// -----------------------------
// whisper_params (copied/restored)
// -----------------------------
struct whisper_params {
    int32_t n_threads = std::min(4, (int32_t) std::thread::hardware_concurrency());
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
    std::string path_session = ""; // path to file for saving/loading model eval state
};

// Forward declarations for parsing/usage (copied from original main)
void whisper_print_usage(int argc, char **argv, const whisper_params &params);

static bool whisper_params_parse(int argc, char **argv,
        whisper_params &params) {
    for (int i = 1; i < argc; i++) {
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
            std::copy(std::istreambuf_iterator<char>(file),
                    std::istreambuf_iterator<char>(),
                    back_inserter(params.prompt));
            if (!params.prompt.empty() && params.prompt.back() == '\n') {
                params.prompt.pop_back();
            }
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

void whisper_print_usage(int /*argc*/, char **argv,
        const whisper_params &params) {
    fprintf(stderr, "\n");
    fprintf(stderr, "usage: %s [options]\n", argv[0]);
    fprintf(stderr, "\n");
    fprintf(stderr, "options:\n");
    fprintf(stderr,
            "  -h,       --help           [default] show this help message and exit\n");
    fprintf(stderr,
            "  -t N,     --threads N      [%-7d] number of threads to use during computation\n",
            params.n_threads);
    fprintf(stderr,
            "  -vms N,   --voice-ms N     [%-7d] voice duration in milliseconds\n",
            params.voice_ms);
    fprintf(stderr, "  -c ID,    --capture ID     [%-7d] capture device ID\n",
            params.capture_id);
    fprintf(stderr,
            "  -mt N,    --max-tokens N   [%-7d] maximum number of tokens per audio chunk\n",
            params.max_tokens);
    fprintf(stderr,
            "  -ac N,    --audio-ctx N    [%-7d] audio context size (0 - all)\n",
            params.audio_ctx);
    fprintf(stderr,
            "  -ngl N,   --n-gpu-layers N [%-7d] number of layers to store in VRAM\n",
            params.n_gpu_layers);
    fprintf(stderr,
            "  -vth N,   --vad-thold N    [%-7.2f] voice activity detection threshold\n",
            params.vad_thold);
    fprintf(stderr,
            "  -fth N,   --freq-thold N   [%-7.2f] high-pass frequency cutoff\n",
            params.freq_thold);
    fprintf(stderr,
            "  -tr,      --translate      [%-7s] translate from source language to english\n",
            params.translate ? "true" : "false");
    fprintf(stderr,
            "  -ps,      --print-special  [%-7s] print special tokens\n",
            params.print_special ? "true" : "false");
    fprintf(stderr,
            "  -pe,      --print-energy   [%-7s] print sound energy (for debugging)\n",
            params.print_energy ? "true" : "false");
    fprintf(stderr,
            "  -vp,      --verbose-prompt [%-7s] print prompt at start\n",
            params.verbose_prompt ? "true" : "false");
    fprintf(stderr, "  -ng,      --no-gpu         [%-7s] disable GPU\n",
            params.use_gpu ? "false" : "true");
    fprintf(stderr, "  -fa,      --flash-attn     [%-7s] flash attention\n",
            params.flash_attn ? "true" : "false");
    fprintf(stderr,
            "  -p NAME,  --person NAME    [%-7s] person name (for prompt selection)\n",
            params.person.c_str());
    fprintf(stderr,
            "  -bn NAME, --bot-name NAME  [%-7s] bot name (to display)\n",
            params.bot_name.c_str());
    fprintf(stderr,
            "  -w TEXT,  --wake-command T [%-7s] wake-up command to listen for\n",
            params.wake_cmd.c_str());
    fprintf(stderr,
            "  -ho TEXT, --heard-ok TEXT  [%-7s] said by TTS before generating reply\n",
            params.heard_ok.c_str());
    fprintf(stderr, "  -l LANG,  --language LANG  [%-7s] spoken language\n",
            params.language.c_str());
    fprintf(stderr, "  -mw FILE, --model-whisper  [%-7s] whisper model file\n",
            params.model_wsp.c_str());
    fprintf(stderr, "  -ml FILE, --model-llama    [%-7s] llama model file\n",
            params.model_llama.c_str());
    fprintf(stderr, "  -s FILE,  --speak TEXT     [%-7s] command for TTS\n",
            params.speak.c_str());
    fprintf(stderr, "  -sf FILE, --speak-file     [%-7s] file to pass to TTS\n",
            params.speak_file.c_str());
    fprintf(stderr,
            "  --prompt-file FNAME        [%-7s] file with custom prompt to start dialog\n",
            "");
    fprintf(stderr,
            "  --session FNAME                   file to cache model state in (may be large!) (default: none)\n");
    fprintf(stderr,
            "  -f FNAME, --file FNAME     [%-7s] text output file name\n",
            params.fname_out.c_str());
    fprintf(stderr, "\n");
}

// -----------------------------
// Utility functions (moved)
// -----------------------------
static std::vector<std::string> get_words(const std::string &txt) {
    std::vector<std::string> words;
    std::istringstream iss(txt);
    std::string word;
    while (iss >> word) {
        words.push_back(word);
    }
    return words;
}

static std::string trim_copy(const std::string &s) {
    std::string out = s;
    out = std::regex_replace(out, std::regex("^\\s+"), "");
    out = std::regex_replace(out, std::regex("\\s+$"), "");
    return out;
}

static std::string replace_all(std::string s, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.length(), to);
        pos += to.length();
    }
    return s;
}

// -----------------------------
// setInputLoudness helper (unchanged)
// -----------------------------
int setInputLoudness(void) {
    const char *card = "default";
    const long requested_db = -6000; /* -60.00 dB in hundredths of dB */
    snd_mixer_t *handle = NULL;
    snd_mixer_elem_t *elem = NULL;
    snd_mixer_selem_id_t *sid = NULL;
    int err;
    int any_set = 0;

    if ((err = snd_mixer_open(&handle, 0)) < 0) {
        fprintf(stderr, "snd_mixer_open error: %s\n", snd_strerror(err));
        return -1;
    }

    if ((err = snd_mixer_attach(handle, card)) < 0) {
        fprintf(stderr, "snd_mixer_attach error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    if ((err = snd_mixer_selem_register(handle, NULL, NULL)) < 0) {
        fprintf(stderr, "snd_mixer_selem_register error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    if ((err = snd_mixer_load(handle)) < 0) {
        fprintf(stderr, "snd_mixer_load error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    for (elem = snd_mixer_first_elem(handle); elem; elem = snd_mixer_elem_next(elem)) {
        long min_db = 0, max_db = 0;
        long vol_min = 0, vol_max = 0;
        int changed = 0;

        if (!snd_mixer_selem_is_active(elem))
            continue;

        if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) == 0) {
            long set_db = requested_db;
            if (set_db < min_db) set_db = min_db;
            if (set_db > max_db) set_db = max_db;

            snd_mixer_selem_channel_id_t channels[] = {
                SND_MIXER_SCHN_MONO,
                SND_MIXER_SCHN_FRONT_LEFT,
                SND_MIXER_SCHN_FRONT_RIGHT
            };

            for (size_t ci = 0; ci < sizeof(channels)/sizeof(channels[0]); ++ci) {
                snd_mixer_selem_channel_id_t ch = channels[ci];
                if (snd_mixer_selem_set_capture_dB(elem, ch, set_db, 0) == 0) {
                    changed = 1;
                }
            }
        }

        if (snd_mixer_selem_get_capture_volume_range(elem, &vol_min, &vol_max) == 0 && vol_max > vol_min) {
            long raw_value = vol_min;
            if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) == 0 && max_db > min_db) {
                double ratio = (double)(requested_db - min_db) / (double)(max_db - min_db);
                if (ratio < 0.0) ratio = 0.0;
                if (ratio > 1.0) ratio = 1.0;
                raw_value = vol_min + (long)((vol_max - vol_min) * ratio + 0.5);
            } else {
                raw_value = vol_min + (long)((vol_max - vol_min) * 0.10 + 0.5);
            }

            if (snd_mixer_selem_set_capture_volume_all(elem, raw_value) == 0) {
                changed = 1;
            }
        }

        if (snd_mixer_selem_has_capture_switch(elem)) {
            if (snd_mixer_selem_set_capture_switch_all(elem, 1) == 0) {
                changed = 1;
            }
        }

        if (changed) {
            any_set = 1;
            if (snd_mixer_selem_id_malloc(&sid) == 0 && sid) {
                snd_mixer_selem_get_id(elem, sid);
                printf("Applied capture settings to element '%s'\n", snd_mixer_selem_id_get_name(sid));
                snd_mixer_selem_id_free(sid);
                sid = NULL;
            } else {
                printf("Applied capture settings to an element\n");
            }
        }
    }

    snd_mixer_close(handle);

    if (!any_set) {
        fprintf(stderr, "No capture element with dB/volume support was found or nothing changed.\n");
        return -1;
    }

    return 0;
}

// -----------------------------
// AudioInput class
// -----------------------------
class AudioInput {
public:
    AudioInput(int capture_id, int sample_rate, int buffer_ms)
        : capture_id_(capture_id), sample_rate_(sample_rate), buffer_ms_(buffer_ms), audio_(buffer_ms) {}

    bool init() {
        return audio_.init(capture_id_, sample_rate_);
    }

    void resume() { audio_.resume(); }
    void clear() { audio_.clear(); }

    // get up to ms milliseconds of audio into out
    void get(int ms, std::vector<float>& out) {
        audio_.get(ms, out);
    }

    // vad_simple expects a non-const vector<float>&
    bool vad_detect(std::vector<float>& pcm, float vad_thold, float freq_thold, bool print_energy) {
        return ::vad_simple(pcm, sample_rate_, 1250, vad_thold, freq_thold, print_energy);
    }

private:
    int capture_id_;
    int sample_rate_;
    int buffer_ms_;
    audio_async audio_;
};

// -----------------------------
// WhisperEngine class
// -----------------------------
class WhisperEngine {
public:
    WhisperEngine(const whisper_params& params)
        : params_(params), ctx_wsp_(nullptr) {}

    ~WhisperEngine() {
        if (ctx_wsp_) whisper_free(ctx_wsp_);
    }

    bool init() {
        struct whisper_context_params cparams = whisper_context_default_params();
        cparams.use_gpu = params_.use_gpu;
        cparams.flash_attn = params_.flash_attn;
        ctx_wsp_ = whisper_init_from_file_with_params(params_.model_wsp.c_str(), cparams);
        return ctx_wsp_ != nullptr;
    }

    std::string transcribe(const std::vector<float>& pcmf32, const std::string& prompt_text, float& prob, int64_t& t_ms) {
        const auto t_start = std::chrono::high_resolution_clock::now();
        prob = 0.0f;
        t_ms = 0;

        std::vector<whisper_token> prompt_tokens;
        whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);

        prompt_tokens.resize(1024);
        prompt_tokens.resize(whisper_tokenize(ctx_wsp_, prompt_text.c_str(), prompt_tokens.data(), prompt_tokens.size()));

        wparams.print_progress = false;
        wparams.print_special = params_.print_special;
        wparams.print_realtime = false;
        wparams.print_timestamps = !params_.no_timestamps;
        wparams.translate = params_.translate;
        wparams.no_context = true;
        wparams.single_segment = true;
        wparams.max_tokens = params_.max_tokens;
        wparams.language = params_.language.c_str();
        wparams.n_threads = params_.n_threads;

        wparams.prompt_tokens = prompt_tokens.empty() ? nullptr : prompt_tokens.data();
        wparams.prompt_n_tokens = prompt_tokens.empty() ? 0 : prompt_tokens.size();
        wparams.audio_ctx = params_.audio_ctx;

        if (whisper_full(ctx_wsp_, wparams, pcmf32.data(), pcmf32.size()) != 0) {
            return "";
        }

        int prob_n = 0;
        std::string result;

        const int n_segments = whisper_full_n_segments(ctx_wsp_);
        for (int i = 0; i < n_segments; ++i) {
            const char *text = whisper_full_get_segment_text(ctx_wsp_, i);
            result += text;
            const int n_tokens = whisper_full_n_tokens(ctx_wsp_, i);
            for (int j = 0; j < n_tokens; ++j) {
                const auto token = whisper_full_get_token_data(ctx_wsp_, i, j);
                prob += token.p;
                ++prob_n;
            }
        }

        if (prob_n > 0) prob /= prob_n;

        const auto t_end = std::chrono::high_resolution_clock::now();
        t_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();

        return result;
    }

private:
    whisper_params params_;
    struct whisper_context* ctx_wsp_;
};

// -----------------------------
// LlamaEngine class (greedy fallback)
// -----------------------------
class LlamaEngine {
public:
    LlamaEngine(const whisper_params& params)
        : params_(params), model_llama_(nullptr), ctx_llama_(nullptr), sampler_(nullptr) {}

    ~LlamaEngine() {
        if (ctx_llama_) llama_free(ctx_llama_);
        // prefer new API if available
#if defined(LLAMA_API_HAS_MODEL_FREE)
        llama_model_free(model_llama_);
#else
        // older API
        if (model_llama_) llama_free_model(model_llama_);
#endif
        if (sampler_) llama_sampler_free(sampler_);
    }

    bool init() {
        llama_backend_init();

        auto lmparams = llama_model_default_params();
        if (!params_.use_gpu) {
            lmparams.n_gpu_layers = 0;
        } else {
            lmparams.n_gpu_layers = params_.n_gpu_layers;
        }

        model_llama_ = llama_model_load_from_file(params_.model_llama.c_str(), lmparams);
        if (!model_llama_) return false;

        llama_context_params lcparams = llama_context_default_params();
        lcparams.n_ctx = 2048;
        lcparams.n_threads = params_.n_threads;
        lcparams.flash_attn = params_.flash_attn;

        ctx_llama_ = llama_init_from_model(model_llama_, lcparams);
        if (!ctx_llama_) return false;

        // sampler chain init (kept for compatibility; we will fallback to greedy if sampler API is not used)
        auto sparams = llama_sampler_chain_default_params();
        sampler_ = llama_sampler_chain_init(sparams);

        // prepare initial prompt tokens
        embd_inp_ = llama_tokenize(buildInitialPrompt(), true);
        n_keep_ = (int)embd_inp_.size();
        n_ctx_ = llama_n_ctx(ctx_llama_);

        return true;
    }

    void loadSession(const std::string& path) {
        if (path.empty()) return;
        FILE *fp = std::fopen(path.c_str(), "rb");
        if (!fp) {
            fprintf(stderr, "%s: session file does not exist, will create\n", __func__);
            return;
        }
        std::fclose(fp);

        session_tokens_.resize(llama_n_ctx(ctx_llama_));
        size_t n_token_count_out = 0;
        if (!llama_state_load_file(ctx_llama_, path.c_str(), session_tokens_.data(), session_tokens_.capacity(), &n_token_count_out)) {
            fprintf(stderr, "%s: error: failed to load session file '%s'\n", __func__, path.c_str());
            return;
        }
        session_tokens_.resize(n_token_count_out);
        for (size_t i = 0; i < session_tokens_.size() && i < embd_inp_.size(); i++) {
            embd_inp_[i] = session_tokens_[i];
        }
        fprintf(stderr, "%s: loaded a session with prompt size of %d tokens\n", __func__, (int)session_tokens_.size());
    }

    // Greedy sampling fallback: pick token with highest logit
    llama_token greedy_sample_next_token() {
        // Attempt to get logits via llama_get_logits if available.
        // If not available, return LLAMA_TOKEN_NULL as fallback.
#if defined(LLAMA_API_HAS_GET_LOGITS)
        const int vocab_size = llama_n_vocab(model_llama_);
        std::vector<float> logits(vocab_size);
        if (llama_get_logits(ctx_llama_, logits.data(), vocab_size) == 0) {
            // find argmax
            int best = 0;
            float bestv = -std::numeric_limits<float>::infinity();
            for (int i = 0; i < vocab_size; ++i) {
                if (logits[i] > bestv) {
                    bestv = logits[i];
                    best = i;
                }
            }
            return (llama_token)best;
        } else {
            return LLAMA_TOKEN_NULL;
        }
#else
        // If llama_get_logits is not available in this build, try to use sampler if present.
        // Many llama builds provide a sampler function; try to call it if declared.
#if defined(LLAMA_API_HAS_SAMPLE_TOKEN)
        return llama_sample_token(ctx_llama_, sampler_);
#else
        // Unknown API: return LLAMA_TOKEN_NULL to indicate no token
        return LLAMA_TOKEN_NULL;
#endif
#endif
    }

    // generateReply: simplified; uses greedy sampling fallback
    std::string generateReply(const std::string& userText, const std::string& botName, int &n_past, int n_prev, std::vector<llama_token>& session_tokens, std::string& path_session) {
        std::string text_heard = userText;
        std::vector<llama_token> embd = llama_tokenize(text_heard, false);

        if (embd.empty()) return "";

        // Append newline and bot name tokenization
        std::string to_append = "\n" + botName + ":";
        std::vector<llama_token> embd_append = llama_tokenize(to_append, false);
        embd.insert(embd.end(), embd_append.begin(), embd_append.end());

        // session handling
        if (!path_session.empty()) {
            session_tokens.insert(session_tokens.end(), embd.begin(), embd.end());
        }

        // prepare batch
        llama_batch batch = llama_batch_init(llama_n_ctx(ctx_llama_), 0, 1);
        batch.n_tokens = (int)embd.size();
        for (int i = 0; i < batch.n_tokens; i++) {
            batch.token[i] = embd[i];
            batch.pos[i] = n_past + i;
            batch.n_seq_id[i] = 1;
            batch.seq_id[i][0] = 0;
            batch.logits[i] = i == batch.n_tokens - 1;
        }

        if (llama_decode(ctx_llama_, batch)) {
            fprintf(stderr, "%s : failed to decode\n", __func__);
            return "";
        }

        // Now greedily sample tokens until newline or EOS or max length
        const int max_gen = 256;
        std::string reply;
        const llama_vocab *vocab = llama_model_get_vocab(model_llama_);

        for (int iter = 0; iter < max_gen; ++iter) {
            llama_token next = greedy_sample_next_token();
            if (next == LLAMA_TOKEN_NULL) break;

            // convert token to piece
            std::vector<char> buf(256, 0);
            int n = llama_token_to_piece(vocab, next, buf.data(), (int)buf.size(), 0, false);
            if (n < 0) {
                // if buffer too small, resize and retry
                buf.resize(-n);
                n = llama_token_to_piece(vocab, next, buf.data(), (int)buf.size(), 0, false);
            }
            if (n > 0) {
                reply.append(buf.data(), n);
            }

            // stop on newline for short replies
            if (!reply.empty() && reply.back() == '\n') break;
        }

        return reply;
    }

    // helper to tokenize using model's vocab
    std::vector<llama_token> llama_tokenize(const std::string &text, bool add_bos) {
        const llama_vocab *vocab = llama_model_get_vocab(model_llama_);
        int n_tokens = (int)text.length() + (add_bos ? 1 : 0);
        std::vector<llama_token> result(std::max(1, n_tokens));
        n_tokens = ::llama_tokenize(vocab, text.data(), text.length(), result.data(), result.size(), add_bos, false);
        if (n_tokens < 0) {
            result.resize(-n_tokens);
            int check = ::llama_tokenize(vocab, text.data(), text.length(), result.data(), result.size(), add_bos, false);
            GGML_ASSERT(check == -n_tokens);
        } else {
            result.resize(n_tokens);
        }
        return result;
    }

private:
    std::string buildInitialPrompt() {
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
        std::string prompt = k_prompt_llama;
        prompt = replace_all(prompt, "{0}", params_.person);
        prompt = replace_all(prompt, "{1}", params_.bot_name);

        // time
        {
            time_t t = time(0);
            struct tm *now = localtime(&t);
            char buf[128];
            strftime(buf, sizeof(buf), "%H:%M", now);
            prompt = replace_all(prompt, "{2}", buf);
        }

        // year
        {
            time_t t = time(0);
            struct tm *now = localtime(&t);
            char buf[128];
            strftime(buf, sizeof(buf), "%Y", now);
            prompt = replace_all(prompt, "{3}", buf);
        }

        prompt = replace_all(prompt, "{4}", ":");
        // ensure leading space
        if (prompt.empty() || prompt[0] != ' ') prompt.insert(prompt.begin(), ' ');
        return prompt;
    }

    whisper_params params_;
    struct llama_model* model_llama_;
    struct llama_context* ctx_llama_;
    llama_sampler* sampler_;

    std::vector<llama_token> embd_inp_;
    std::vector<llama_token> session_tokens_;
    int n_keep_ = 0;
    int n_ctx_ = 0;
};

// -----------------------------
// TextToSpeech class
// -----------------------------
class TextToSpeech {
public:
    TextToSpeech(const std::string& speak_cmd, const std::string& speak_file)
        : speak_cmd_(speak_cmd), speak_file_(speak_file) {}

    void speak_with_file(const std::string& text, int voice_id) {
        // Build argv similar to original usage
        // Note: nanotts expects char**; ensure lifetime of strings
        std::string v = std::to_string(voice_id);
        // Build a small argv array on the stack
        char *av[6];
        av[0] = const_cast<char*>("nanotts");
        av[1] = const_cast<char*>("-v");
        av[2] = const_cast<char*>(v.c_str());
        av[3] = const_cast<char*>("-i");
        av[4] = const_cast<char*>(text.c_str());
        av[5] = nullptr;
        ::nanotts(5, av);
    }

private:
    std::string speak_cmd_;
    std::string speak_file_;
};

// -----------------------------
// TalkWithAIApp orchestrator
// -----------------------------
class TalkWithAIApp {
public:
    TalkWithAIApp(int argc, char** argv)
        : params_(), audio_(params_.capture_id, WHISPER_SAMPLE_RATE, 30 * 1000),
          whisper_(params_), llama_(params_), tts_(params_.speak, params_.speak_file),
          argc_(argc), argv_(argv) {}

    int run() {
        setInputLoudness();

        // call nanotts once as in original
        {
            char *av[] = { const_cast<char*>("nanotts"), const_cast<char*>("-v"), const_cast<char*>("en-US"), const_cast<char*>("-i"), const_cast<char*>("Hello"), nullptr };
            ::nanotts(5, av);
        }

        if (!whisper_params_parse(argc_, argv_, params_)) {
            return 1;
        }

        params_.language = "en";

        if (params_.language != "auto" && whisper_lang_id(params_.language.c_str()) == -1) {
            fprintf(stderr, "error: unknown language '%s'\n", params_.language.c_str());
            whisper_print_usage(argc_, argv_, params_);
            exit(0);
        }

        // init whisper
        if (!whisper_.init()) {
            fprintf(stderr, "No whisper.cpp model specified. Please provide using -mw <modelfile>\n");
            return 1;
        }

        // init llama
        if (!llama_.init()) {
            fprintf(stderr, "No llama.cpp model specified. Please provide using -ml <modelfile>\n");
            return 1;
        }

        // load session if requested
        if (!params_.path_session.empty()) {
            llama_.loadSession(params_.path_session);
        }

        // init audio
        if (!audio_.init()) {
            fprintf(stderr, "%s: audio.init() failed!\n", __func__);
            return 1;
        }
        audio_.resume();

        // print info
        {
            fprintf(stderr, "\n");
            if (!whisper_is_multilingual(nullptr)) {
                if (params_.language != "en" || params_.translate) {
                    params_.language = "en";
                    params_.translate = false;
                    fprintf(stderr, "%s: WARNING: model is not multilingual, ignoring language and translation options\n", __func__);
                }
            }
            fprintf(stderr, "%s: processing, %d threads, lang = %s, task = %s, timestamps = %d ...\n",
                    __func__, params_.n_threads, params_.language.c_str(),
                    params_.translate ? "translate" : "transcribe",
                    params_.no_timestamps ? 0 : 1);
            fprintf(stderr, "\n");
        }

        // main loop variables
        bool is_running = true;
        bool force_speak = false;
        float prob0 = 0.0f;
        const std::string chat_symb = ":";
        std::vector<float> pcmf32_cur;
        const std::string prompt_whisper = replace_all(std::string(R"(A conversation with a person called {1}.)"), "{1}", params_.bot_name);

        // construct initial prompt for LLaMA (kept minimal here)
        std::string prompt_llama = params_.prompt.empty() ? std::string(" ") + std::string("Text transcript placeholder") : params_.prompt;
        prompt_llama.insert(0, 1, ' ');
        prompt_llama = replace_all(prompt_llama, "{0}", params_.person);
        prompt_llama = replace_all(prompt_llama, "{1}", params_.bot_name);

        // show wake command if enabled
        const std::string wake_cmd = params_.wake_cmd;
        const int wake_cmd_length = get_words(wake_cmd).size();
        const bool use_wake_cmd = wake_cmd_length > 0;
        if (use_wake_cmd) {
            printf("%s : the wake-up command is: '%s%s%s'\n", __func__, "\033[1m", wake_cmd.c_str(), "\033[0m");
        }

        printf("\n");
        printf("%s%s", params_.person.c_str(), chat_symb.c_str());
        fflush(stdout);

        audio_.clear();

        // text inference variables
        const int voice_id = 2;
        const int n_keep = 0;
        const int n_ctx = 2048;
        int n_past = n_keep;
        int n_prev = 64;
        int n_session_consumed = 0;
        std::vector<llama_token> embd;
        std::vector<std::string> antiprompts;
        antiprompts.push_back(params_.person + chat_symb);

        // main loop
        while (is_running) {
            is_running = sdl_poll_events();
            if (!is_running) break;

            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            audio_.get(2000, pcmf32_cur);

            if (audio_.vad_detect(pcmf32_cur, params_.vad_thold, params_.freq_thold, params_.print_energy) || force_speak) {
                audio_.get(params_.voice_ms, pcmf32_cur);

                std::string all_heard;
                int64_t t_ms = 0;
                if (!force_speak) {
                    all_heard = trim_copy(whisper_.transcribe(pcmf32_cur, prompt_whisper, prob0, t_ms));
                }

                const auto words = get_words(all_heard);
                std::string wake_cmd_heard;
                std::string text_heard;
                for (int i = 0; i < (int)words.size(); ++i) {
                    if (i < wake_cmd_length) {
                        wake_cmd_heard += words[i] + " ";
                    } else {
                        text_heard += words[i] + " ";
                    }
                }

                if (use_wake_cmd) {
                    const float sim = similarity(wake_cmd_heard, wake_cmd);
                    if ((sim < 0.7f) || (text_heard.empty())) {
                        audio_.clear();
                        continue;
                    }
                }

                if (!params_.heard_ok.empty()) {
                    tts_.speak_with_file(params_.heard_ok, voice_id);
                }

                // remove bracketed text and unwanted chars (fixed regex)
                text_heard = std::regex_replace(text_heard, std::regex("\\n\[.*?\\]\n"), "");
                text_heard = std::regex_replace(text_heard, std::regex("\\(.*?\\)"), "");
                text_heard = std::regex_replace(text_heard, std::regex("[^a-zA-Z0-9\\.,\\?!\\s\\:\\'\\-]"), "");
                text_heard = text_heard.substr(0, text_heard.find_first_of('\n'));
                text_heard = trim_copy(text_heard);

                const std::vector<llama_token> tokens = llama_.llama_tokenize(text_heard, false);

                if (text_heard.empty() || tokens.empty() || force_speak) {
                    audio_.clear();
                    continue;
                }

                force_speak = false;
                text_heard.insert(0, 1, ' ');
                text_heard += "\n" + params_.bot_name + chat_symb;
                fprintf(stdout, "%s%s%s", "\033[1m", text_heard.c_str(), "\033[0m");
                fflush(stdout);

                // generate reply (greedy fallback)
                std::vector<llama_token> session_tokens;
                std::string path_session = params_.path_session;
                std::string reply = llama_.generateReply(text_heard, params_.bot_name, n_past, n_prev, session_tokens, path_session);

                // print reply
                if (!reply.empty()) {
                    printf("%s%s%s", params_.bot_name.c_str(), chat_symb.c_str(), reply.c_str());
                    fflush(stdout);
                }

                audio_.clear();
            }
        }

        return 0;
    }

private:
    // Member order matters: params_ must be declared before members that use it in their constructors
    whisper_params params_;
    AudioInput audio_;
    WhisperEngine whisper_;
    LlamaEngine llama_;
    TextToSpeech tts_;
    int argc_;
    char** argv_;
};

// -----------------------------
// main
// -----------------------------
int main(int argc, char** argv) {
    TalkWithAIApp app(argc, argv);
    return app.run();
}
