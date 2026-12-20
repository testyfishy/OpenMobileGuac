package io.github.testyfishy.omg.pinnedtls

import android.Manifest
import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.speech.RecognitionListener
import android.speech.RecognizerIntent
import android.speech.SpeechRecognizer
import com.getcapacitor.JSArray
import com.getcapacitor.JSObject
import com.getcapacitor.PermissionState
import com.getcapacitor.Plugin
import com.getcapacitor.PluginCall
import com.getcapacitor.PluginMethod
import com.getcapacitor.annotation.CapacitorPlugin
import com.getcapacitor.annotation.Permission
import com.getcapacitor.annotation.PermissionCallback

/**
 * `OmgDictation` (v3.0.0): on-device local speech dictation for Android.
 * JS side: `app/src/core/dictation/plugin.ts`.
 *
 * Uses `SpeechRecognizer.createOnDeviceSpeechRecognizer(context)` on Android 12+ (API 31+)
 * when available, falling back to `SpeechRecognizer.createSpeechRecognizer(context)` with
 * `EXTRA_PREFER_OFFLINE = true`. Automatically chains recognition turns across pauses so
 * users can dictate multi-paragraph text seamlessly.
 *
 * All `SpeechRecognizer` access and mutable session state run strictly on Android's Main Looper.
 */
@CapacitorPlugin(
    name = "OmgDictation",
    permissions = [
        Permission(strings = [Manifest.permission.RECORD_AUDIO], alias = "microphone"),
    ],
)
class LocalDictationPlugin : Plugin() {

    private val mainHandler = Handler(Looper.getMainLooper())

    // Mutable session state — touched ONLY on the Main Looper.
    private var state: String = STATE_IDLE
    private var speechRecognizer: SpeechRecognizer? = null
    private var activeLocale: String? = null
    private var accumulatedConfirmed: String = ""
    private var currentVolatile: String = ""
    private var sessionGeneration: Long = 0L
    private var segmentCounter: Int = 0
    private var stopping: Boolean = false
    private var listeningActive: Boolean = false
    private var inRestartGap: Boolean = false
    private var consecutiveTransientErrors: Int = 0
    private var lastSpeechActivityMs: Long = 0L

    private var pendingRestartRunnable: Runnable? = null
    private var pendingStopTimeoutRunnable: Runnable? = null
    private val pendingStopCalls = mutableListOf<PluginCall>()

    // MARK: - Plugin Methods

    @PluginMethod
    fun getStatus(call: PluginCall) {
        runOnMain {
            call.resolve(buildStatusObject())
        }
    }

    @PluginMethod
    override fun requestPermissions(call: PluginCall) {
        if (getPermissionState("microphone") == PermissionState.GRANTED) {
            call.resolve(buildPermissionObject())
            return
        }
        requestPermissionForAlias("microphone", call, "micPermissionCallback")
    }

    @PermissionCallback
    private fun micPermissionCallback(call: PluginCall) {
        call.resolve(buildPermissionObject())
    }

    @PluginMethod
    fun prepareModel(call: PluginCall) {
        call.reject("Parakeet on-device model is only supported on iOS 17+.", "UNSUPPORTED")
    }

    @PluginMethod
    fun deleteModel(call: PluginCall) {
        call.reject("Parakeet on-device model is only supported on iOS 17+.", "UNSUPPORTED")
    }

    @PluginMethod
    fun start(call: PluginCall) {
        val requestedLocale = call.getString("locale")?.trim()?.takeIf { it.isNotEmpty() }
        runOnMain {
            if (state != STATE_IDLE) {
                call.reject("Dictation is already active.", "ALREADY_ACTIVE")
                return@runOnMain
            }
            if (getPermissionState("microphone") != PermissionState.GRANTED) {
                call.reject("Microphone permission is required for voice dictation.", "PERMISSION_DENIED")
                return@runOnMain
            }
            if (!isRecognitionSupported()) {
                call.reject("Speech recognition is not available on this device.", "RECOGNIZER_UNAVAILABLE")
                return@runOnMain
            }

            sessionGeneration++
            val gen = sessionGeneration
            segmentCounter = 0
            activeLocale = requestedLocale
            accumulatedConfirmed = ""
            currentVolatile = ""
            stopping = false
            listeningActive = false
            consecutiveTransientErrors = 0
            lastSpeechActivityMs = SystemClock.elapsedRealtime()

            setState(STATE_STARTING, ENGINE_ANDROID)

            try {
                val recognizer = createRecognizerInstance()
                speechRecognizer = recognizer
                recognizer.setRecognitionListener(createListener(gen))
                startListeningTurn(gen)
                setState(STATE_LISTENING, ENGINE_ANDROID)
                call.resolve(
                    JSObject()
                        .put("started", true)
                        .put("engine", ENGINE_ANDROID),
                )
            } catch (t: Throwable) {
                teardownRecognizer()
                setState(STATE_IDLE, null)
                call.reject(t.message ?: "Failed to start speech recognition.", "START_FAILED")
            }
        }
    }

    @PluginMethod
    fun stop(call: PluginCall) {
        runOnMain {
            when (state) {
                STATE_IDLE -> {
                    call.resolve(JSObject().put("text", ""))
                    return@runOnMain
                }
                STATE_FINALIZING -> {
                    pendingStopCalls.add(call)
                    return@runOnMain
                }
                STATE_STARTING -> {
                    pendingStopCalls.add(call)
                    finalizeStopImmediately()
                    return@runOnMain
                }
                STATE_LISTENING -> {
                    stopping = true
                    val wasInRestartGap = inRestartGap
                    cancelScheduledRestart()
                    pendingStopCalls.add(call)
                    setState(STATE_FINALIZING, ENGINE_ANDROID)

                    // Only finalize immediately if we are between segments or have no recognizer.
                    // If onEndOfSpeech() already fired while decoding onResults(), still wait for onResults().
                    if (wasInRestartGap || speechRecognizer == null) {
                        finalizeStopImmediately()
                        return@runOnMain
                    }

                    if (listeningActive) {
                        try {
                            speechRecognizer?.stopListening()
                        } catch (_: Throwable) {
                            // Still allow pending onResults() to arrive until STOP_TIMEOUT_MS.
                        }
                    }

                    // Safety timeout so stop() never hangs if the platform recognizer drops callbacks.
                    val gen = sessionGeneration
                    val timeoutRunnable = Runnable {
                        if (gen == sessionGeneration && state == STATE_FINALIZING) {
                            finalizeStopImmediately()
                        }
                    }
                    pendingStopTimeoutRunnable = timeoutRunnable
                    mainHandler.postDelayed(timeoutRunnable, STOP_TIMEOUT_MS)
                }
            }
        }
    }

    @PluginMethod
    fun cancel(call: PluginCall) {
        runOnMain {
            cancelSessionInternal(emitIdle = state != STATE_IDLE)
            call.resolve()
        }
    }

    override fun handleOnPause() {
        super.handleOnPause()
        runOnMain {
            if (state == STATE_LISTENING) {
                stopping = true
                cancelScheduledRestart()
                setState(STATE_FINALIZING, ENGINE_ANDROID)
                finalizeStopImmediately()
            } else if (state == STATE_STARTING) {
                cancelSessionInternal(emitIdle = true)
            }
        }
    }

    override fun handleOnDestroy() {
        runOnMain {
            cancelSessionInternal(emitIdle = false)
        }
        super.handleOnDestroy()
    }

    // MARK: - Recognition Lifecycle (Main Looper Only)

    private fun createRecognizerInstance(): SpeechRecognizer {
        val ctx = context.applicationContext
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            SpeechRecognizer.isOnDeviceRecognitionAvailable(ctx)
        ) {
            SpeechRecognizer.createOnDeviceSpeechRecognizer(ctx)
        } else {
            SpeechRecognizer.createSpeechRecognizer(ctx)
        }
    }

    private fun buildRecognizerIntent(): Intent {
        return Intent(RecognizerIntent.ACTION_RECOGNIZE_SPEECH).apply {
            putExtra(RecognizerIntent.EXTRA_LANGUAGE_MODEL, RecognizerIntent.LANGUAGE_MODEL_FREE_FORM)
            putExtra(RecognizerIntent.EXTRA_PARTIAL_RESULTS, true)
            putExtra(RecognizerIntent.EXTRA_PREFER_OFFLINE, true)
            putExtra(RecognizerIntent.EXTRA_MAX_RESULTS, 1)
            putExtra(RecognizerIntent.EXTRA_CALLING_PACKAGE, context.packageName)
            activeLocale?.let { locale ->
                putExtra(RecognizerIntent.EXTRA_LANGUAGE, locale)
                putExtra(RecognizerIntent.EXTRA_LANGUAGE_PREFERENCE, locale)
            }
        }
    }

    private fun startListeningTurn(gen: Long) {
        if (gen != sessionGeneration || stopping) return
        val recognizer = speechRecognizer ?: return
        segmentCounter++
        inRestartGap = false
        listeningActive = true
        recognizer.startListening(buildRecognizerIntent())
    }

    private fun scheduleRestart(
        gen: Long,
        delayMs: Long = RESTART_DELAY_MS,
        recreateRecognizer: Boolean = false,
    ) {
        cancelScheduledRestart()
        inRestartGap = true
        val runnable = Runnable {
            pendingRestartRunnable = null
            inRestartGap = false
            if (gen != sessionGeneration || state != STATE_LISTENING || stopping) return@Runnable
            try {
                if (recreateRecognizer || speechRecognizer == null) {
                    teardownRecognizer()
                    val fresh = createRecognizerInstance()
                    speechRecognizer = fresh
                    fresh.setRecognitionListener(createListener(gen))
                }
                startListeningTurn(gen)
            } catch (t: Throwable) {
                emitError("RECOGNITION_ERROR", t.message ?: "Failed to restart speech recognition.", false)
                cancelSessionInternal(emitIdle = true)
            }
        }
        pendingRestartRunnable = runnable
        mainHandler.postDelayed(runnable, delayMs)
    }

    private fun cancelScheduledRestart() {
        pendingRestartRunnable?.let { mainHandler.removeCallbacks(it) }
        pendingRestartRunnable = null
        inRestartGap = false
    }

    private fun cancelStopTimeout() {
        pendingStopTimeoutRunnable?.let { mainHandler.removeCallbacks(it) }
        pendingStopTimeoutRunnable = null
    }

    private fun finalizeStopImmediately() {
        cancelScheduledRestart()
        cancelStopTimeout()
        val finalText = joinTranscript(accumulatedConfirmed, currentVolatile)
        teardownRecognizer()
        accumulatedConfirmed = ""
        currentVolatile = ""
        segmentCounter = 0
        stopping = false
        listeningActive = false
        inRestartGap = false
        emitFinal(finalText)
        setState(STATE_IDLE, null)

        val waiters = pendingStopCalls.toList()
        pendingStopCalls.clear()
        for (waiter in waiters) {
            waiter.resolve(JSObject().put("text", finalText))
        }
    }

    private fun cancelSessionInternal(emitIdle: Boolean) {
        sessionGeneration++
        cancelScheduledRestart()
        cancelStopTimeout()
        teardownRecognizer()
        accumulatedConfirmed = ""
        currentVolatile = ""
        segmentCounter = 0
        stopping = false
        listeningActive = false
        inRestartGap = false
        consecutiveTransientErrors = 0
        state = STATE_IDLE

        val waiters = pendingStopCalls.toList()
        pendingStopCalls.clear()
        for (waiter in waiters) {
            waiter.resolve(JSObject().put("text", ""))
        }

        if (emitIdle) {
            emitState(STATE_IDLE, null)
        }
    }

    private fun teardownRecognizer() {
        val recognizer = speechRecognizer ?: return
        speechRecognizer = null
        listeningActive = false
        try {
            recognizer.setRecognitionListener(null)
        } catch (_: Throwable) {
        }
        try {
            recognizer.cancel()
        } catch (_: Throwable) {
        }
        try {
            recognizer.destroy()
        } catch (_: Throwable) {
        }
    }

    private fun createListener(gen: Long): RecognitionListener = object : RecognitionListener {
        override fun onReadyForSpeech(params: Bundle?) {
            if (gen != sessionGeneration) return
            consecutiveTransientErrors = 0
        }

        override fun onBeginningOfSpeech() {
            if (gen != sessionGeneration) return
            consecutiveTransientErrors = 0
            lastSpeechActivityMs = SystemClock.elapsedRealtime()
        }

        override fun onRmsChanged(rmsdB: Float) {
            if (gen != sessionGeneration || state != STATE_LISTENING) return
            // Use RMS locally only to track active speech for the 75s auto-idle cutoff;
            // do not bridge unused 12.5 Hz level events over the Capacitor WebView bridge.
            if (rmsdB >= SPEECH_ACTIVITY_RMS_DB) {
                lastSpeechActivityMs = SystemClock.elapsedRealtime()
            }
        }

        override fun onBufferReceived(buffer: ByteArray?) = Unit

        override fun onEndOfSpeech() {
            if (gen != sessionGeneration) return
            listeningActive = false
        }

        override fun onPartialResults(partialResults: Bundle?) {
            if (gen != sessionGeneration || (state != STATE_LISTENING && state != STATE_FINALIZING)) return
            consecutiveTransientErrors = 0
            val text = extractBestResult(partialResults)
            if (text.isEmpty()) return
            lastSpeechActivityMs = SystemClock.elapsedRealtime()
            currentVolatile = text
            val fullText = joinTranscript(accumulatedConfirmed, currentVolatile)
            emitPartial(
                confirmed = accumulatedConfirmed,
                volatileText = currentVolatile,
                fullText = fullText,
                isFinal = false,
            )
        }

        override fun onResults(results: Bundle?) {
            if (gen != sessionGeneration || state == STATE_IDLE) return
            listeningActive = false
            consecutiveTransientErrors = 0

            val segment = extractBestResult(results).ifEmpty { currentVolatile }
            if (segment.isNotEmpty()) {
                lastSpeechActivityMs = SystemClock.elapsedRealtime()
                accumulatedConfirmed = joinTranscript(accumulatedConfirmed, segment)
            }
            currentVolatile = ""

            if (stopping || state == STATE_FINALIZING) {
                finalizeStopImmediately()
                return
            }

            emitPartial(
                confirmed = accumulatedConfirmed,
                volatileText = "",
                fullText = accumulatedConfirmed,
                isFinal = true,
            )

            // Seamlessly chain into the next listening turn for continuous paragraph dictation.
            scheduleRestart(gen, RESTART_DELAY_MS)
        }

        override fun onError(error: Int) {
            if (gen != sessionGeneration || state == STATE_IDLE) return
            listeningActive = false

            if (stopping || state == STATE_FINALIZING) {
                finalizeStopImmediately()
                return
            }

            when (error) {
                SpeechRecognizer.ERROR_NO_MATCH,
                SpeechRecognizer.ERROR_SPEECH_TIMEOUT -> {
                    val hadVolatile = currentVolatile.isNotEmpty()
                    if (hadVolatile) {
                        lastSpeechActivityMs = SystemClock.elapsedRealtime()
                        accumulatedConfirmed = joinTranscript(accumulatedConfirmed, currentVolatile)
                        currentVolatile = ""
                        emitPartial(
                            confirmed = accumulatedConfirmed,
                            volatileText = "",
                            fullText = accumulatedConfirmed,
                            isFinal = true,
                        )
                    }
                    // Gracefully stop & finalize after 75s of continuous silence so battery is
                    // preserved and OEM timeout chimes stop if dictation is left on unattended.
                    val idleMs = SystemClock.elapsedRealtime() - lastSpeechActivityMs
                    if (!hadVolatile && idleMs >= AUTO_IDLE_TIMEOUT_MS) {
                        stopping = true
                        cancelScheduledRestart()
                        setState(STATE_FINALIZING, ENGINE_ANDROID)
                        finalizeStopImmediately()
                        return
                    }
                    scheduleRestart(gen, RESTART_DELAY_MS)
                }

                SpeechRecognizer.ERROR_RECOGNIZER_BUSY,
                SpeechRecognizer.ERROR_CLIENT -> {
                    consecutiveTransientErrors++
                    if (consecutiveTransientErrors <= MAX_TRANSIENT_ERRORS) {
                        if (currentVolatile.isNotEmpty()) {
                            lastSpeechActivityMs = SystemClock.elapsedRealtime()
                            accumulatedConfirmed = joinTranscript(accumulatedConfirmed, currentVolatile)
                            currentVolatile = ""
                            emitPartial(
                                confirmed = accumulatedConfirmed,
                                volatileText = "",
                                fullText = accumulatedConfirmed,
                                isFinal = true,
                            )
                        }
                        // Destroy wedged recognizer instance and recreate a fresh one on restart.
                        teardownRecognizer()
                        scheduleRestart(gen, BUSY_RESTART_DELAY_MS, recreateRecognizer = true)
                    } else {
                        emitError(
                            code = errorCodeName(error),
                            message = errorMessage(error),
                            recoverable = false,
                        )
                        cancelSessionInternal(emitIdle = true)
                    }
                }

                else -> {
                    emitError(
                        code = errorCodeName(error),
                        message = errorMessage(error),
                        recoverable = false,
                    )
                    cancelSessionInternal(emitIdle = true)
                }
            }
        }

        override fun onEvent(eventType: Int, params: Bundle?) = Unit
    }

    // MARK: - Helpers & Event Emitters

    private fun runOnMain(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            block()
        } else {
            mainHandler.post(block)
        }
    }

    private fun isRecognitionSupported(): Boolean {
        val ctx = context.applicationContext
        val onDevice = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            SpeechRecognizer.isOnDeviceRecognitionAvailable(ctx)
        return onDevice || SpeechRecognizer.isRecognitionAvailable(ctx)
    }

    private fun microphonePermissionString(): String = when (getPermissionState("microphone")) {
        PermissionState.GRANTED -> "granted"
        PermissionState.DENIED -> "denied"
        else -> "prompt"
    }

    private fun speechPermissionString(): String =
        if (isRecognitionSupported()) "granted" else "unsupported"

    private fun buildPermissionObject(): JSObject = JSObject()
        .put("microphone", microphonePermissionString())
        .put("speech", speechPermissionString())

    private fun buildStatusObject(): JSObject {
        val supported = isRecognitionSupported()
        val obj = JSObject()
            .put("supported", supported)
            .put("platform", "android")
            .put("engines", JSArray().put(ENGINE_ANDROID))
            .put("defaultEngine", ENGINE_ANDROID)
            .put("state", state)
            .put("microphonePermission", microphonePermissionString())
            .put("speechPermission", speechPermissionString())
            .put("parakeetSupported", false)
            .put("parakeetDownloaded", false)
            .put("parakeetDownloading", false)
            .put("parakeetProgress", 0.0)
        if (state != STATE_IDLE) {
            obj.put("activeEngine", ENGINE_ANDROID)
        }
        return obj
    }

    private fun setState(newState: String, engine: String?) {
        state = newState
        emitState(newState, engine)
    }

    private fun emitState(newState: String, engine: String?) {
        val obj = JSObject()
            .put("type", "state")
            .put("state", newState)
        if (engine != null) {
            obj.put("engine", engine)
        }
        notifyListeners(EVENT_NAME, obj)
    }

    private fun emitPartial(
        confirmed: String,
        volatileText: String,
        fullText: String,
        isFinal: Boolean,
    ) {
        notifyListeners(
            EVENT_NAME,
            JSObject()
                .put("type", "partial")
                .put("engine", ENGINE_ANDROID)
                .put("segmentId", segmentCounter)
                .put("confirmed", confirmed)
                .put("volatile", volatileText)
                .put("fullText", fullText)
                .put("isFinal", isFinal),
        )
    }

    private fun emitFinal(text: String) {
        notifyListeners(
            EVENT_NAME,
            JSObject()
                .put("type", "final")
                .put("engine", ENGINE_ANDROID)
                .put("text", text),
        )
    }

    private fun emitError(code: String, message: String, recoverable: Boolean) {
        notifyListeners(
            EVENT_NAME,
            JSObject()
                .put("type", "error")
                .put("code", code)
                .put("message", message)
                .put("recoverable", recoverable),
        )
    }

    private fun extractBestResult(bundle: Bundle?): String {
        val matches = bundle?.getStringArrayList(SpeechRecognizer.RESULTS_RECOGNITION) ?: return ""
        return matches.firstOrNull()?.trim().orEmpty()
    }

    private fun joinTranscript(left: String, right: String): String {
        val a = left.trim()
        val b = right.trim()
        if (a.isEmpty()) return b
        if (b.isEmpty()) return a
        val first = b[0]
        return if (first in ".,?!:;)]}") "$a$b" else "$a $b"
    }

    private fun errorCodeName(error: Int): String = when (error) {
        SpeechRecognizer.ERROR_AUDIO -> "AUDIO_ERROR"
        SpeechRecognizer.ERROR_CLIENT -> "CLIENT_ERROR"
        SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> "PERMISSION_DENIED"
        SpeechRecognizer.ERROR_NETWORK,
        SpeechRecognizer.ERROR_NETWORK_TIMEOUT -> "NETWORK_ERROR"
        SpeechRecognizer.ERROR_NO_MATCH -> "NO_MATCH"
        SpeechRecognizer.ERROR_RECOGNIZER_BUSY -> "RECOGNIZER_BUSY"
        SpeechRecognizer.ERROR_SERVER -> "SERVER_ERROR"
        SpeechRecognizer.ERROR_SPEECH_TIMEOUT -> "SPEECH_TIMEOUT"
        SpeechRecognizer.ERROR_LANGUAGE_NOT_SUPPORTED -> "LANGUAGE_NOT_SUPPORTED"
        SpeechRecognizer.ERROR_LANGUAGE_UNAVAILABLE -> "LANGUAGE_UNAVAILABLE"
        else -> "RECOGNITION_ERROR"
    }

    private fun errorMessage(error: Int): String = when (error) {
        SpeechRecognizer.ERROR_AUDIO -> "Microphone audio recording error."
        SpeechRecognizer.ERROR_CLIENT -> "Speech recognizer client error."
        SpeechRecognizer.ERROR_INSUFFICIENT_PERMISSIONS -> "Microphone permission is required for dictation."
        SpeechRecognizer.ERROR_NETWORK,
        SpeechRecognizer.ERROR_NETWORK_TIMEOUT -> "Offline speech model unavailable and network recognition failed."
        SpeechRecognizer.ERROR_RECOGNIZER_BUSY -> "Speech recognizer is busy."
        SpeechRecognizer.ERROR_SERVER -> "Speech recognition service error."
        SpeechRecognizer.ERROR_LANGUAGE_NOT_SUPPORTED -> "Selected language is not supported for on-device dictation."
        SpeechRecognizer.ERROR_LANGUAGE_UNAVAILABLE -> "Selected language pack is not downloaded for offline dictation."
        else -> "Speech recognition failed (code $error)."
    }

    companion object {
        private const val EVENT_NAME = "dictation"
        private const val ENGINE_ANDROID = "android"

        private const val STATE_IDLE = "idle"
        private const val STATE_STARTING = "starting"
        private const val STATE_LISTENING = "listening"
        private const val STATE_FINALIZING = "finalizing"

        private const val RESTART_DELAY_MS = 120L
        private const val BUSY_RESTART_DELAY_MS = 250L
        private const val STOP_TIMEOUT_MS = 1500L
        private const val AUTO_IDLE_TIMEOUT_MS = 75_000L
        private const val SPEECH_ACTIVITY_RMS_DB = 3.5f
        private const val MAX_TRANSIENT_ERRORS = 3
    }
}
