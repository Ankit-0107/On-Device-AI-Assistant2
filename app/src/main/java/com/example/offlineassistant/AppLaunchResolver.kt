package com.example.offlineassistant

/**
 * Metadata for a user-launchable app discovered dynamically via PackageManager.
 */
data class LaunchableApp(
    val label: String,
    val packageName: String,
    val activityName: String
)

sealed class AppResolveResult {
    data class Found(val app: LaunchableApp) : AppResolveResult()
    data class Ambiguous(val matches: List<LaunchableApp>) : AppResolveResult()
    data class NotFound(val query: String) : AppResolveResult()
}

/**
 * Pure Kotlin matcher that resolves user app queries against all launchable apps installed
 * on the current device (works across OEM skins like OnePlus/Samsung/Xiaomi/Pixel without
 * requiring QUERY_ALL_PACKAGES).
 */
object AppLaunchResolver {

    // Friendly aliases mapped to candidate packages and normalized labels
    private val packageAliases: Map<String, List<String>> = mapOf(
        "youtube" to listOf("com.google.android.youtube"),
        "whatsapp" to listOf("com.whatsapp", "com.whatsapp.w4b"),
        "instagram" to listOf("com.instagram.android"),
        "chrome" to listOf("com.android.chrome"),
        "browser" to listOf("com.android.chrome"),
        "camera" to listOf("com.oplus.camera", "com.oneplus.camera", "com.android.camera2", "com.google.android.GoogleCamera"),
        "maps" to listOf("com.google.android.apps.maps"),
        "google maps" to listOf("com.google.android.apps.maps"),
        "calculator" to listOf("com.oneplus.calculator", "com.coloros.calculator", "com.google.android.calculator"),
        "calendar" to listOf("com.google.android.calendar", "com.oneplus.calendar"),
        "clock" to listOf("com.oneplus.deskclock", "com.coloros.alarmclock", "com.google.android.deskclock"),
        "contacts" to listOf("com.google.android.contacts", "com.android.contacts"),
        "gallery" to listOf("com.oneplus.gallery", "com.coloros.gallery3d", "com.google.android.apps.photos"),
        "photos" to listOf("com.google.android.apps.photos", "com.oneplus.gallery", "com.coloros.gallery3d"),
        "phone" to listOf("com.google.android.dialer", "com.android.dialer"),
        "dialer" to listOf("com.google.android.dialer", "com.android.dialer"),
        "messages" to listOf("com.google.android.apps.messaging", "com.android.mms"),
        "sms" to listOf("com.google.android.apps.messaging", "com.android.mms"),
        "gmail" to listOf("com.google.android.gm"),
        "mail" to listOf("com.google.android.gm"),
        "spotify" to listOf("com.spotify.music"),
        "twitter" to listOf("com.twitter.android"),
        "x" to listOf("com.twitter.android"),
        "telegram" to listOf("org.telegram.messenger"),
        "facebook" to listOf("com.facebook.katana"),
        "snapchat" to listOf("com.snapchat.android"),
        "music" to listOf("com.google.android.apps.youtube.music", "com.spotify.music"),
        "youtube music" to listOf("com.google.android.apps.youtube.music"),
        "yt music" to listOf("com.google.android.apps.youtube.music"),
        "settings" to listOf("com.android.settings"),
        "files" to listOf("com.google.android.documentsui", "com.oneplus.filemanager", "com.coloros.filemanager"),
        "file manager" to listOf("com.oneplus.filemanager", "com.coloros.filemanager", "com.google.android.documentsui"),
        "notes" to listOf("com.oneplus.note", "com.coloros.note", "com.google.android.keep"),
        "keep" to listOf("com.google.android.keep"),
        "drive" to listOf("com.google.android.apps.docs"),
        "play store" to listOf("com.android.vending"),
        "store" to listOf("com.android.vending")
    )

    private val labelAliases: Map<String, List<String>> = mapOf(
        "yt" to listOf("youtube"),
        "yt music" to listOf("yt music", "youtube music"),
        "dialer" to listOf("phone", "dialer"),
        "mail" to listOf("gmail", "mail"),
        "store" to listOf("play store", "google play store"),
        "play store" to listOf("play store", "google play store"),
        "x" to listOf("x", "twitter"),
        "twitter" to listOf("x", "twitter"),
        "gallery" to listOf("photos", "gallery"),
        "photos" to listOf("photos", "gallery")
    )

    fun resolve(rawQuery: String, installed: List<LaunchableApp>): AppResolveResult {
        val trimmed = rawQuery.trim()
        val normQuery = normalize(trimmed)
        if (normQuery.isBlank() || installed.isEmpty()) {
            return AppResolveResult.NotFound(trimmed)
        }

        // Deduplicate by packageName keeping first entry
        val uniqueApps = installed.distinctBy { it.packageName }

        // 1. Exact package name match
        uniqueApps.firstOrNull { it.packageName.equals(trimmed, ignoreCase = true) }?.let {
            return AppResolveResult.Found(it)
        }

        // 2. Exact normalized app label match
        val exactLabel = uniqueApps.filter { normalize(it.label) == normQuery }
        pickOrAmbiguous(exactLabel)?.let { return it }

        // 3. Alias lookup (package aliases first, then label aliases)
        packageAliases[normQuery]?.forEach { pkg ->
            uniqueApps.firstOrNull { it.packageName.equals(pkg, ignoreCase = true) }?.let {
                return AppResolveResult.Found(it)
            }
        }
        labelAliases[normQuery]?.let { targets ->
            val aliasHits = uniqueApps.filter { app ->
                val nl = normalize(app.label)
                targets.any { nl == it }
            }
            pickOrAmbiguous(aliasHits)?.let { return it }
        }

        // 4. Whole-word / prefix match on normalized label
        val queryTokens = normQuery.split(" ").filter { it.isNotBlank() }
        val prefixHits = uniqueApps.filter { app ->
            val nl = normalize(app.label)
            nl.startsWith(normQuery) || (queryTokens.size == 1 && nl.split(" ").contains(normQuery))
        }
        pickOrAmbiguous(prefixHits)?.let { return it }

        // 5. Substring / multi-token match
        val substringHits = uniqueApps.filter { app ->
            val nl = normalize(app.label)
            nl.contains(normQuery) || (queryTokens.size > 1 && queryTokens.all { nl.contains(it) })
        }
        pickOrAmbiguous(substringHits)?.let { return it }

        return AppResolveResult.NotFound(trimmed)
    }

    private fun pickOrAmbiguous(matches: List<LaunchableApp>): AppResolveResult? = when {
        matches.isEmpty() -> null
        matches.size == 1 -> AppResolveResult.Found(matches[0])
        else -> AppResolveResult.Ambiguous(matches.take(5))
    }

    private fun normalize(text: String): String =
        text.lowercase()
            .replace(Regex("[^a-z0-9\\s]"), " ")
            .replace(Regex("\\s+"), " ")
            .trim()
}
