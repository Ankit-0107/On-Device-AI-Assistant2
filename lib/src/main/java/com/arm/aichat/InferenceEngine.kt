package com.arm.aichat

import com.arm.aichat.InferenceEngine.State
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.StateFlow

/**
 * Interface defining the core LLM inference operations.
 */
interface InferenceEngine {
    /**
     * Current state of the inference engine
     */
    val state: StateFlow<State>

    /**
     * Load a model from the given path with mobile-safe runtime parameters.
     *
     * @throws UnsupportedArchitectureException if model architecture not supported
     */
    suspend fun loadModel(
        pathToModel: String,
        contextSize: Int = DEFAULT_CONTEXT_SIZE,
        nGpuLayers: Int = 0,
        useQuantizedKv: Boolean = false
    )

    /**
     * Sends a system prompt to the loaded model.
     */
    suspend fun setSystemPrompt(systemPrompt: String)

    /**
     * Sends a user prompt to the loaded model and returns a Flow of generated tokens.
     *
     * @param grammar Optional GBNF grammar string enforced via llama.cpp fast check-first sampler.
     * @param disableThinking Suppresses Qwen3 `<think>...</think>` blocks for low-latency tool/RAG calls.
     */
    fun sendUserPrompt(
        message: String,
        predictLength: Int = DEFAULT_PREDICT_LENGTH,
        grammar: String? = null,
        disableThinking: Boolean = false
    ): Flow<String>

    /**
     * Saves the evaluated system-prompt KV-cache prefix and sidecar metadata for instant warm startup.
     */
    suspend fun saveSystemPromptSnapshot(filePath: String, systemPromptHash: String): Boolean

    /**
     * Restores a previously saved system-prompt KV-cache prefix if metadata matches the active model/config.
     */
    suspend fun loadSystemPromptSnapshot(
        filePath: String,
        systemPrompt: String,
        systemPromptHash: String
    ): Boolean

    /**
     * Clears turns appended after the system prompt without re-evaluating the system prefix.
     */
    suspend fun resetToSystemPrompt(): Boolean

    /**
     * Returns active GGML backend and runtime context summary.
     */
    suspend fun activeBackendInfo(): String

    /**
     * Runs a benchmark with the specified parameters.
     */
    suspend fun bench(pp: Int, tg: Int, pl: Int, nr: Int = 1): String

    /**
     * Unloads the currently loaded model.
     */
    fun cleanUp()

    /**
     * Cleans up resources when the engine is no longer needed.
     */
    fun destroy()

    /**
     * States of the inference engine
     */
    sealed class State {
        object Uninitialized : State()
        object Initializing : State()
        object Initialized : State()

        object LoadingModel : State()
        object UnloadingModel : State()
        object ModelReady : State()

        object Benchmarking : State()
        object ProcessingSystemPrompt : State()
        object ProcessingUserPrompt : State()

        object Generating : State()

        data class Error(val exception: Exception) : State()
    }

    companion object {
        // Right-sized for 8 GB phones (previous 8192 caused 901 MiB ZRAM swap on Qwen3-1.7B).
        const val DEFAULT_CONTEXT_SIZE = 2048
        const val DEFAULT_PREDICT_LENGTH = 512
    }
}

val State.isUninterruptible
    get() = this is State.Initializing ||
        this is State.LoadingModel ||
        this is State.UnloadingModel ||
        this is State.Benchmarking ||
        this is State.ProcessingSystemPrompt ||
        this is State.ProcessingUserPrompt

val State.isModelLoaded: Boolean
    get() = this is State.ModelReady ||
        this is State.Benchmarking ||
        this is State.ProcessingSystemPrompt ||
        this is State.ProcessingUserPrompt ||
        this is State.Generating

class UnsupportedArchitectureException : Exception()
