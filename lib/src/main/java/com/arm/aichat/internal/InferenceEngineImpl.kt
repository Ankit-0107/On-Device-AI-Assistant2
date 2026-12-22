package com.arm.aichat.internal

import android.content.Context
import android.system.Os
import android.util.Log
import com.arm.aichat.InferenceEngine
import com.arm.aichat.UnsupportedArchitectureException
import dalvik.annotation.optimization.FastNative
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import java.io.File
import java.io.IOException

internal class InferenceEngineImpl private constructor(
    private val nativeLibDir: String,
    private val clCacheDir: String
) : InferenceEngine {

    companion object {
        private val TAG = InferenceEngineImpl::class.java.simpleName

        @Volatile
        private var instance: InferenceEngine? = null

        internal fun getInstance(context: Context) =
            instance ?: synchronized(this) {
                val nativeLibDir = context.applicationInfo.nativeLibraryDir
                require(nativeLibDir.isNotBlank()) { "Expected a valid native library path!" }
                val clCacheDir = File(context.cacheDir, "cl-cache").apply { mkdirs() }.absolutePath

                try {
                    Log.i(TAG, "Instantiating InferenceEngineImpl...")
                    InferenceEngineImpl(nativeLibDir, clCacheDir).also { instance = it }
                } catch (e: UnsatisfiedLinkError) {
                    Log.e(TAG, "Failed to load native library from $nativeLibDir", e)
                    throw e
                }
            }
    }

    @FastNative
    private external fun init(nativeLibDir: String)

    @FastNative
    private external fun load(modelPath: String, nGpuLayers: Int): Int

    @FastNative
    private external fun prepare(nCtx: Int, useQ8Kv: Boolean): Int

    @FastNative
    private external fun systemInfo(): String

    @FastNative
    private external fun backendInfo(): String

    @FastNative
    private external fun benchModel(pp: Int, tg: Int, pl: Int, nr: Int): String

    @FastNative
    private external fun processSystemPrompt(systemPrompt: String): Int

    @FastNative
    private external fun saveKvSnapshot(filePath: String): Boolean

    @FastNative
    private external fun loadKvSnapshot(filePath: String, systemPrompt: String): Boolean

    @FastNative
    private external fun resetToSystemPrefix(): Boolean

    @FastNative
    private external fun processUserPrompt(
        userPrompt: String,
        predictLength: Int,
        grammar: String?,
        disableThinking: Boolean
    ): Int

    @FastNative
    private external fun generateNextToken(): String?

    @FastNative
    private external fun unload()

    @FastNative
    private external fun shutdown()

    private val _state =
        MutableStateFlow<InferenceEngine.State>(InferenceEngine.State.Uninitialized)
    override val state: StateFlow<InferenceEngine.State> = _state.asStateFlow()

    private var _readyForSystemPrompt = false
    private var _activeModelPath: String = ""
    private var _activeModelSize: Long = 0L
    private var _activeContextSize: Int = InferenceEngine.DEFAULT_CONTEXT_SIZE
    private var _activeQuantizedKv: Boolean = false

    @Volatile
    private var _cancelGeneration = false

    @OptIn(ExperimentalCoroutinesApi::class)
    private val llamaDispatcher = Dispatchers.IO.limitedParallelism(1)
    private val llamaScope = CoroutineScope(llamaDispatcher + SupervisorJob())

    init {
        llamaScope.launch {
            try {
                check(_state.value is InferenceEngine.State.Uninitialized) {
                    "Cannot load native library in ${_state.value.javaClass.simpleName}!"
                }
                _state.value = InferenceEngine.State.Initializing
                Log.i(TAG, "Loading native library...")
                try {
                    Os.setenv("GGML_OPENCL_KERNEL_CACHE_DIR", clCacheDir, true)
                } catch (e: Exception) {
                    Log.w(TAG, "Could not set GGML_OPENCL_KERNEL_CACHE_DIR", e)
                }
                System.loadLibrary("ai-chat")
                init(nativeLibDir)
                _state.value = InferenceEngine.State.Initialized
                Log.i(TAG, "Native library loaded! System info:\n${systemInfo()}")
            } catch (e: Exception) {
                Log.e(TAG, "Failed to load native library", e)
                throw e
            }
        }
    }

    override suspend fun loadModel(
        pathToModel: String,
        contextSize: Int,
        nGpuLayers: Int,
        useQuantizedKv: Boolean
    ): Unit = withContext(llamaDispatcher) {
        check(_state.value is InferenceEngine.State.Initialized) {
            "Cannot load model in ${_state.value.javaClass.simpleName}!"
        }

        try {
            val file = File(pathToModel).also {
                require(it.exists()) { "File not found" }
                require(it.isFile) { "Not a valid file" }
                require(it.canRead()) { "Cannot read file" }
            }

            Log.i(TAG, "Loading model (nCtx=$contextSize, gpuLayers=$nGpuLayers, q8Kv=$useQuantizedKv): $pathToModel")
            _readyForSystemPrompt = false
            _state.value = InferenceEngine.State.LoadingModel
            if (load(pathToModel, nGpuLayers) != 0) throw UnsupportedArchitectureException()
            if (prepare(contextSize, useQuantizedKv) != 0) throw IOException("Failed to prepare resources")

            _activeModelPath = pathToModel
            _activeModelSize = file.length()
            _activeContextSize = contextSize
            _activeQuantizedKv = useQuantizedKv
            _readyForSystemPrompt = true
            _cancelGeneration = false
            _state.value = InferenceEngine.State.ModelReady
            Log.i(TAG, "Model loaded! ${backendInfo()}")
            Unit
        } catch (e: Exception) {
            Log.e(TAG, (e.message ?: "Error loading model") + "\n" + pathToModel, e)
            _state.value = InferenceEngine.State.Error(e)
            throw e
        }
    }

    override suspend fun setSystemPrompt(systemPrompt: String) =
        withContext(llamaDispatcher) {
            require(systemPrompt.isNotBlank()) { "Cannot process empty system prompt!" }
            check(_readyForSystemPrompt) { "System prompt must be set ** RIGHT AFTER ** model loaded!" }
            check(_state.value is InferenceEngine.State.ModelReady) {
                "Cannot process system prompt in ${_state.value.javaClass.simpleName}!"
            }

            _readyForSystemPrompt = false
            _state.value = InferenceEngine.State.ProcessingSystemPrompt
            val result = processSystemPrompt(systemPrompt)
            if (result != 0) {
                val err = RuntimeException("Failed to process system prompt: $result")
                _state.value = InferenceEngine.State.Error(err)
                throw err
            }
            Log.i(TAG, "System prompt processed! Awaiting user prompt...")
            _state.value = InferenceEngine.State.ModelReady
        }

    override suspend fun saveSystemPromptSnapshot(
        filePath: String,
        systemPromptHash: String
    ): Boolean = withContext(llamaDispatcher) {
        if (_state.value !is InferenceEngine.State.ModelReady) return@withContext false
        val ok = saveKvSnapshot(filePath)
        if (ok) {
            File("$filePath.meta").writeText(snapshotMetaKey(systemPromptHash))
        }
        ok
    }

    override suspend fun loadSystemPromptSnapshot(
        filePath: String,
        systemPrompt: String,
        systemPromptHash: String
    ): Boolean = withContext(llamaDispatcher) {
        if (_state.value !is InferenceEngine.State.ModelReady) return@withContext false
        val snapFile = File(filePath)
        val metaFile = File("$filePath.meta")
        if (!snapFile.exists() || !metaFile.exists()) return@withContext false

        val expected = snapshotMetaKey(systemPromptHash)
        if (metaFile.readText().trim() != expected) {
            Log.i(TAG, "KV snapshot metadata mismatch; invalidating cache.")
            snapFile.delete()
            metaFile.delete()
            return@withContext false
        }

        val ok = loadKvSnapshot(filePath, systemPrompt)
        if (ok) {
            _readyForSystemPrompt = false
        }
        ok
    }

    override suspend fun resetToSystemPrompt(): Boolean = withContext(llamaDispatcher) {
        if (_state.value !is InferenceEngine.State.ModelReady) return@withContext false
        resetToSystemPrefix()
    }

    override suspend fun activeBackendInfo(): String = withContext(llamaDispatcher) {
        if (_state.value is InferenceEngine.State.Uninitialized) "uninitialized" else backendInfo()
    }

    private fun snapshotMetaKey(systemPromptHash: String): String =
        "v1|$_activeModelSize|$_activeContextSize|$_activeQuantizedKv|$systemPromptHash|${File(_activeModelPath).name}"

    override fun sendUserPrompt(
        message: String,
        predictLength: Int,
        grammar: String?,
        disableThinking: Boolean
    ): Flow<String> = flow {
        require(message.isNotEmpty()) { "User prompt discarded due to being empty!" }
        check(_state.value is InferenceEngine.State.ModelReady) {
            "User prompt discarded due to: ${_state.value.javaClass.simpleName}"
        }

        try {
            _readyForSystemPrompt = false
            _state.value = InferenceEngine.State.ProcessingUserPrompt

            val result = processUserPrompt(message, predictLength, grammar, disableThinking)
            if (result != 0) {
                Log.e(TAG, "Failed to process user prompt: $result")
                _state.value = InferenceEngine.State.ModelReady
                throw IOException("Failed to process user prompt: $result")
            }

            _state.value = InferenceEngine.State.Generating
            while (!_cancelGeneration) {
                currentCoroutineContext().ensureActive()
                generateNextToken()?.let { utf8token ->
                    if (utf8token.isNotEmpty()) emit(utf8token)
                } ?: break
            }
            _state.value = InferenceEngine.State.ModelReady
        } catch (e: CancellationException) {
            Log.i(TAG, "Assistant generation cancelled.")
            _state.value = InferenceEngine.State.ModelReady
            throw e
        } catch (e: Exception) {
            Log.e(TAG, "Error during generation!", e)
            _state.value = InferenceEngine.State.Error(e)
            throw e
        }
    }.flowOn(llamaDispatcher)

    override suspend fun bench(pp: Int, tg: Int, pl: Int, nr: Int): String =
        withContext(llamaDispatcher) {
            check(_state.value is InferenceEngine.State.ModelReady) {
                "Benchmark request discarded due to: $state"
            }
            _readyForSystemPrompt = false
            _state.value = InferenceEngine.State.Benchmarking
            benchModel(pp, tg, pl, nr).also {
                _state.value = InferenceEngine.State.ModelReady
            }
        }

    override fun cleanUp() {
        _cancelGeneration = true
        runBlocking(llamaDispatcher) {
            when (val state = _state.value) {
                is InferenceEngine.State.ModelReady -> {
                    _readyForSystemPrompt = false
                    _state.value = InferenceEngine.State.UnloadingModel
                    unload()
                    _state.value = InferenceEngine.State.Initialized
                    Unit
                }

                is InferenceEngine.State.Error -> {
                    _readyForSystemPrompt = false
                    unload()
                    _state.value = InferenceEngine.State.Initialized
                    Unit
                }

                else -> throw IllegalStateException("Cannot unload model in ${state.javaClass.simpleName}")
            }
        }
    }

    override fun destroy() {
        _cancelGeneration = true
        runBlocking(llamaDispatcher) {
            _readyForSystemPrompt = false
            when (_state.value) {
                is InferenceEngine.State.Uninitialized -> {}
                is InferenceEngine.State.Initialized -> shutdown()
                else -> { unload(); shutdown() }
            }
        }
        llamaScope.cancel()
    }
}
