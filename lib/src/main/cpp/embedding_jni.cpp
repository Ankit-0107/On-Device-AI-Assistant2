#include <android/log.h>
#include <jni.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "common.h"
#include "llama.h"
#include "logging.h"

/**
 * Isolated embedding session (separate from ai_chat.cpp's chat session)
 * supporting Matryoshka truncation + L2 normalization for on-device RAG.
 */
struct EmbeddingSession {
    llama_model   * model = nullptr;
    llama_context * context = nullptr;
    int             n_ctx = 512;
    int             n_embd = 0;

    void free_all() {
        if (context != nullptr) {
            llama_free(context);
            context = nullptr;
        }
        if (model != nullptr) {
            llama_model_free(model);
            model = nullptr;
        }
        n_embd = 0;
    }
};

static EmbeddingSession g_embed_session;

static void l2_normalize(std::vector<float> &vec) {
    double sum_sq = 0.0;
    for (float v : vec) {
        sum_sq += double(v) * double(v);
    }
    const double norm = std::sqrt(sum_sq);
    if (norm > 1e-12) {
        const float inv = static_cast<float>(1.0 / norm);
        for (float &v : vec) {
            v *= inv;
        }
    }
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_EmbeddingEngine_nativeLoad(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jmodel_path,
        jint n_ctx,
        jint n_threads
) {
    if (jmodel_path == nullptr) {
        LOGe("embed: model path is null");
        return 1;
    }

    g_embed_session.free_all();

    // Ensure backend is initialized even if EmbeddingEngine is used before InferenceEngineImpl
    llama_backend_init();

    const char *model_path = env->GetStringUTFChars(jmodel_path, nullptr);
    if (model_path == nullptr) {
        return 1;
    }

    llama_model_params mparams = llama_model_default_params();
    mparams.n_gpu_layers = 0; // CPU-only keeps OpenCL/VRAM free for the chat LLM
    auto *model = llama_model_load_from_file(model_path, mparams);
    env->ReleaseStringUTFChars(jmodel_path, model_path);

    if (!model) {
        LOGe("embed: failed to load embedding model");
        return 2;
    }

    const int safe_ctx = std::max(64, static_cast<int>(n_ctx));
    const int safe_threads = std::max(1, std::min(4, static_cast<int>(n_threads)));

    llama_context_params cparams = llama_context_default_params();
    cparams.n_ctx = safe_ctx;
    cparams.n_batch = safe_ctx;
    cparams.n_ubatch = safe_ctx;
    cparams.n_threads = safe_threads;
    cparams.n_threads_batch = safe_threads;
    cparams.embeddings = true;
    cparams.pooling_type = LLAMA_POOLING_TYPE_UNSPECIFIED; // honor GGUF metadata (MEAN for EmbeddingGemma)

    auto *ctx = llama_init_from_model(model, cparams);
    if (!ctx) {
        LOGe("embed: failed to create embedding context");
        llama_model_free(model);
        return 3;
    }

    g_embed_session.model = model;
    g_embed_session.context = ctx;
    g_embed_session.n_ctx = safe_ctx;
    g_embed_session.n_embd = llama_model_n_embd(model);

    LOGi("embed: loaded model (n_embd=%d, n_ctx=%d, pooling=%d, threads=%d)",
         g_embed_session.n_embd, safe_ctx, (int) llama_pooling_type(ctx), safe_threads);
    return 0;
}

extern "C"
JNIEXPORT jint JNICALL
Java_com_arm_aichat_EmbeddingEngine_nativeGetDim(JNIEnv * /*env*/, jobject /*unused*/) {
    return g_embed_session.n_embd;
}

extern "C"
JNIEXPORT jfloatArray JNICALL
Java_com_arm_aichat_EmbeddingEngine_nativeEmbed(
        JNIEnv *env,
        jobject /*unused*/,
        jstring jtext,
        jint target_dim
) {
    if (g_embed_session.model == nullptr || g_embed_session.context == nullptr || jtext == nullptr) {
        LOGe("embed: session not ready or text is null");
        return nullptr;
    }

    const char *text = env->GetStringUTFChars(jtext, nullptr);
    if (text == nullptr) {
        return nullptr;
    }
    std::string input(text);
    env->ReleaseStringUTFChars(jtext, text);

    auto tokens = common_tokenize(g_embed_session.context, input, true, false);
    if (tokens.empty()) {
        LOGe("embed: tokenized to 0 tokens");
        return nullptr;
    }
    if ((int) tokens.size() > g_embed_session.n_ctx) {
        tokens.resize(g_embed_session.n_ctx);
    }

    llama_memory_clear(llama_get_memory(g_embed_session.context), false);

    llama_batch batch = llama_batch_init((int) tokens.size(), 0, 1);
    for (int i = 0; i < (int) tokens.size(); i++) {
        // Request embeddings output for all tokens when pooling is enabled, or last token if NONE
        common_batch_add(batch, tokens[i], i, {0}, true);
    }

    const int rc = llama_decode(g_embed_session.context, batch);
    llama_batch_free(batch);
    if (rc != 0) {
        LOGe("embed: llama_decode failed w/ %d", rc);
        return nullptr;
    }

    const enum llama_pooling_type pooling = llama_pooling_type(g_embed_session.context);
    const float *raw = (pooling == LLAMA_POOLING_TYPE_NONE)
            ? llama_get_embeddings_ith(g_embed_session.context, (int) tokens.size() - 1)
            : llama_get_embeddings_seq(g_embed_session.context, 0);

    if (raw == nullptr) {
        LOGe("embed: failed to retrieve embedding pointer (pooling=%d)", (int) pooling);
        return nullptr;
    }

    const int full_dim = g_embed_session.n_embd;
    const int out_dim = (target_dim > 0 && target_dim < full_dim) ? static_cast<int>(target_dim) : full_dim;

    // Matryoshka rule: truncate FIRST, then L2-normalize.
    std::vector<float> vec(raw, raw + out_dim);
    l2_normalize(vec);

    jfloatArray result = env->NewFloatArray(out_dim);
    if (result == nullptr) {
        return nullptr;
    }
    env->SetFloatArrayRegion(result, 0, out_dim, vec.data());
    return result;
}

extern "C"
JNIEXPORT void JNICALL
Java_com_arm_aichat_EmbeddingEngine_nativeUnload(JNIEnv * /*env*/, jobject /*unused*/) {
    g_embed_session.free_all();
}
