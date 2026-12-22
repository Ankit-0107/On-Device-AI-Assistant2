package com.example.offlineassistant

import android.content.Context
import android.util.Log
import com.arm.aichat.EmbeddingEngine
import com.arm.aichat.InferenceEngine
import kotlinx.coroutines.flow.collect
import org.json.JSONObject
import java.io.File
import java.security.MessageDigest
import kotlin.math.sqrt

/**
 * On-device Week-2 verification probe covering:
 * - W2.1: GBNF grammar-constrained JSON validity + Qwen3 non-thinking mode
 * - W2.2: KV-cache prefix snapshot cold prefill vs. warm restore latency
 * - W2.4: EmbeddingGemma-300M MRL-256 cosine similarity, L2 norm & throughput
 *
 * Logs full machine-readable output under tag "W2Probe" for ADB capture.
 */
object W2ProbeRunner {
    private const val TAG = "W2Probe"

    // ~250-token agent system prompt containing compact tool signatures for realistic KV prefix timing
    private const val AGENT_SYSTEM_PROMPT =
        "You are OfflineAssistant, a fast zero-internet Android agent. Always reply with one strict JSON object matching the grammar: " +
            "{\"type\":\"tool_calls\",\"calls\":[{\"name\":\"...\",\"args\":{...}}]}, " +
            "{\"type\":\"final_answer\",\"answer\":\"...\",\"citations\":[{\"doc\":\"...\",\"page\":1,\"chunk_id\":\"...\"}]}, or " +
            "{\"type\":\"refusal\",\"reason\":\"not_in_documents|missing_info|unsupported_offline|ambiguous_request\",\"message\":\"...\"}. " +
            "Tools: open_app(app), create_note(text), get_notes(), delete_note(index), set_alarm(hour,minute,label?), " +
            "set_timer(seconds,label?), create_reminder(text,due_iso?), make_call(phone_number), send_message(phone_number,message), " +
            "play_music(), get_device_info(), search_web(query), toggle_flashlight(turn_on), take_photo(), " +
            "open_settings(section?), set_brightness(level), toggle_wifi(enable), toggle_bluetooth(enable), " +
            "search_documents(query,top_k?), search_notes(query,top_k?)."

    private val testPrompts = listOf(
        "open calculator",
        "save a note to buy USB cable",
        "set alarm for 6:30 am labeled gym",
        "set a 5 minute timer",
        "turn on the flashlight",
        "delete note 2",
        "set brightness to 45 percent",
        "check my project guidelines PDF for submission date",
        "show my notes",
        "check live flight status for AI-101"
    )

    suspend fun runAll(context: Context, engine: InferenceEngine): String {
        val sb = StringBuilder()
        fun emit(line: String) {
            Log.i(TAG, line)
            sb.appendLine(line)
        }

        emit("=== W2 Native Probe ===")
        emit("Backend: ${engine.activeBackendInfo()}")

        // ── W2.2: KV-cache prefix snapshot benchmark ───────────────────────
        val promptHash = sha256(AGENT_SYSTEM_PROMPT)
        val snapPath = File(context.cacheDir, "w2_sys_prefix.kv").absolutePath

        // Reset clean state via bench? No, setSystemPrompt only works right after loadModel OR we measure cold on first reset.
        val tColdStart = System.nanoTime()
        val coldOk = try {
            engine.setSystemPrompt(AGENT_SYSTEM_PROMPT)
            true
        } catch (e: IllegalStateException) {
            // If a prior chat already ran, fall back to reset notice
            emit("W2.2 NOTE: setSystemPrompt skipped (${e.message}); run probe right after loading model for cold timing.")
            false
        }
        val coldMs = (System.nanoTime() - tColdStart) / 1_000_000.0

        if (coldOk) {
            val saved = engine.saveSystemPromptSnapshot(snapPath, promptHash)
            val snapBytes = File(snapPath).takeIf { it.exists() }?.length() ?: 0L
            emit("W2.2 Cold prefill: ${"%.1f".format(coldMs)} ms | saved=$saved | size=${snapBytes / 1024} KB")

            val warmRuns = mutableListOf<Double>()
            repeat(3) {
                val t0 = System.nanoTime()
                val ok = engine.loadSystemPromptSnapshot(snapPath, AGENT_SYSTEM_PROMPT, promptHash)
                val ms = (System.nanoTime() - t0) / 1_000_000.0
                if (ok) warmRuns.add(ms)
            }
            if (warmRuns.isNotEmpty()) {
                val warmAvg = warmRuns.average()
                val speedup = if (warmAvg > 0.0) coldMs / warmAvg else 0.0
                emit("W2.2 Warm restore avg (3 runs): ${"%.1f".format(warmAvg)} ms (${"%.2f".format(speedup)}x faster)")
            } else {
                emit("W2.2 Warm restore FAILED")
            }
        }

        // ── W2.1: GBNF grammar validity + Qwen3 /no_think ──────────────────
        val gbnf = context.assets.open("tool_call.gbnf").bufferedReader().use { it.readText() }
        var validJson = 0
        var validEnvelope = 0
        var measuredTurns = 0
        var totalTtftMs = 0.0
        var totalDecodeMs = 0.0
        var totalChunks = 0
        val validTypes = setOf("tool_calls", "final_answer", "refusal")

        testPrompts.forEachIndexed { idx, prompt ->
            engine.resetToSystemPrompt()
            val out = StringBuilder()
            val tStart = System.nanoTime()
            var tFirst = 0L
            var chunks = 0
            try {
                engine.sendUserPrompt(
                    message = prompt,
                    predictLength = 128,
                    grammar = gbnf,
                    disableThinking = true
                ).collect { tok ->
                    if (tFirst == 0L) tFirst = System.nanoTime()
                    chunks++
                    out.append(tok)
                }
            } catch (e: Exception) {
                emit("W2.1[$idx] ERROR: ${e.message}")
            }
            val tEnd = System.nanoTime()
            if (tFirst > 0L) {
                measuredTurns++
                totalTtftMs += (tFirst - tStart) / 1_000_000.0
                totalDecodeMs += (tEnd - tFirst) / 1_000_000.0
                totalChunks += chunks
            }
            val text = out.toString().trim()
            val parsedOk = try {
                val json = JSONObject(text)
                validJson++
                val type = json.optString("type")
                if (type in validTypes) {
                    validEnvelope++
                    true
                } else {
                    false
                }
            } catch (_: Exception) {
                false
            }
            emit("W2.1[${idx + 1}/${testPrompts.size}] ok=$parsedOk | ${text.replace('\n', ' ').take(120)}")
        }
        val avgTtft = if (measuredTurns > 0) totalTtftMs / measuredTurns else 0.0
        val decodeTps = if (totalDecodeMs > 0.0) totalChunks / (totalDecodeMs / 1000.0) else 0.0
        emit("W2.1 SUMMARY: json=$validJson/${testPrompts.size}, envelope=$validEnvelope/${testPrompts.size}, avg_ttft=${"%.0f".format(avgTtft)} ms (n=$measuredTurns), decode_approx=${"%.1f".format(decodeTps)} tok/s")

        // ── W2.4: EmbeddingGemma-300M MRL-256 check ────────────────────────
        val embedFile = File(context.filesDir, "embeddinggemma-300M-Q8_0.gguf")
            .takeIf { it.exists() && it.canRead() }
            ?: File(context.getExternalFilesDir(null), "embeddinggemma-300M-Q8_0.gguf")
        if (embedFile.exists()) {
            val embedder = EmbeddingEngine()
            try {
                val tLoad = System.nanoTime()
                embedder.loadModel(embedFile.absolutePath, contextSize = 512, nThreads = 4)
                val loadMs = (System.nanoTime() - tLoad) / 1_000_000.0
                val fullDim = embedder.getFullDimension()

                val texts = listOf(
                    "Set an alarm for 6:30 AM tomorrow morning.",
                    "Wake me up at half past six in the morning.",
                    "What is the best recipe for tomato soup?",
                    "Submission deadline for the major project report is March 18."
                )
                val tEmb = System.nanoTime()
                val vecs = texts.map { embedder.embed(it, targetDim = 256) }
                val embMs = (System.nanoTime() - tEmb) / 1_000_000.0

                val simRelated = cosine(vecs[0], vecs[1])
                val simUnrelated = cosine(vecs[0], vecs[2])
                val norm0 = sqrt(vecs[0].sumOf { (it * it).toDouble() })
                val tps = texts.size / (embMs / 1000.0)

                emit("W2.4 Embed loaded (${"%.0f".format(loadMs)} ms): fullDim=$fullDim, mrlDim=${vecs[0].size}, norm0=${"%.4f".format(norm0)}")
                emit("W2.4 Cosine: related=${"%.4f".format(simRelated)} vs unrelated=${"%.4f".format(simUnrelated)} | speed=${"%.2f".format(tps)} texts/s (${"%.0f".format(embMs)} ms / 4)")
            } catch (e: Exception) {
                emit("W2.4 ERROR: ${e.message}")
            } finally {
                embedder.unload()
            }
        } else {
            emit("W2.4 SKIP: ${embedFile.absolutePath} not found.")
        }

        emit("=== W2 Probe Complete ===")
        return sb.toString()
    }

    private fun cosine(a: FloatArray, b: FloatArray): Double {
        var dot = 0.0
        for (i in a.indices) dot += a[i].toDouble() * b[i].toDouble()
        return dot
    }

    private fun sha256(text: String): String =
        MessageDigest.getInstance("SHA-256")
            .digest(text.toByteArray(Charsets.UTF_8))
            .joinToString("") { "%02x".format(it) }
}
