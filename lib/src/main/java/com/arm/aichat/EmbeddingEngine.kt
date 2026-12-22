package com.arm.aichat

import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.withContext
import java.io.File
import java.io.IOException

/**
 * Standalone native wrapper for local GGUF embedding models (e.g., EmbeddingGemma-300M).
 * Keeps its own llama.cpp model/context separate from the chat LLM session so callers can
 * schedule indexing sequentially and unload cleanly under 8 GB mobile RAM pressure.
 */
class EmbeddingEngine {

    companion object {
        private const val TAG = "EmbeddingEngine"
        const val DEFAULT_CONTEXT_SIZE = 512
        const val DEFAULT_MRL_DIM = 256
    }

    private external fun nativeLoad(modelPath: String, nCtx: Int, nThreads: Int): Int
    private external fun nativeEmbed(text: String, targetDim: Int): FloatArray?
    private external fun nativeGetDim(): Int
    private external fun nativeUnload()

    @OptIn(ExperimentalCoroutinesApi::class)
    private val embedDispatcher = Dispatchers.IO.limitedParallelism(1)

    @Volatile
    private var loaded: Boolean = false

    val isLoaded: Boolean get() = loaded

    init {
        try {
            System.loadLibrary("ai-chat")
        } catch (e: UnsatisfiedLinkError) {
            Log.e(TAG, "Failed to load native library ai-chat", e)
            throw e
        }
    }

    suspend fun loadModel(
        pathToModel: String,
        contextSize: Int = DEFAULT_CONTEXT_SIZE,
        nThreads: Int = 4
    ) = withContext(embedDispatcher) {
        val file = File(pathToModel)
        require(file.exists() && file.isFile && file.canRead()) {
            "Embedding model file not readable: $pathToModel"
        }
        val rc = nativeLoad(pathToModel, contextSize, nThreads)
        if (rc != 0) {
            loaded = false
            throw IOException("Failed to load embedding model (code=$rc): $pathToModel")
        }
        loaded = true
        Log.i(TAG, "Embedding model loaded (full dim=${nativeGetDim()}, nCtx=$contextSize)")
    }

    /**
     * Computes a Matryoshka-truncated (when targetDim < full dim) and L2-normalized embedding vector.
     */
    suspend fun embed(
        text: String,
        targetDim: Int = DEFAULT_MRL_DIM
    ): FloatArray = withContext(embedDispatcher) {
        check(loaded) { "Embedding model is not loaded!" }
        require(text.isNotBlank()) { "Cannot embed blank text" }
        nativeEmbed(text, targetDim)
            ?: throw IOException("Failed to compute embedding for input (${text.length} chars)")
    }

    suspend fun getFullDimension(): Int = withContext(embedDispatcher) {
        if (!loaded) 0 else nativeGetDim()
    }

    suspend fun unload() = withContext(embedDispatcher) {
        nativeUnload()
        loaded = false
        Log.i(TAG, "Embedding model unloaded")
    }
}
