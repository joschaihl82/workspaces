// main.cpp - Amalgamated single-file build
// Combines main(), helpers, llm_chat_detect_template, llm_chat_apply_template, and a fallback llama_sample_token.
// Paste this file into src/main.cpp (replace existing) and add to your CMake build.

#include "common-sdl.h"
#include "common.h"
#include "common-whisper.h"
#include "whisper.h"
#include "llama.h"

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
#include <unistd.h>
#include <alsa/asoundlib.h>
#include <stdio.h>
#include <memory>
#include <cctype>

// ---------------------------
// Minimal types used by helpers
// If your project already defines these, these definitions are compatible but
// you can remove duplicates to avoid redefinition errors.
// ---------------------------

// A simple enum for template selection; if your project defines a different
// llm_chat_template type, adapt or remove this definition.
enum class llm_chat_template {
    Unknown = 0,
    LlamaPrompt,
    WhisperPrompt
};

// ---------------------------
// Existing helpers from original file (kept and adapted)
// ---------------------------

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

// LLaMA helper wrappers
static std::vector<llama_token> llama_tokenize(struct llama_context *ctx,
        const std::string &text, bool add_bos) {
    const llama_model *model = llama_get_model(ctx);
    const llama_vocab *vocab = llama_model_get_vocab(model);

    int n_tokens = text.length() + add_bos;
    std::vector<llama_token> result(n_tokens);
    n_tokens = llama_tokenize(vocab, text.data(), text.length(), result.data(),
            result.size(), add_bos, false);
    if (n_tokens < 0) {
        result.resize(-n_tokens);
        int check = llama_tokenize(vocab, text.data(), text.length(),
                result.data(), result.size(), add_bos, false);
        GGML_ASSERT(check == -n_tokens);
    } else {
        result.resize(n_tokens);
    }
    return result;
}

static std::string llama_token_to_piece(const struct llama_context *ctx,
        llama_token token) {
    const llama_model *model = llama_get_model(ctx);
    const llama_vocab *vocab = llama_model_get_vocab(model);

    std::vector<char> result(8, 0);
    const int n_tokens = llama_token_to_piece(vocab, token, result.data(),
            result.size(), 0, false);
    if (n_tokens < 0) {
        result.resize(-n_tokens);
        int check = llama_token_to_piece(vocab, token, result.data(),
                result.size(), 0, false);
        GGML_ASSERT(check == -n_tokens);
    } else {
        result.resize(n_tokens);
    }

    return std::string(result.data(), result.size());
}

// command-line parameters
struct whisper_params {
    int32_t n_threads = std::min(4,
            (int32_t) std::thread::hardware_concurrency());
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
    std::string model_llama =
            "/dat/ai-models/tinyllama-1.1b-chat-v1.0.Q4_0.gguf";
    std::string speak = "speak";
    std::string speak_file = "to_speak.txt";
    std::string prompt = "";
    std::string fname_out;
    std::string path_session = ""; // path to file for saving/loading model eval state
};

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

// transcribe wrapper
static std::string transcribe(whisper_context *ctx,
        const whisper_params &params, const std::vector<float> &pcmf32,
        const std::string prompt_text, float &prob, int64_t &t_ms) {
    const auto t_start = std::chrono::high_resolution_clock::now();

    prob = 0.0f;
    t_ms = 0;

    std::vector<whisper_token> prompt_tokens;

    whisper_full_params wparams = whisper_full_default_params(
            WHISPER_SAMPLING_GREEDY);

    prompt_tokens.resize(1024);
    prompt_tokens.resize(
            whisper_tokenize(ctx, prompt_text.c_str(), prompt_tokens.data(),
                    prompt_tokens.size()));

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

    wparams.prompt_tokens =
            prompt_tokens.empty() ? nullptr : prompt_tokens.data();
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

    if (prob_n > 0) {
        prob /= prob_n;
    }

    const auto t_end = std::chrono::high_resolution_clock::now();
    t_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            t_end - t_start).count();

    return result;
}

static std::vector<std::string> get_words(const std::string &txt) {
    std::vector<std::string> words;

    std::istringstream iss(txt);
    std::string word;
    while (iss >> word) {
        words.push_back(word);
    }

    return words;
}

const std::string k_prompt_whisper =
        R"(A conversation with a person called {1}.)";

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

extern "C" {
int nanotts(int argc, char **argv);
}

// ---------------------------
// Implementations requested by user
// - llm_chat_detect_template(std::string const&)
// - llm_chat_apply_template(llm_chat_template, const std::vector<llama_chat_message const*>&, std::string&, bool)
// - llama_sample_token(struct llama_sampler*, struct llama_context*, int)
// ---------------------------

std::string llm_chat_detect_template(const std::string &txt) {
    if (txt.empty()) return "";

    std::string s = txt;
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c){ return std::tolower(c); });

    static const std::regex re_placeholders("\\{0\\}|\\{1\\}|\\{2\\}|\\{3\\}|\\{4\\}");
    if (std::regex_search(s, re_placeholders)) {
        return "llama_prompt";
    }

    if (s.find("a conversation with a person called") != std::string::npos ||
        s.find("a conversation with") != std::string::npos) {
        return "whisper_prompt";
    }

    if (s.find("never ending dialog") != std::string::npos ||
        s.find("text transcript of a never ending dialog") != std::string::npos) {
        return "llama_prompt";
    }

    return "";
}

// String-based helper used by the enum-based API below.
static bool llm_chat_apply_template_str(const std::string &tmpl_id,
                                        const std::vector<const llama_chat_message*> &messages,
                                        std::string &out,
                                        bool include_system) {
    out.clear();
    if (messages.empty()) return false;

    auto trim = [](std::string s) -> std::string {
        s = std::regex_replace(s, std::regex("^[ \\t\\r\\n]+"), "");
        s = std::regex_replace(s, std::regex("[ \\t\\r\\n]+$"), "");
        return s;
    };

    std::vector<std::pair<std::string,std::string>> msgs;
    msgs.reserve(messages.size());
    for (const llama_chat_message* m : messages) {
        if (!m) continue;
        msgs.emplace_back(m->role, trim(m->content));
    }
    if (msgs.empty()) return false;

    std::string id = tmpl_id;
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c){ return std::tolower(c); });

    if (id.find("llama") != std::string::npos) {
        out += "Text transcript of a dialog between a person and an AI assistant.\n";
        out += "The transcript only includes text, no annotations.\n\n";
        for (const auto &p : msgs) {
            if (!include_system && (p.first == "system" || p.first == "meta")) continue;
            std::string label = p.first.empty() ? "user" : p.first;
            label[0] = static_cast<char>(std::toupper((unsigned char)label[0]));
            out += label + ": " + p.second + "\n";
        }
        return true;
    }

    if (id.find("whisper") != std::string::npos) {
        std::string person_name = "Person";
        for (const auto &p : msgs) {
            if (p.first == "user" && !p.second.empty()) {
                std::istringstream iss(p.second);
                std::string first;
                if (iss >> first) {
                    first = std::regex_replace(first, std::regex("[^A-Za-z0-9\\-]"), "");
                    if (!first.empty()) person_name = first;
                }
                break;
            }
        }
        out = "A conversation with a person called " + person_name + ".";
        return true;
    }

    // Generic fallback
    {
        std::ostringstream oss;
        for (const auto &p : msgs) {
            if (!include_system && (p.first == "system" || p.first == "meta")) continue;
            std::string label = p.first.empty() ? "user" : p.first;
            std::transform(label.begin(), label.end(), label.begin(), [](unsigned char c){ return std::tolower(c); });
            oss << label << ": " << p.second << "\n";
        }
        out = oss.str();
        if (!out.empty() && out.back() == '\n') out.pop_back();
        return true;
    }
}

// The exact symbol the linker complained about expects llm_chat_apply_template(llm_chat_template, vector<llama_chat_message const*>, string&, bool)
// Provide that overload here.
bool llm_chat_apply_template(llm_chat_template tmpl,
                             const std::vector<const llama_chat_message*> &messages,
                             std::string &out,
                             bool include_system) {
    std::string id;
    switch (tmpl) {
        case llm_chat_template::LlamaPrompt: id = "llama_prompt"; break;
        case llm_chat_template::WhisperPrompt: id = "whisper_prompt"; break;
        default: id = "generic"; break;
    }
    return llm_chat_apply_template_str(id, messages, out, include_system);
}

// Also provide a convenience overload that accepts a string template id.
bool llm_chat_apply_template(const std::string &tmpl_id,
                             const std::vector<const llama_chat_message*> &messages,
                             std::string &out,
                             bool include_system) {
    return llm_chat_apply_template_str(tmpl_id, messages, out, include_system);
}

// ---------------------------
// Fallback sampler implementation
// Provide a simple greedy sampler if the project does not expose llama_sample_token.
// This function reads logits from the context and returns argmax token.
// ---------------------------

extern "C" llama_token llama_sample_token(struct llama_sampler * /*sampler*/, struct llama_context *ctx, int /*n_past*/) {
    if (!ctx) return (llama_token)0;

    // Get logits from context
    const float *logits = llama_get_logits(ctx);
    if (!logits) return (llama_token)0;

    // Get vocab size via model->vocab (use non-deprecated API)
    const llama_model *model = llama_get_model(ctx);
    if (!model) return (llama_token)0;
    const llama_vocab *vocab = llama_model_get_vocab(model);
    if (!vocab) return (llama_token)0;

    const int n_vocab = llama_vocab_n_tokens(vocab);
    if (n_vocab <= 0) return (llama_token)0;

    // Greedy argmax fallback
    int best_id = 0;
    float best_val = logits[0];
    for (int i = 1; i < n_vocab; ++i) {
        const float v = logits[i];
        if (v > best_val) {
            best_val = v;
            best_id = i;
        }
    }

    return (llama_token)best_id;
}


// ---------------------------
// Refactored main and helpers (amalgamated)
// The main() here is compact and delegates to helper functions below.
// ---------------------------

// Forward declarations
bool init_startup(int argc, char **argv, whisper_params &params);
struct whisper_context* init_whisper(const whisper_params &params);
struct llama_context* init_llama(const whisper_params &params,
                                 llama_model* &out_model_llama,
                                 llama_sampler* &out_sampler,
                                 llama_batch &out_batch,
                                 std::vector<llama_token> &out_embd_inp,
                                 std::vector<llama_token> &out_session_tokens,
                                 bool &out_need_to_save_session);
bool init_audio_device(audio_async &audio, const whisper_params &params);
void run_main_loop(audio_async &audio,
                   whisper_context *ctx_wsp,
                   llama_context *ctx_llama,
                   llama_sampler *sampler,
                   llama_batch &batch,
                   const whisper_params &params,
                   std::vector<llama_token> &embd_inp,
                   std::vector<llama_token> &session_tokens,
                   bool &need_to_save_session);
bool process_audio_chunk(audio_async &audio,
                         whisper_context *ctx_wsp,
                         llama_context *ctx_llama,
                         llama_sampler *sampler,
                         llama_batch &batch,
                         const whisper_params &params,
                         std::vector<llama_token> &embd_inp,
                         std::vector<llama_token> &session_tokens,
                         bool &need_to_save_session,
                         int &n_past,
                         int &n_prev,
                         int &n_session_consumed,
                         const std::string &chat_symb,
                         const std::string &prompt_whisper,
                         float &prob0);

// main()
int main(int argc, char **argv) {
    setInputLoudness();

    whisper_params params;
    // keep original nanotts call (silently ignore return)
    char *av[] = { (char*)"nanotts", (char*)"-v", (char*)"en-US", (char*)"-i", (char*)"Hello", (char*)"-p" };
    ::nanotts(6, av);

    if (!init_startup(argc, argv, params)) {
        return 1;
    }

    struct whisper_context *ctx_wsp = init_whisper(params);
    if (!ctx_wsp) return 1;

    llama_model *model_llama = nullptr;
    llama_sampler *sampler = nullptr;
    llama_batch batch = llama_batch_init(0, 0, 0);
    std::vector<llama_token> embd_inp;
    std::vector<llama_token> session_tokens;
    bool need_to_save_session = false;

    struct llama_context *ctx_llama = init_llama(params, model_llama, sampler,
                                                batch, embd_inp, session_tokens,
                                                need_to_save_session);
    if (!ctx_llama) return 1;

    audio_async audio(30 * 1000);
    if (!init_audio_device(audio, params)) return 1;

    run_main_loop(audio, ctx_wsp, ctx_llama, sampler, batch,
                  params, embd_inp, session_tokens, need_to_save_session);

    // cleanup
    audio.pause();
    whisper_free(ctx_wsp);
    if (sampler) llama_sampler_free(sampler);
    llama_batch_free(batch);
    llama_free(ctx_llama);
    if (model_llama) llama_model_free(model_llama);
    llama_backend_free();

    return 0;
}

// Helper implementations (init_startup, init_whisper, init_llama, init_audio_device, run_main_loop, process_audio_chunk)
// These are adapted from earlier refactor and preserve original behavior.

bool init_startup(int argc, char **argv, whisper_params &params) {
    if (!whisper_params_parse(argc, argv, params)) return false;

    params.language = "en";

    if (params.language != "auto"
            && whisper_lang_id(params.language.c_str()) == -1) {
        fprintf(stderr, "error: unknown language '%s'\n",
                params.language.c_str());
        whisper_print_usage(argc, argv, params);
        return false;
    }
    return true;
}

struct whisper_context* init_whisper(const whisper_params &params) {
    struct whisper_context_params cparams = whisper_context_default_params();

    cparams.use_gpu = params.use_gpu;
    cparams.flash_attn = params.flash_attn;

    struct whisper_context *ctx_wsp = whisper_init_from_file_with_params(
            params.model_wsp.c_str(), cparams);
    if (!ctx_wsp) {
        fprintf(stderr,
                "No whisper.cpp model specified. Please provide using -mw <modelfile>\n");
        return nullptr;
    }
    return ctx_wsp;
}

struct llama_context* init_llama(const whisper_params &params,
                                 llama_model* &out_model_llama,
                                 llama_sampler* &out_sampler,
                                 llama_batch &out_batch,
                                 std::vector<llama_token> &out_embd_inp,
                                 std::vector<llama_token> &out_session_tokens,
                                 bool &out_need_to_save_session) {
    llama_backend_init();

    auto lmparams = llama_model_default_params();
    if (!params.use_gpu) {
        lmparams.n_gpu_layers = 0;
    } else {
        lmparams.n_gpu_layers = params.n_gpu_layers;
    }

    out_model_llama = llama_model_load_from_file(params.model_llama.c_str(), lmparams);
    if (!out_model_llama) {
        fprintf(stderr,
                "No llama.cpp model specified. Please provide using -ml <modelfile>\n");
        return nullptr;
    }

    llama_context_params lcparams = llama_context_default_params();
    lcparams.n_ctx = 2048;
    lcparams.n_threads = params.n_threads;
    lcparams.flash_attn = params.flash_attn;

    struct llama_context *ctx_llama = llama_init_from_model(out_model_llama, lcparams);

    out_batch = llama_batch_init(llama_n_ctx(ctx_llama), 0, 1);

    const float top_k = 5;
    const float top_p = 0.80f;
    const float temp = 0.30f;
    const int seed = 0;

    auto sparams = llama_sampler_chain_default_params();
    out_sampler = llama_sampler_chain_init(sparams);

    if (temp > 0.0f) {
        llama_sampler_chain_add(out_sampler, llama_sampler_init_top_k(top_k));
        llama_sampler_chain_add(out_sampler, llama_sampler_init_top_p(top_p, 1));
        llama_sampler_chain_add(out_sampler, llama_sampler_init_temp(temp));
        llama_sampler_chain_add(out_sampler, llama_sampler_init_dist(seed));
    } else {
        llama_sampler_chain_add(out_sampler, llama_sampler_init_greedy());
    }

    std::string prompt_llama = params.prompt.empty() ? k_prompt_llama : params.prompt;
    prompt_llama.insert(0, 1, ' ');
    prompt_llama = ::replace(prompt_llama, "{0}", params.person);
    prompt_llama = ::replace(prompt_llama, "{1}", params.bot_name);

    {
        time_t t = time(0);
        struct tm *now = localtime(&t);
        char buf[128];
        strftime(buf, sizeof(buf), "%H:%M", now);
        prompt_llama = ::replace(prompt_llama, "{2}", buf);
    }
    {
        time_t t = time(0);
        struct tm *now = localtime(&t);
        char buf[128];
        strftime(buf, sizeof(buf), "%Y", now);
        prompt_llama = ::replace(prompt_llama, "{3}", buf);
    }
    const std::string chat_symb = ":";
    prompt_llama = ::replace(prompt_llama, "{4}", chat_symb);

    out_embd_inp = ::llama_tokenize(ctx_llama, prompt_llama, true);

    out_need_to_save_session = !params.path_session.empty();

    if (!params.path_session.empty()) {
        fprintf(stderr, "%s: attempting to load saved session from %s\n",
                __func__, params.path_session.c_str());

        FILE *fp = std::fopen(params.path_session.c_str(), "rb");
        if (fp != NULL) {
            std::fclose(fp);

            out_session_tokens.resize(llama_n_ctx(ctx_llama));
            size_t n_token_count_out = 0;
            if (!llama_state_load_file(ctx_llama, params.path_session.c_str(),
                    out_session_tokens.data(), out_session_tokens.capacity(),
                    &n_token_count_out)) {
                fprintf(stderr, "%s: error: failed to load session file '%s'\n",
                        __func__, params.path_session.c_str());
            } else {
                out_session_tokens.resize(n_token_count_out);
                for (size_t i = 0; i < out_session_tokens.size(); i++) {
                    out_embd_inp[i] = out_session_tokens[i];
                }

                fprintf(stderr,
                        "%s: loaded a session with prompt size of %d tokens\n",
                        __func__, (int) out_session_tokens.size());
            }
        } else {
            fprintf(stderr, "%s: session file does not exist, will create\n",
                    __func__);
        }
    }

    // evaluate the initial prompt
    {
        fprintf(stdout, "\n");
        fprintf(stdout, "%s : initializing - please wait ...\n", __func__);

        out_batch.n_tokens = out_embd_inp.size();

        for (int i = 0; i < out_batch.n_tokens; i++) {
            out_batch.token[i] = out_embd_inp[i];
            out_batch.pos[i] = i;
            out_batch.n_seq_id[i] = 1;
            out_batch.seq_id[i][0] = 0;
            out_batch.logits[i] = i == out_batch.n_tokens - 1;
        }
    }

    if (llama_decode(ctx_llama, out_batch)) {
        fprintf(stderr, "%s : failed to decode\n", __func__);
        llama_batch_free(out_batch);
        llama_free(ctx_llama);
        return nullptr;
    }

    return ctx_llama;
}

bool init_audio_device(audio_async &audio, const whisper_params &params) {
    if (!audio.init(params.capture_id, WHISPER_SAMPLE_RATE)) {
        fprintf(stderr, "%s: audio.init() failed!\n", __func__);
        return false;
    }
    audio.resume();
    audio.clear();
    return true;
}

void run_main_loop(audio_async &audio,
                   whisper_context *ctx_wsp,
                   llama_context *ctx_llama,
                   llama_sampler *sampler,
                   llama_batch &batch,
                   const whisper_params &params,
                   std::vector<llama_token> &embd_inp,
                   std::vector<llama_token> &session_tokens,
                   bool &need_to_save_session) {
    bool is_running = true;
    float prob0 = 0.0f;

    const std::string chat_symb = ":";
    const std::string prompt_whisper = ::replace(k_prompt_whisper, "{1}", params.bot_name);

    const int n_keep = embd_inp.size();
    int n_past = n_keep;
    int n_prev = 64;
    int n_session_consumed = !params.path_session.empty() && session_tokens.size() > 0 ? session_tokens.size() : 0;

    printf("%s : done! start speaking in the microphone\n", __func__);
    if (!params.wake_cmd.empty()) {
        printf("%s : the wake-up command is: '%s%s%s'\n", __func__, "\033[1m", params.wake_cmd.c_str(), "\033[0m");
    }
    printf("\n");
    printf("%s%s", params.person.c_str(), chat_symb.c_str());
    fflush(stdout);

    audio.clear();

    while (is_running) {
        is_running = sdl_poll_events();
        if (!is_running) break;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        bool ok = process_audio_chunk(audio, ctx_wsp, ctx_llama, sampler, batch,
                                      params, embd_inp, session_tokens, need_to_save_session,
                                      n_past, n_prev, n_session_consumed, chat_symb,
                                      prompt_whisper, prob0);
        (void)ok;
    }
}

bool process_audio_chunk(audio_async &audio,
                         whisper_context *ctx_wsp,
                         llama_context *ctx_llama,
                         llama_sampler *sampler,
                         llama_batch &batch,
                         const whisper_params &params,
                         std::vector<llama_token> &embd_inp,
                         std::vector<llama_token> &session_tokens,
                         bool &need_to_save_session,
                         int &n_past,
                         int &n_prev,
                         int &n_session_consumed,
                         const std::string &chat_symb,
                         const std::string &prompt_whisper,
                         float &prob0) {
    std::vector<float> pcmf32_cur;
    audio.get(2000, pcmf32_cur);

    if (!::vad_simple(pcmf32_cur, WHISPER_SAMPLE_RATE, 1250,
            params.vad_thold, params.freq_thold, params.print_energy)) {
        return false;
    }

    audio.get(params.voice_ms, pcmf32_cur);

    int64_t t_ms = 0;
    prob0 = 0.0f;
    std::string all_heard = ::trim(::transcribe(ctx_wsp, params, pcmf32_cur, prompt_whisper, prob0, t_ms));

    const auto words = get_words(all_heard);
    std::string wake_cmd_heard;
    std::string text_heard;
    const int wake_cmd_length = get_words(params.wake_cmd).size();
    for (int i = 0; i < (int) words.size(); ++i) {
        if (i < wake_cmd_length) wake_cmd_heard += words[i] + " ";
        else text_heard += words[i] + " ";
    }

    if (wake_cmd_length > 0) {
        const float sim = similarity(wake_cmd_heard, params.wake_cmd);
        if ((sim < 0.7f) || (text_heard.empty())) {
            audio.clear();
            return false;
        }
    }

    if (!params.heard_ok.empty()) {
        speak_with_file(params.speak, params.heard_ok, params.speak_file, 2);
    }

    // Clean transcript using regex_replace without '\n' in patterns (single-line C strings)
    text_heard = std::regex_replace(text_heard, std::regex("\\[[^\\n]*\\]"), "");
    text_heard = std::regex_replace(text_heard, std::regex("\\([^\\n]*\\)"), "");
    text_heard = std::regex_replace(text_heard, std::regex("[^a-zA-Z0-9\\.,\\?! \\t\\:\\'\\-]"), "");

    size_t pos_n = text_heard.find_first_of('\n');
    if (pos_n != std::string::npos) text_heard = text_heard.substr(0, pos_n);

    text_heard = std::regex_replace(text_heard, std::regex("^[ \\t]+"), "");
    text_heard = std::regex_replace(text_heard, std::regex("[ \\t]+$"), "");

    const std::vector<llama_token> tokens = llama_tokenize(ctx_llama, text_heard.c_str(), false);
    if (text_heard.empty() || tokens.empty()) {
        audio.clear();
        return false;
    }

    text_heard.insert(0, 1, ' ');
    text_heard += "\n" + params.bot_name + chat_symb;
    fprintf(stdout, "%s%s%s", "\033[1m", text_heard.c_str(), "\033[0m");
    fflush(stdout);

    std::vector<llama_token> embd = ::llama_tokenize(ctx_llama, text_heard, false);

    if (!params.path_session.empty()) {
        session_tokens.insert(session_tokens.end(), tokens.begin(), tokens.end());
    }

    bool done = false;
    std::string text_to_speak;

    {
        const int n_ctx = llama_n_ctx(ctx_llama);
        const int voice_id = 2;
        std::string output;
        std::string last_piece;
        const std::vector<std::string> antiprompts = { params.person + chat_symb };

        if (embd.size() > 0) {
            batch.n_tokens = embd.size();
            for (int i = 0; i < batch.n_tokens; i++) {
                batch.token[i] = embd[i];
                batch.pos[i] = n_past + i;
                batch.n_seq_id[i] = 1;
                batch.seq_id[i][0] = 0;
                batch.logits[i] = i == batch.n_tokens - 1;
            }
        }

        if (batch.n_tokens > 0) {
            if (llama_decode(ctx_llama, batch)) {
                fprintf(stderr, "%s : failed to decode\n", __func__);
                return false;
            }
            batch.n_tokens = 0;
        }

        while (!done) {
            const llama_token id = llama_sample_token(sampler, ctx_llama, n_past);

            embd_inp.push_back(id);
            n_past++;

            const std::string piece = llama_token_to_piece(ctx_llama, id);
            last_piece = piece;
            output += piece;

            if (!piece.empty()) {
                fprintf(stdout, "%s", piece.c_str());
                fflush(stdout);
            }

            bool is_eos = false;
#ifdef llama_token_eos
            if (id == llama_token_eos()) is_eos = true;
#endif
            if (is_eos) {
                done = true;
                break;
            }

            for (const auto &ap : antiprompts) {
                if (!ap.empty() && output.size() >= ap.size()) {
                    if (output.compare(output.size() - ap.size(), ap.size(), ap) == 0) {
                        done = true;
                        break;
                    }
                }
            }
            if (done) break;

            if (!output.empty()) {
                const std::string stop_seq = std::string("\n") + params.person + chat_symb;
                if (output.size() >= stop_seq.size() &&
                    output.compare(output.size() - stop_seq.size(), stop_seq.size(), stop_seq) == 0) {
                    done = true;
                    break;
                }
            }

            if (!piece.empty() && piece == "\n") {
                std::string chunk = output;
                chunk = std::regex_replace(chunk, std::regex("^[ \\t]+"), "");
                chunk = std::regex_replace(chunk, std::regex("[ \\t]+$"), "");

                if (!chunk.empty()) {
                    if (!text_to_speak.empty()) text_to_speak += " ";
                    text_to_speak += chunk;
                }

                if (!text_to_speak.empty()) {
                    speak_with_file(params.speak, text_to_speak, params.speak_file, voice_id);
                    text_to_speak.clear();
                }
            }

            if ((int)embd_inp.size() > n_ctx) {
                const int keep = n_prev;
                if ((int)embd_inp.size() > keep) {
                    std::vector<llama_token> tmp;
                    tmp.reserve(keep);
                    tmp.insert(tmp.end(), embd_inp.end() - keep, embd_inp.end());
                    embd_inp.swap(tmp);
                }
            }

            {
                batch.n_tokens = 1;
                batch.token[0] = embd_inp.back();
                batch.pos[0] = n_past - 1;
                batch.n_seq_id[0] = 1;
                batch.seq_id[0][0] = 0;
                batch.logits[0] = true;
            }

            if (llama_decode(ctx_llama, batch)) {
                fprintf(stderr, "%s : failed to decode (during sampling)\n", __func__);
                return false;
            }
            batch.n_tokens = 0;
        } // end while

        if (!text_to_speak.empty()) {
            speak_with_file(params.speak, text_to_speak, params.speak_file, voice_id);
            text_to_speak.clear();
        }

        fprintf(stdout, "\n");
        fflush(stdout);

        if (!params.path_session.empty() && need_to_save_session) {
            if (!llama_state_save_file(ctx_llama, params.path_session.c_str(), embd_inp.data(), embd_inp.size())) {
                fprintf(stderr, "%s: error: failed to save session to '%s'\n", __func__, params.path_session.c_str());
            } else {
                fprintf(stderr, "%s: saved session to '%s' (%zu tokens)\n", __func__, params.path_session.c_str(), embd_inp.size());
            }
        }
    }

    audio.clear();
    return true;
}
