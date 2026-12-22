#include <android/log.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>
#include <sampling.h>

#include "logging.h"
#include "chat.h"
#include "common.h"
#include "llama.h"

template<class T>
static std::string join(const std::vector<T> &values, const std::string &delim) {
    std::ostringstream str;
    for (size_t i = 0; i < values.size(); i++) {
        str << values[i];
        if (i < values.size() - 1) { str << delim; }
    }
    return str.str();
}

/**
 * Default llama.cpp mobile runtime configuration
 */
constexpr int   N_THREADS_MIN           = 2;
constexpr int   N_THREADS_MAX           = 4;
constexpr int   N_THREADS_HEADROOM      = 2;

constexpr int   DEFAULT_CONTEXT_SIZE    = 2048;
constexpr int   OVERFLOW_HEADROOM       = 4;
constexpr int   BATCH_SIZE              = 512;
constexpr float DEFAULT_SAMPLER_TEMP    = 0.3f;

constexpr const char *ROLE_SYSTEM       = "system";
constexpr const char *ROLE_USER         = "user";
constexpr const char *ROLE_ASSISTANT    = "assistant";
constexpr const char *QWEN3_EMPTY_THINK = "<think>\n\n</think>\n\n";

/**
 * Encapsulates all mutable state for a single llama.cpp chat session.
 * Eliminates scattered file-scope globals and guarantees idempotent cleanup.
 */
struct EngineSession {
    llama_model                 * model = nullptr;
    llama_context               * context = nullptr;
    llama_batch                   batch = {};
    bool                          batch_initialized = false;
    common_chat_templates_ptr     chat_templates;
    common_sampler              * sampler = nullptr;

    // Runtime config captured at load/prepare
    int                           n_ctx = DEFAULT_CONTEXT_SIZE;
    int                           n_gpu_layers_requested = 0;
    int                           n_gpu_layers_active = 0;
    bool                          use_q8_kv = false;
    bool                          is_qwen3 = false;
    std::string                   active_grammar;

    // Long-term conversation states
    std::vector<common_chat_msg>  chat_msgs;
    llama_tokens                  system_prompt_tokens;
    size_t                        system_msg_count = 0;
    llama_pos                     system_prompt_position = 0;
    llama_pos                     current_position = 0;

    // Short-term per-turn generation states
    int                           max_predict_tokens = 0;
    int                           generated_tokens = 0;
    bool                          assistant_committed = false;
    std::string                   cached_token_chars;
    std::ostringstream            assistant_ss;

    void reset_short_term_states() {
        max_predict_tokens = 0;
        generated_tokens = 0;
        assistant_committed = false;
        cached_token_chars.clear();
        assistant_ss.str("");
        assistant_ss.clear();
    }

    void reset_long_term_states(const bool clear_kv_cache = true) {
        chat_msgs.clear();
        system_prompt_tokens.clear();
        system_msg_count = 0;
        system_prompt_position = 0;
        current_position = 0;

        if (clear_kv_cache && context != nullptr) {
            llama_memory_clear(llama_get_memory(context), false);
        }
    }

    void free_context_resources() {
        reset_long_term_states(false);
        reset_short_term_states();
        active_grammar.clear();

        if (sampler != nullptr) {
            common_sampler_free(sampler);
            sampler = nullptr;
        }
        chat_templates.reset();
        if (batch_initialized) {
            llama_batch_free(batch);
            batch = {};
            batch_initialized = false;
        }
        if (context != nullptr) {
            llama_free(context);
            context = nullptr;
        }
    }

    void free_all_resources() {
        free_context_resources();
        if (model != nullptr) {
            llama_model_free(model);
            model = nullptr;
        }
        n_gpu_layers_requested = 0;
        n_gpu_layers_active = 0;
        is_qwen3 = false;
    }
};

static EngineSession g_session;

static int get_optimal_threads() {
    const long online_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    const int available = online_cpus > 0 ? static_cast<int>(online_cpus) : N_THREADS_MIN;
    return std::max(N_THREADS_MIN, std::min(N_THREADS_MAX, available - N_THREADS_HEADROOM));
}

static llama_context *init_context(
        llama_model *model,
        const int n_ctx,
        const bool use_q8_kv) {
    if (!model) {
        LOGe("%s: model cannot be null", __func__);
        return nullptr;
    }

    const int n_threads = get_optimal_threads();
    const int safe_ctx = std::max(256, n_ctx);
    LOGi("%s: Using %d threads, n_ctx=%d, kv=%s",
         __func__, n_threads, safe_ctx, use_q8_kv ? "Q8_0" : "F16");

    llama_context_params ctx_params = llama_context_default_params();
    const int trained_context_size = llama_model_n_ctx_train(model);
    if (safe_ctx > trained_context_size) {
        LOGw("%s: Model was trained with only %d context size! Enforcing %d...",
             __func__, trained_context_size, safe_ctx);
    }
    ctx_params.n_ctx = safe_ctx;
    ctx_params.n_batch = std::min(BATCH_SIZE, safe_ctx);
    ctx_params.n_ubatch = std::min(BATCH_SIZE, safe_ctx);
    ctx_params.n_threads = n_threads;
    ctx_params.n_threads_batch = n_threads;
    ctx_params.type_k = use_q8_kv ? GGML_TYPE_Q8_0 : GGML_TYPE_F16;
    ctx_params.type_v = use_q8_kv ? GGML_TYPE_Q8_0 : GGML_TYPE_F16;
    if (use_q8_kv) {
        // Quantized V cache requires Flash Attention support in llama.cpp
        ctx_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_ENABLED;
    }

    auto *context = llama_init_from_model(model, ctx_params);
    if (context == nullptr && use_q8_kv) {
        LOGw("%s: Q8_0 KV init failed; falling back to F16 KV cache", __func__);
        ctx_params.type_k = GGML_TYPE_F16;
        ctx_params.type_v = GGML_TYPE_F16;
        ctx_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_AUTO;
        context = llama_init_from_model(model, ctx_params);
    }
    if (context == nullptr) {
        LOGe("%s: llama_init_from_model() returned null", __func__);
    }
    return context;
}

static common_sampler *new_sampler(
        llama_model *model,
        const float temp,
        const std::string &grammar_str) {
    common_params_sampling sparams;
    sparams.temp = temp;
    if (!grammar_str.empty()) {
        sparams.grammar = common_grammar(COMMON_GRAMMAR_TYPE_USER, grammar_str);
    }
    return common_sampler_init(model, sparams);
}

static bool configure_turn_sampler(EngineSession &s, const std::string &grammar_str) {
    // Always rebuild grammar samplers per turn: common_sampler_reset() in llama_cpp only resets
    // `chain` and leaves `grmr` stuck in its terminal state from the previous turn.
    if (grammar_str.empty() && s.sampler != nullptr && s.active_grammar.empty()) {
        common_sampler_reset(s.sampler);
        return true;
    }
    if (s.sampler != nullptr) {
        common_sampler_free(s.sampler);
        s.sampler = nullptr;
    }
    // Use greedy decoding (temp=0) when grammar-constrained for deterministic tool calling
    const float temp = grammar_str.empty() ? DEFAULT_SAMPLER_TEMP : 0.0f;
    common_sampler *created = new_sampler(s.model, temp, grammar_str);
    if (!created) {
        LOGe("%s: Failed to initialize sampler (grammar len=%zu)", __func__, grammar_str.size());
        s.active_grammar.clear();
        return false;
    }
    s.sampler = created;
    s.active_grammar = grammar_str;
    return true;
}

static std::string get_backend() {
    std::vector<std::string> backends;
    for (size_t i = 0; i < ggml_backend_reg_count(); i++) {
        auto *reg = ggml_backend_reg_get(i);
        std::string name = ggml_backend_reg_name(reg);
        if (name != "CPU") {
            backends.push_back(name);
        }
    }
    return backends.empty() ? "CPU" : join(backends, ",");
}

static bool shift_context(EngineSession &s) {
    if (s.context == nullptr) {
        LOGe("%s: context is null", __func__);
        return false;
    }
    const int n_discard = (s.current_position - s.system_prompt_position) / 2;
    if (n_discard <= 0) {
        LOGe("%s: Cannot shift context (current=%d, system=%d)",
             __func__, (int) s.current_position, (int) s.system_prompt_position);
        return false;
    }
    LOGi("%s: Discarding %d tokens", __func__, n_discard);
    auto *mem = llama_get_memory(s.context);
    llama_memory_seq_rm(mem, 0, s.system_prompt_position, s.system_prompt_position + n_discard);
    llama_memory_seq_add(mem, 0, s.system_prompt_position + n_discard, s.current_position, -n_discard);
    s.current_position -= n_discard;
    LOGi("%s: Context shifting done! Current position: %d", __func__, (int) s.current_position);
    return true;
}

static std::string chat_add_and_format(EngineSession &s, const std::string &role, const std::string &content) {
    common_chat_msg new_msg;
    new_msg.role = role;
    new_msg.content = content;
    auto formatted = common_chat_format_single(
            s.chat_templates.get(), s.chat_msgs, new_msg, role == ROLE_USER, /* use_jinja */ false);
    s.chat_msgs.push_back(new_msg);
    LOGi("%s: Formatted and added %s message (%zu bytes)", __func__, role.c_str(), formatted.size());
    return formatted;
}

static void commit_assistant_turn_if_needed(EngineSession &s) {
    if (!s.assistant_committed && s.chat_templates != nullptr) {
        if (common_chat_templates_was_explicit(s.chat_templates.get())) {
            chat_add_and_format(s, ROLE_ASSISTANT, s.assistant_ss.str());
        }
        s.assistant_committed = true;
    }
}

static int decode_tokens_in_batches(
        EngineSession &s,
        const llama_tokens &tokens,
        const bool compute_last_logit = false) {
    if (s.context == nullptr || !s.batch_initialized) {
        LOGe("%s: session context/batch not initialized", __func__);
        return 1;
    }
    const int n_ctx = static_cast<int>(llama_n_ctx(s.context));
    const int max_usable_pos = n_ctx - OVERFLOW_HEADROOM;
    const int max_batch = std::min(BATCH_SIZE, n_ctx);
    LOGd("%s: Decode %d tokens starting at position %d (n_ctx=%d)",
         __func__, (int) tokens.size(), (int) s.current_position, n_ctx);

    for (int i = 0; i < (int) tokens.size(); ) {
        int cur_batch_size = std::min((int) tokens.size() - i, max_batch);

        if (s.current_position + cur_batch_size >= max_usable_pos) {
            LOGw("%s: Current batch won't fit into context! Shifting...", __func__);
            if (!shift_context(s)) {
                return 2;
            }
            const int available = max_usable_pos - static_cast<int>(s.current_position);
            if (available <= 0) {
                LOGe("%s: No context space left even after shifting", __func__);
                return 2;
            }
            cur_batch_size = std::min(cur_batch_size, available);
        }

        common_batch_clear(s.batch);
        for (int j = 0; j < cur_batch_size; j++) {
            const llama_token token_id = tokens[i + j];
            const llama_pos position = s.current_position + j;
            const bool want_logit = compute_last_logit && (i + j == (int) tokens.size() - 1);
            common_batch_add(s.batch, token_id, position, {0}, want_logit);
        }

        const int decode_result = llama_decode(s.context, s.batch);
        if (decode_result != 0) {
            LOGe("%s: llama_decode failed w/ %d", __func__, decode_result);
            return 3;
        }
        s.current_position += cur_batch_size;
        i += cur_batch_size;
    }
    return 0;
}

static bool is_valid_utf8(const char *string) {
    if (!string) { return true; }

    const auto *bytes = reinterpret_cast<const unsigned char *>(string);
    int num;

    while (*bytes != 0x00) {
        if ((*bytes & 0x80) == 0x00) {
            num = 1;
        } else if ((*bytes & 0xE0) == 0xC0) {
            num = 2;
        } else if ((*bytes & 0xF0) == 0xE0) {
            num = 3;
        } else if ((*bytes & 0xF8) == 0xF0) {
            num = 4;
        } else {
            return false;
        }

        bytes += 1;
        for (int i = 1; i < num; ++i) {
            if ((*bytes & 0xC0) != 0x80) {
                return false;
            }
            bytes += 1;
        }
    }
    return true;
}

extern "C"
JNIEXPORT void JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_init(
        JNIEnv * /*env*/,
        jobject /*unused*/,
        jstring /*nativeLibDir*/
) {
    llama_log_set(aichat_android_log_callback, nullptr);

    LOGi("========================================");
    LOGi("Initializing llama.cpp...");

    llama_backend_init();
    LOGi("Loading available static GGML backends...");
    ggml_backend_load_all();

    LOGi("llama.cpp backend initialization completed (backends=%s)", get_backend().c_str());
    LOGi("========================================");
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_load(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jmodel_path,
        jint n_gpu_layers) {
    if (jmodel_path == nullptr) {
        LOGe("%s: model path is null", __func__);
        return 1;
    }

    g_session.free_all_resources();

    const char *model_path = env->GetStringUTFChars(jmodel_path, nullptr);
    if (model_path == nullptr) {
        LOGe("%s: GetStringUTFChars failed", __func__);
        return 1;
    }
    LOGd("%s: Loading model (requested n_gpu_layers=%d) from:\n%s", __func__, (int) n_gpu_layers, model_path);

    llama_model_params model_params = llama_model_default_params();
    model_params.n_gpu_layers = std::max(0, static_cast<int>(n_gpu_layers));

    auto *model = llama_model_load_from_file(model_path, model_params);
    int active_layers = model_params.n_gpu_layers;

    // Safe runtime fallback to CPU KleidiAI if GPU layer offloading fails on device driver
    if (!model && model_params.n_gpu_layers > 0) {
        LOGw("%s: GPU offload load failed (n_gpu_layers=%d); falling back to CPU",
             __func__, model_params.n_gpu_layers);
        model_params.n_gpu_layers = 0;
        active_layers = 0;
        model = llama_model_load_from_file(model_path, model_params);
    }

    env->ReleaseStringUTFChars(jmodel_path, model_path);
    if (!model) {
        LOGe("%s: llama_model_load_from_file failed", __func__);
        return 1;
    }

    g_session.model = model;
    g_session.n_gpu_layers_requested = std::max(0, static_cast<int>(n_gpu_layers));
    g_session.n_gpu_layers_active = active_layers;

    char arch[64] = {0};
    if (llama_model_meta_val_str(model, "general.architecture", arch, sizeof(arch)) > 0) {
        g_session.is_qwen3 = (std::strcmp(arch, "qwen3") == 0 || std::strcmp(arch, "qwen35") == 0);
        LOGi("%s: Loaded architecture=%s (is_qwen3=%d, gpu_layers=%d)",
             __func__, arch, g_session.is_qwen3 ? 1 : 0, active_layers);
    }
    return 0;
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_prepare(
        JNIEnv * /*env*/,
        jobject /*unused*/,
        jint n_ctx,
        jboolean use_q8_kv) {
    if (g_session.model == nullptr) {
        LOGe("%s: model is not loaded", __func__);
        return 1;
    }

    g_session.free_context_resources();

    const int safe_ctx = n_ctx > 0 ? static_cast<int>(n_ctx) : DEFAULT_CONTEXT_SIZE;
    auto *context = init_context(g_session.model, safe_ctx, use_q8_kv == JNI_TRUE);
    if (!context) {
        return 2;
    }
    g_session.context = context;
    g_session.n_ctx = static_cast<int>(llama_n_ctx(context));
    g_session.use_q8_kv = (use_q8_kv == JNI_TRUE);

    const int batch_cap = std::min(BATCH_SIZE, g_session.n_ctx);
    g_session.batch = llama_batch_init(batch_cap, 0, 1);
    g_session.batch_initialized = true;

    g_session.chat_templates = common_chat_templates_init(g_session.model, "");
    if (!g_session.chat_templates) {
        LOGe("%s: common_chat_templates_init() failed", __func__);
        g_session.free_context_resources();
        return 3;
    }

    g_session.sampler = new_sampler(g_session.model, DEFAULT_SAMPLER_TEMP, "");
    if (!g_session.sampler) {
        LOGe("%s: new_sampler() failed", __func__);
        g_session.free_context_resources();
        return 4;
    }
    g_session.active_grammar.clear();
    return 0;
}

extern "C"
JNIEXPORT jstring JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_systemInfo(JNIEnv *env, jobject /*unused*/) {
    return env->NewStringUTF(llama_print_system_info());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_backendInfo(JNIEnv *env, jobject /*unused*/) {
    std::ostringstream ss;
    ss << "backend=" << get_backend()
       << ", gpu_layers_req=" << g_session.n_gpu_layers_requested
       << ", gpu_layers_active=" << g_session.n_gpu_layers_active
       << ", n_ctx=" << g_session.n_ctx
       << ", kv=" << (g_session.use_q8_kv ? "Q8_0" : "F16")
       << ", is_qwen3=" << (g_session.is_qwen3 ? "true" : "false");
    return env->NewStringUTF(ss.str().c_str());
}

extern "C"
JNIEXPORT jstring JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_benchModel(
        JNIEnv *env, jobject /*unused*/, jint pp, jint tg, jint pl, jint nr) {
    if (g_session.model == nullptr) {
        return env->NewStringUTF("Model not loaded! Bench aborted.");
    }
    if (pp <= 0 || tg < 0 || pl <= 0 || nr <= 0) {
        return env->NewStringUTF("Invalid benchmark parameters! Expected pp>0, tg>=0, pl>0, nr>0.");
    }

    const int bench_n_ctx = std::max(BATCH_SIZE, pp + tg + 16);
    auto *context = init_context(g_session.model, bench_n_ctx, g_session.use_q8_kv);
    if (!context) {
        const auto *const err_msg = "Fail to init_context! Bench aborted.";
        LOGe("%s", err_msg);
        return env->NewStringUTF(err_msg);
    }

    llama_batch local_batch = llama_batch_init(std::max(BATCH_SIZE, pl), 0, 1);

    double pp_avg = 0.0;
    double tg_avg = 0.0;
    double pp_sum_sq = 0.0;
    double tg_sum_sq = 0.0;

    bool failed = false;
    for (int nri = 0; nri < nr; nri++) {
        llama_memory_clear(llama_get_memory(context), false);

        const auto t_pp_start = ggml_time_us();
        for (int offset = 0; offset < pp; offset += BATCH_SIZE) {
            const int chunk = std::min(BATCH_SIZE, pp - offset);
            common_batch_clear(local_batch);
            for (int i = 0; i < chunk; i++) {
                const bool want_logit = (offset + i == pp - 1);
                common_batch_add(local_batch, 0, offset + i, {0}, want_logit);
            }
            if (llama_decode(context, local_batch) != 0) {
                LOGe("llama_decode() failed during prompt processing");
                failed = true;
                break;
            }
        }
        const auto t_pp_end = ggml_time_us();
        if (failed) { break; }

        llama_memory_clear(llama_get_memory(context), false);

        const auto t_tg_start = ggml_time_us();
        for (int i = 0; i < tg; i++) {
            common_batch_clear(local_batch);
            for (int j = 0; j < pl; j++) {
                common_batch_add(local_batch, 0, i, {j}, true);
            }
            if (llama_decode(context, local_batch) != 0) {
                LOGe("llama_decode() failed during text generation");
                failed = true;
                break;
            }
        }
        const auto t_tg_end = ggml_time_us();
        if (failed) { break; }

        const double t_pp = double(t_pp_end - t_pp_start) / 1000000.0;
        const double t_tg = double(t_tg_end - t_tg_start) / 1000000.0;

        const double speed_pp = (t_pp > 0.0) ? (double(pp) / t_pp) : 0.0;
        const double speed_tg = (tg > 0 && t_tg > 0.0) ? (double(pl * tg) / t_tg) : 0.0;

        pp_avg += speed_pp;
        tg_avg += speed_tg;
        pp_sum_sq += speed_pp * speed_pp;
        tg_sum_sq += speed_tg * speed_tg;
    }

    llama_batch_free(local_batch);
    llama_free(context);

    if (failed) {
        return env->NewStringUTF("Benchmark aborted due to llama_decode() failure.");
    }

    pp_avg /= double(nr);
    tg_avg /= double(nr);

    double pp_std = 0.0;
    double tg_std = 0.0;
    if (nr > 1) {
        const double pp_var = std::max(0.0, (pp_sum_sq - double(nr) * pp_avg * pp_avg) / double(nr - 1));
        const double tg_var = std::max(0.0, (tg_sum_sq - double(nr) * tg_avg * tg_avg) / double(nr - 1));
        pp_std = std::sqrt(pp_var);
        tg_std = std::sqrt(tg_var);
    }

    char model_desc[128];
    llama_model_desc(g_session.model, model_desc, sizeof(model_desc));

    const auto model_size = double(llama_model_size(g_session.model)) / 1024.0 / 1024.0 / 1024.0;
    const auto model_n_params = double(llama_model_n_params(g_session.model)) / 1e9;

    const auto backend = get_backend();
    std::stringstream result;
    result << std::setprecision(3);
    result << "| model | size | params | backend | test | t/s |\n";
    result << "| --- | --- | --- | --- | --- | --- |\n";
    result << "| " << model_desc << " | " << model_size << "GiB | " << model_n_params << "B | "
           << backend << " | pp " << pp << " | " << pp_avg << " ± " << pp_std << " |\n";
    result << "| " << model_desc << " | " << model_size << "GiB | " << model_n_params << "B | "
           << backend << " | tg " << tg << " | " << tg_avg << " ± " << tg_std << " |\n";
    return env->NewStringUTF(result.str().c_str());
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_processSystemPrompt(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jsystem_prompt
) {
    if (g_session.model == nullptr || g_session.context == nullptr ||
        g_session.chat_templates == nullptr || !g_session.batch_initialized ||
        jsystem_prompt == nullptr) {
        LOGe("%s: session not ready or prompt is null", __func__);
        return 1;
    }

    g_session.reset_long_term_states();
    g_session.reset_short_term_states();

    const char *system_prompt = env->GetStringUTFChars(jsystem_prompt, nullptr);
    if (system_prompt == nullptr) {
        return 1;
    }
    std::string formatted_system_prompt(system_prompt);

    const bool has_chat_template = common_chat_templates_was_explicit(g_session.chat_templates.get());
    if (has_chat_template) {
        formatted_system_prompt = chat_add_and_format(g_session, ROLE_SYSTEM, system_prompt);
    }
    env->ReleaseStringUTFChars(jsystem_prompt, system_prompt);

    const auto system_tokens = common_tokenize(
            g_session.context, formatted_system_prompt, has_chat_template, has_chat_template);
    if (system_tokens.empty()) {
        LOGw("%s: System prompt tokenized to 0 tokens", __func__);
        return 0;
    }

    const int n_ctx = static_cast<int>(llama_n_ctx(g_session.context));
    const int max_tokens = n_ctx - OVERFLOW_HEADROOM;
    if ((int) system_tokens.size() > max_tokens) {
        LOGe("%s: System prompt too long for context! %d tokens, max: %d",
             __func__, (int) system_tokens.size(), max_tokens);
        return 1;
    }

    if (decode_tokens_in_batches(g_session, system_tokens, false) != 0) {
        LOGe("%s: decode_tokens_in_batches() failed!", __func__);
        return 2;
    }

    g_session.system_prompt_tokens = system_tokens;
    g_session.system_msg_count = g_session.chat_msgs.size();
    g_session.system_prompt_position = g_session.current_position;
    return 0;
}

extern "C"
JNIEXPORT jboolean JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_saveKvSnapshot(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jfile_path) {
    if (g_session.context == nullptr || jfile_path == nullptr || g_session.system_prompt_tokens.empty()) {
        return JNI_FALSE;
    }
    const char *file_path = env->GetStringUTFChars(jfile_path, nullptr);
    if (file_path == nullptr) {
        return JNI_FALSE;
    }
    const size_t saved = llama_state_seq_save_file(
            g_session.context,
            file_path,
            0,
            g_session.system_prompt_tokens.data(),
            g_session.system_prompt_tokens.size());
    env->ReleaseStringUTFChars(jfile_path, file_path);
    LOGi("%s: Saved KV snapshot (%zu bytes, %zu tokens)",
         __func__, saved, g_session.system_prompt_tokens.size());
    return saved > 0 ? JNI_TRUE : JNI_FALSE;
}

extern "C"
JNIEXPORT jboolean JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_loadKvSnapshot(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jfile_path,
        jstring jsystem_prompt) {
    if (g_session.context == nullptr || g_session.chat_templates == nullptr ||
        jfile_path == nullptr || jsystem_prompt == nullptr) {
        return JNI_FALSE;
    }

    const char *file_path = env->GetStringUTFChars(jfile_path, nullptr);
    if (file_path == nullptr) {
        return JNI_FALSE;
    }

    const size_t capacity = static_cast<size_t>(std::max(1, g_session.n_ctx));
    llama_tokens loaded_tokens(capacity);
    size_t n_loaded = 0;

    g_session.reset_long_term_states(true);
    g_session.reset_short_term_states();

    const size_t bytes_read = llama_state_seq_load_file(
            g_session.context,
            file_path,
            0,
            loaded_tokens.data(),
            loaded_tokens.size(),
            &n_loaded);
    env->ReleaseStringUTFChars(jfile_path, file_path);

    if (bytes_read == 0 || n_loaded == 0) {
        LOGw("%s: Failed to load KV snapshot (bytes=%zu, tokens=%zu)", __func__, bytes_read, n_loaded);
        g_session.reset_long_term_states(true);
        return JNI_FALSE;
    }

    loaded_tokens.resize(n_loaded);
    g_session.system_prompt_tokens = std::move(loaded_tokens);
    g_session.system_prompt_position = static_cast<llama_pos>(n_loaded);
    g_session.current_position = static_cast<llama_pos>(n_loaded);

    // Restore chat_msgs system entry so turn-1 formatting matches cold evaluation exactly
    const char *system_prompt = env->GetStringUTFChars(jsystem_prompt, nullptr);
    if (system_prompt != nullptr) {
        if (common_chat_templates_was_explicit(g_session.chat_templates.get())) {
            common_chat_msg sys_msg;
            sys_msg.role = ROLE_SYSTEM;
            sys_msg.content = system_prompt;
            g_session.chat_msgs.push_back(std::move(sys_msg));
        }
        env->ReleaseStringUTFChars(jsystem_prompt, system_prompt);
    }
    g_session.system_msg_count = g_session.chat_msgs.size();

    LOGi("%s: Loaded KV snapshot (%zu bytes, %zu tokens)", __func__, bytes_read, n_loaded);
    return JNI_TRUE;
}

extern "C"
JNIEXPORT jboolean JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_resetToSystemPrefix(
        JNIEnv * /*env*/,
        jobject /*unused*/) {
    if (g_session.context == nullptr || g_session.system_prompt_position <= 0) {
        return JNI_FALSE;
    }
    llama_memory_seq_rm(llama_get_memory(g_session.context), 0, g_session.system_prompt_position, -1);
    if (g_session.chat_msgs.size() > g_session.system_msg_count) {
        g_session.chat_msgs.resize(g_session.system_msg_count);
    }
    g_session.current_position = g_session.system_prompt_position;
    g_session.reset_short_term_states();
    return JNI_TRUE;
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_processUserPrompt(
        JNIEnv *env,
        jobject /*unused*/,
        jstring juser_prompt,
        jint n_predict,
        jstring jgrammar,
        jboolean jdisable_thinking
) {
    if (g_session.model == nullptr || g_session.context == nullptr ||
        g_session.chat_templates == nullptr || !g_session.batch_initialized ||
        juser_prompt == nullptr) {
        LOGe("%s: session not ready or prompt is null", __func__);
        return 1;
    }

    g_session.reset_short_term_states();

    std::string grammar_str;
    if (jgrammar != nullptr) {
        const char *g = env->GetStringUTFChars(jgrammar, nullptr);
        if (g != nullptr) {
            grammar_str.assign(g);
            env->ReleaseStringUTFChars(jgrammar, g);
        }
    }
    if (!configure_turn_sampler(g_session, grammar_str)) {
        return 3;
    }

    const char *user_prompt = env->GetStringUTFChars(juser_prompt, nullptr);
    if (user_prompt == nullptr) {
        return 1;
    }
    std::string formatted_user_prompt(user_prompt);

    const bool has_chat_template = common_chat_templates_was_explicit(g_session.chat_templates.get());
    if (has_chat_template) {
        formatted_user_prompt = chat_add_and_format(g_session, ROLE_USER, user_prompt);
    }
    env->ReleaseStringUTFChars(juser_prompt, user_prompt);

    // Suppress Qwen3 thinking blocks for low-latency tool calling & grounded RAG answers
    if (jdisable_thinking == JNI_TRUE && g_session.is_qwen3) {
        formatted_user_prompt += QWEN3_EMPTY_THINK;
    }

    auto user_tokens = common_tokenize(
            g_session.context, formatted_user_prompt, has_chat_template, has_chat_template);
    if (user_tokens.empty()) {
        LOGe("%s: User prompt tokenized to 0 tokens", __func__);
        return 1;
    }

    const int n_ctx = static_cast<int>(llama_n_ctx(g_session.context));
    const int max_usable = n_ctx - OVERFLOW_HEADROOM;
    const int max_prompt_tokens = max_usable - std::min(static_cast<int>(g_session.system_prompt_position), max_usable - 1);
    if (max_prompt_tokens <= 0) {
        LOGe("%s: No context capacity available for user prompt (n_ctx=%d, system=%d)",
             __func__, n_ctx, (int) g_session.system_prompt_position);
        return 1;
    }
    if ((int) user_tokens.size() > max_prompt_tokens) {
        const int skipped_tokens = (int) user_tokens.size() - max_prompt_tokens;
        user_tokens.resize(max_prompt_tokens);
        LOGw("%s: User prompt too long! Truncated %d tokens (kept %d).",
             __func__, skipped_tokens, (int) user_tokens.size());
    }

    if (decode_tokens_in_batches(g_session, user_tokens, true) != 0) {
        LOGe("%s: decode_tokens_in_batches() failed!", __func__);
        return 2;
    }

    g_session.max_predict_tokens = std::max(0, static_cast<int>(n_predict));
    g_session.generated_tokens = 0;
    g_session.assistant_committed = false;
    return 0;
}

extern "C"
JNIEXPORT jstring JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_generateNextToken(
        JNIEnv *env,
        jobject /*unused*/
) {
    if (g_session.model == nullptr || g_session.context == nullptr ||
        g_session.sampler == nullptr || !g_session.batch_initialized) {
        LOGe("%s: session not ready", __func__);
        return nullptr;
    }

    if (g_session.generated_tokens >= g_session.max_predict_tokens) {
        LOGi("%s: STOP: reached max_predict_tokens=%d", __func__, g_session.max_predict_tokens);
        commit_assistant_turn_if_needed(g_session);
        return nullptr;
    }

    const int n_ctx = static_cast<int>(llama_n_ctx(g_session.context));
    if (g_session.current_position >= n_ctx - OVERFLOW_HEADROOM) {
        LOGw("%s: Context full! Shifting...", __func__);
        if (!shift_context(g_session)) {
            commit_assistant_turn_if_needed(g_session);
            return nullptr;
        }
    }

    const auto new_token_id = common_sampler_sample(g_session.sampler, g_session.context, -1);
    common_sampler_accept(g_session.sampler, new_token_id, true);

    common_batch_clear(g_session.batch);
    common_batch_add(g_session.batch, new_token_id, g_session.current_position, {0}, true);
    if (llama_decode(g_session.context, g_session.batch) != 0) {
        LOGe("%s: llama_decode() failed for generated token", __func__);
        commit_assistant_turn_if_needed(g_session);
        return nullptr;
    }

    g_session.current_position++;
    g_session.generated_tokens++;

    if (llama_vocab_is_eog(llama_model_get_vocab(g_session.model), new_token_id)) {
        LOGd("id: %d, IS EOG! STOP.", new_token_id);
        commit_assistant_turn_if_needed(g_session);
        return nullptr;
    }

    auto new_token_chars = common_token_to_piece(g_session.context, new_token_id);
    g_session.cached_token_chars += new_token_chars;

    jstring result = nullptr;
    if (is_valid_utf8(g_session.cached_token_chars.c_str())) {
        result = env->NewStringUTF(g_session.cached_token_chars.c_str());
        g_session.assistant_ss << g_session.cached_token_chars;
        g_session.cached_token_chars.clear();
    } else {
        result = env->NewStringUTF("");
    }
    return result;
}

extern "C"
JNIEXPORT void JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_unload(JNIEnv * /*unused*/, jobject /*unused*/) {
    g_session.free_all_resources();
}

extern "C"
JNIEXPORT void JNICALL
Java_com_arm_aichat_internal_InferenceEngineImpl_shutdown(JNIEnv *, jobject /*unused*/) {
    g_session.free_all_resources();
    llama_backend_free();
}
