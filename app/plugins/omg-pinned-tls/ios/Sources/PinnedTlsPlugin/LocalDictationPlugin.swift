import Foundation
@preconcurrency import AVFoundation
@preconcurrency import Capacitor
import FluidAudio
import os
@preconcurrency import Speech
import UIKit

// OmgDictation (v3.0.0): on-device local speech dictation into the remote desktop.
// JS side: app/src/core/dictation/plugin.ts.
//
// Dual strictly-local engines on iOS 17+:
//   1. "apple"    — Apple on-device SFSpeechRecognizer with seamless ~52s task rollover so
//                   multi-paragraph dictation never drops audio or resets context.
//   2. "parakeet" — FluidAudio v0.18.7 (Hex's NVIDIA Parakeet TDT v3 CoreML Neural Engine),
//                   opt-in ~600 MB model cached locally with iCloud backup exclusion.
//
// Only the plugin class may carry an Objective-C name annotation with a parenthesised name:
// `npx cap sync` registers the first such annotation of every Swift file in this package as
// a plugin class (see PinnedTlsPlugin.swift).

@objc(LocalDictationPlugin)
public class LocalDictationPlugin: CAPPlugin, CAPBridgedPlugin {
    public let identifier = "LocalDictationPlugin"
    public let jsName = "OmgDictation"
    public let pluginMethods: [CAPPluginMethod] = [
        CAPPluginMethod(name: "getStatus", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "requestPermissions", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "prepareModel", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "deleteModel", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "start", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "stop", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "cancel", returnType: CAPPluginReturnPromise)
    ]

    private let controller = DictationController()
    private var notificationObservers: [NSObjectProtocol] = []

    override public func load() {
        super.load()
        controller.emitter.setPlugin(self)
        registerLifecycleObservers()
    }

    deinit {
        for observer in notificationObservers {
            NotificationCenter.default.removeObserver(observer)
        }
        notificationObservers.removeAll()
        let ctrl = controller
        Task {
            await ctrl.cancel()
        }
    }

    private func registerLifecycleObservers() {
        guard notificationObservers.isEmpty else { return }
        let ctrl = controller

        let bgObserver = NotificationCenter.default.addObserver(
            forName: UIApplication.didEnterBackgroundNotification,
            object: nil,
            queue: .main
        ) { _ in
            Task {
                await ctrl.handleLifecycleInterruption(reason: "background")
                await ctrl.releaseIdleParakeetModels()
            }
        }

        let memObserver = NotificationCenter.default.addObserver(
            forName: UIApplication.didReceiveMemoryWarningNotification,
            object: nil,
            queue: .main
        ) { _ in
            Task {
                await ctrl.releaseIdleParakeetModels()
            }
        }

        let audioObserver = NotificationCenter.default.addObserver(
            forName: AVAudioSession.interruptionNotification,
            object: nil,
            queue: .main
        ) { notification in
            let typeRaw = notification.userInfo?[AVAudioSessionInterruptionTypeKey] as? UInt
            if let typeRaw,
               AVAudioSession.InterruptionType(rawValue: typeRaw) == .began {
                Task {
                    await ctrl.handleLifecycleInterruption(reason: "audio_interruption")
                }
            }
        }

        let routeObserver = NotificationCenter.default.addObserver(
            forName: AVAudioSession.routeChangeNotification,
            object: nil,
            queue: .main
        ) { notification in
            let reasonRaw = notification.userInfo?[AVAudioSessionRouteChangeReasonKey] as? UInt
            if let reasonRaw,
               AVAudioSession.RouteChangeReason(rawValue: reasonRaw) == .oldDeviceUnavailable {
                Task {
                    await ctrl.handleLifecycleInterruption(reason: "audio_route_change")
                }
            }
        }

        notificationObservers = [bgObserver, memObserver, audioObserver, routeObserver]
    }

    // MARK: - JS Methods

    @objc func getStatus(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            let status = await ctrl.getStatus()
            box.call.resolve(status.toJSObject())
        }
    }

    @objc override public func requestPermissions(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let requestedEngine = call.getString("engine") ?? "apple"
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            let perms = await ctrl.requestPermissions(engine: requestedEngine)
            box.call.resolve(perms.toJSObject())
        }
    }

    @objc func prepareModel(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let engine = call.getString("engine") ?? "parakeet"
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            do {
                let status = try await ctrl.prepareModel(engine: engine)
                box.call.resolve(status.toJSObject())
            } catch let err as DictationPluginError {
                box.call.reject(err.message, err.code)
            } catch {
                box.call.reject(error.localizedDescription, "MODEL_DOWNLOAD_FAILED")
            }
        }
    }

    @objc func deleteModel(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let engine = call.getString("engine") ?? "parakeet"
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            do {
                let status = try await ctrl.deleteModel(engine: engine)
                box.call.resolve(status.toJSObject())
            } catch let err as DictationPluginError {
                box.call.reject(err.message, err.code)
            } catch {
                box.call.reject(error.localizedDescription, "MODEL_DELETE_FAILED")
            }
        }
    }

    @objc func start(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let engine = call.getString("engine") ?? "apple"
        let locale = call.getString("locale")
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            do {
                let startedEngine = try await ctrl.start(engine: engine, locale: locale)
                box.call.resolve([
                    "started": true,
                    "engine": startedEngine
                ])
            } catch let err as DictationPluginError {
                box.call.reject(err.message, err.code)
            } catch {
                box.call.reject(error.localizedDescription, "START_FAILED")
            }
        }
    }

    @objc func stop(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            let text = await ctrl.stop()
            box.call.resolve(["text": text])
        }
    }

    @objc func cancel(_ call: CAPPluginCall) {
        controller.emitter.setPlugin(self)
        let box = SendablePluginCall(call: call)
        let ctrl = controller
        Task {
            await ctrl.cancel()
            box.call.resolve()
        }
    }
}

// MARK: - Sendable Bridge Helpers (no @objc annotations)

private struct SendablePluginCall: @unchecked Sendable {
    let call: CAPPluginCall
}

private struct SendablePCMBuffer: @unchecked Sendable {
    let buffer: AVAudioPCMBuffer
}

private struct SendableSpeechRequest: @unchecked Sendable {
    let request: SFSpeechAudioBufferRecognitionRequest?
}

private struct SendableSpeechTask: @unchecked Sendable {
    let task: SFSpeechRecognitionTask?
}

private struct DictationPluginError: Error, Sendable {
    let code: String
    let message: String
}

private struct DictationPermissionSnapshot: Sendable {
    let microphone: String
    let speech: String

    func toJSObject() -> [String: Any] {
        [
            "microphone": microphone,
            "speech": speech
        ]
    }
}

private struct DictationStatusSnapshot: Sendable {
    let supported: Bool
    let platform: String
    let engines: [String]
    let defaultEngine: String
    let activeEngine: String?
    let state: String
    let microphonePermission: String
    let speechPermission: String
    let parakeetSupported: Bool
    let parakeetDownloaded: Bool
    let parakeetDownloading: Bool
    let parakeetProgress: Double
    let parakeetPhase: String?
    let parakeetSizeMb: Int?

    func toJSObject() -> [String: Any] {
        var out: [String: Any] = [
            "supported": supported,
            "platform": platform,
            "engines": engines,
            "defaultEngine": defaultEngine,
            "state": state,
            "microphonePermission": microphonePermission,
            "speechPermission": speechPermission,
            "parakeetSupported": parakeetSupported,
            "parakeetDownloaded": parakeetDownloaded,
            "parakeetDownloading": parakeetDownloading,
            "parakeetProgress": parakeetProgress
        ]
        if let activeEngine {
            out["activeEngine"] = activeEngine
        }
        if let parakeetPhase {
            out["parakeetPhase"] = parakeetPhase
        }
        if let parakeetSizeMb {
            out["parakeetSizeMb"] = parakeetSizeMb
        }
        return out
    }
}

private enum DictationEventPayload: Sendable {
    case partial(engine: String, segmentId: Int, confirmed: String, volatile: String, fullText: String, isFinal: Bool)
    case final(engine: String, text: String)
    case state(state: String, engine: String?)
    case downloadProgress(progress: Double, phase: String)
    case modelState(downloaded: Bool, downloading: Bool, sizeMb: Int?)
    case error(code: String, message: String, recoverable: Bool)

    func toJSObject() -> [String: Any] {
        switch self {
        case let .partial(engine, segmentId, confirmed, volatile, fullText, isFinal):
            return [
                "type": "partial",
                "engine": engine,
                "segmentId": segmentId,
                "confirmed": confirmed,
                "volatile": volatile,
                "fullText": fullText,
                "isFinal": isFinal
            ]
        case let .final(engine, text):
            return [
                "type": "final",
                "engine": engine,
                "text": text
            ]
        case let .state(state, engine):
            var out: [String: Any] = [
                "type": "state",
                "state": state
            ]
            if let engine {
                out["engine"] = engine
            }
            return out
        case let .downloadProgress(progress, phase):
            return [
                "type": "downloadProgress",
                "engine": "parakeet",
                "progress": progress,
                "phase": phase
            ]
        case let .modelState(downloaded, downloading, sizeMb):
            var out: [String: Any] = [
                "type": "modelState",
                "engine": "parakeet",
                "downloaded": downloaded,
                "downloading": downloading
            ]
            if let sizeMb {
                out["sizeMb"] = sizeMb
            }
            return out
        case let .error(code, message, recoverable):
            return [
                "type": "error",
                "code": code,
                "message": message,
                "recoverable": recoverable
            ]
        }
    }
}

private final class WeakDictationEmitter: @unchecked Sendable {
    private struct Box {
        weak var plugin: LocalDictationPlugin?
    }

    private let lock = OSAllocatedUnfairLock<Box>(initialState: Box())

    func setPlugin(_ plugin: LocalDictationPlugin) {
        lock.withLock { $0.plugin = plugin }
    }

    func emit(_ event: DictationEventPayload) {
        DispatchQueue.main.async { [self] in
            let plugin = self.lock.withLock { $0.plugin }
            plugin?.notifyListeners("dictation", data: event.toJSObject())
        }
    }
}

/// Strictly FIFO serial holder for the active Apple recognition request so seamless rollover
/// swaps requests without stopping AVAudioEngine, blocking the real-time audio render thread,
/// racing `append(_:)` against `endAudio()`, or dropping syllables during segment restarts.
private final class AppleAudioRequestSink: @unchecked Sendable {
    private static let maxPendingBuffers = 24
    private let queue = DispatchQueue(
        label: "io.github.testyfishy.omg.dictation.apple.audio",
        qos: .userInteractive
    )

    // Accessed exclusively on `queue`.
    private var request: SFSpeechAudioBufferRecognitionRequest?
    private var buffering: Bool = false
    private var pending: [AVAudioPCMBuffer] = []

    /// Install a new active request, optionally ending the previous request on the same serial
    /// queue, and replay all buffered PCM frames strictly in FIFO order before any subsequent
    /// `append(_:)` sees the new request.
    func set(
        _ newRequest: SFSpeechAudioBufferRecognitionRequest?,
        endPrevious: Bool = false,
        cancelPreviousTask: SFSpeechRecognitionTask? = nil
    ) {
        let boxedRequest = SendableSpeechRequest(request: newRequest)
        let boxedTask = SendableSpeechTask(task: cancelPreviousTask)
        queue.async { [self] in
            if endPrevious {
                self.request?.endAudio()
            }
            boxedTask.task?.cancel()
            self.request = boxedRequest.request
            self.buffering = false
            let queued = self.pending
            self.pending.removeAll(keepingCapacity: false)
            if let req = boxedRequest.request {
                for buffer in queued {
                    req.append(buffer)
                }
            }
        }
    }

    /// Atomically detach the retiring request, call `endAudio()` on the same serial queue so zero
    /// `append(_:)` calls can ever execute after `endAudio()`, cancel the retiring task if given,
    /// and begin buffering incoming PCM frames into a bounded ring (max 24 frames).
    func retireAndBeginBuffering(cancelTask: SFSpeechRecognitionTask? = nil) {
        let boxedTask = SendableSpeechTask(task: cancelTask)
        queue.async { [self] in
            let old = self.request
            self.request = nil
            self.buffering = true
            self.pending.removeAll(keepingCapacity: true)
            old?.endAudio()
            boxedTask.task?.cancel()
        }
    }

    /// Detach any active request, stop buffering, discard pending frames, and end audio on the
    /// same serial queue after all previously enqueued `append(_:)` calls complete.
    func retireAndEndAudio(
        fallbackRequest: SFSpeechAudioBufferRecognitionRequest? = nil,
        cancelTask: SFSpeechRecognitionTask? = nil
    ) {
        let boxedFallback = SendableSpeechRequest(request: fallbackRequest)
        let boxedTask = SendableSpeechTask(task: cancelTask)
        queue.async { [self] in
            let old = self.request
            self.request = nil
            self.buffering = false
            self.pending.removeAll(keepingCapacity: false)
            if let old {
                old.endAudio()
            } else {
                boxedFallback.request?.endAudio()
            }
            boxedTask.task?.cancel()
        }
    }

    func append(_ buffer: AVAudioPCMBuffer) {
        // AVAudioEngine reuses the tap buffer once the callback returns; copy synchronously
        // before handing off to the FIFO serial queue.
        guard let copy = DictationController.copyPCMBuffer(buffer) else { return }
        let boxed = SendablePCMBuffer(buffer: copy)
        queue.async { [self] in
            if let req = self.request {
                req.append(boxed.buffer)
                return
            }
            if self.buffering {
                if self.pending.count >= Self.maxPendingBuffers {
                    self.pending.removeFirst()
                }
                self.pending.append(boxed.buffer)
            }
        }
    }
}

/// Adaptive noise-floor speech vs callback tracker so a silently wedged `SFSpeechRecognitionTask`
/// is healed without false-triggering on room noise, and forgotten sessions auto-stop after
/// continuous silence.
private final class SpeechActivityTracker: @unchecked Sendable {
    private struct State {
        var noiseFloor: Double = 0.08
        var lastVoiceNs: UInt64 = 0
        var voiceStreakStartNs: UInt64 = 0
        var voiceSamples: Int = 0
        var lastCallbackNs: UInt64 = 0
        var segmentStartNs: UInt64 = 0
        var lastNonSilentNs: UInt64 = 0
        var consecutiveWatchdogRestarts: Int = 0
    }

    private static let backoffThresholdsNs: [UInt64] = [
        3_000_000_000,
        6_000_000_000,
        15_000_000_000
    ]
    private static let maxConsecutiveWatchdogRestarts = 2
    private static let minSustainedVoiceSamples = 4

    private let lock = OSAllocatedUnfairLock<State>(initialState: State())

    func reset() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.noiseFloor = 0.08
            state.lastVoiceNs = 0
            state.voiceStreakStartNs = 0
            state.voiceSamples = 0
            state.lastCallbackNs = now
            state.segmentStartNs = now
            state.lastNonSilentNs = now
            state.consecutiveWatchdogRestarts = 0
        }
    }

    func recordSegmentStart() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.segmentStartNs = now
            state.voiceStreakStartNs = 0
            state.voiceSamples = 0
        }
    }

    func recordWatchdogRestart() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.consecutiveWatchdogRestarts += 1
            state.segmentStartNs = now
            state.voiceStreakStartNs = 0
            state.voiceSamples = 0
        }
    }

    func recordTranscript() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.lastCallbackNs = now
            state.lastNonSilentNs = now
            state.voiceStreakStartNs = 0
            state.voiceSamples = 0
            state.consecutiveWatchdogRestarts = 0
        }
    }

    func recordRms(_ rms: Double) {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            let voiceThreshold = max(0.28, state.noiseFloor + 0.16)
            if rms < state.noiseFloor + 0.10 {
                let alpha = rms < state.noiseFloor ? 0.08 : 0.03
                state.noiseFloor = max(0.0, min(0.50, state.noiseFloor + alpha * (rms - state.noiseFloor)))
            }
            if rms >= voiceThreshold {
                if state.voiceStreakStartNs == 0
                    || (state.lastVoiceNs > 0 && now >= state.lastVoiceNs && (now - state.lastVoiceNs) > 1_400_000_000) {
                    state.voiceStreakStartNs = now
                    state.voiceSamples = 1
                } else {
                    state.voiceSamples += 1
                }
                state.lastVoiceNs = now
                state.lastNonSilentNs = now
            } else if state.lastVoiceNs > 0 && now >= state.lastVoiceNs && (now - state.lastVoiceNs) > 1_400_000_000 {
                state.voiceStreakStartNs = 0
                state.voiceSamples = 0
            }
        }
    }

    func isStalled() -> Bool {
        let now = DispatchTime.now().uptimeNanoseconds
        return lock.withLock { state in
            guard state.consecutiveWatchdogRestarts < Self.maxConsecutiveWatchdogRestarts else {
                return false
            }
            let idx = min(state.consecutiveWatchdogRestarts, Self.backoffThresholdsNs.count - 1)
            let thresholdNs = Self.backoffThresholdsNs[idx]
            guard state.voiceStreakStartNs > 0,
                  state.voiceSamples >= Self.minSustainedVoiceSamples,
                  state.lastVoiceNs > 0,
                  now >= state.lastVoiceNs,
                  (now - state.lastVoiceNs) < 1_000_000_000,
                  now >= state.voiceStreakStartNs,
                  (now - state.voiceStreakStartNs) >= thresholdNs,
                  now >= state.segmentStartNs,
                  (now - state.segmentStartNs) >= thresholdNs else {
                return false
            }
            return state.lastCallbackNs < state.voiceStreakStartNs
        }
    }

    func isAutoIdleExpired(timeoutNs: UInt64) -> Bool {
        let now = DispatchTime.now().uptimeNanoseconds
        return lock.withLock { state in
            state.lastNonSilentNs > 0
                && now >= state.lastNonSilentNs
                && (now - state.lastNonSilentNs) >= timeoutNs
        }
    }

    func hadRecentVoice(withinNs: UInt64 = 1_200_000_000) -> Bool {
        let now = DispatchTime.now().uptimeNanoseconds
        return lock.withLock { state in
            state.lastVoiceNs > 0
                && now >= state.lastVoiceNs
                && (now - state.lastVoiceNs) <= withinNs
        }
    }
}

/// Lock-based ~12 Hz throttle for microphone level events from the audio render thread.
private final class LevelThrottle: @unchecked Sendable {
    private let minIntervalNs: UInt64
    private let lastEmitNs = OSAllocatedUnfairLock<UInt64>(initialState: 0)

    init(minIntervalNs: UInt64 = 80_000_000) {
        self.minIntervalNs = minIntervalNs
    }

    func reset() {
        lastEmitNs.withLock { $0 = 0 }
    }

    func shouldEmit() -> Bool {
        let now = DispatchTime.now().uptimeNanoseconds
        return lastEmitNs.withLock { last in
            if now >= last && (now - last) >= minIntervalNs {
                last = now
                return true
            }
            return false
        }
    }
}

/// Thread-safe 16 kHz mono Float32 sample accumulator for real-time rolling Parakeet TDT v3
/// inference, converting hardware PCM buffers off the real-time audio tap on a serial queue.
private final class ParakeetAudioAccumulator: @unchecked Sendable {
    private struct State {
        var samples: [Float] = []
        var newSamplesSinceSnapshot: Int = 0
        var active: Bool = true
    }

    private static let maxBufferedSamples = 16_000 * 16 // 16 s safety cap
    private let queue = DispatchQueue(
        label: "io.github.testyfishy.omg.dictation.parakeet.audio",
        qos: .userInteractive
    )
    private let converter = AudioConverter(sampleRate: 16_000)
    private let lock = OSAllocatedUnfairLock<State>(initialState: State())

    func append(_ buffer: AVAudioPCMBuffer) {
        guard let copy = DictationController.copyPCMBuffer(buffer) else { return }
        let box = SendablePCMBuffer(buffer: copy)
        queue.async { [self] in
            let isActive = lock.withLock { $0.active }
            guard isActive else { return }
            guard let mono16k = try? converter.resampleBuffer(box.buffer), !mono16k.isEmpty else {
                return
            }
            lock.withLock { state in
                guard state.active else { return }
                state.samples.append(contentsOf: mono16k)
                state.newSamplesSinceSnapshot += mono16k.count
                if state.samples.count > Self.maxBufferedSamples {
                    let overflow = state.samples.count - Self.maxBufferedSamples
                    state.samples.removeFirst(overflow)
                }
            }
        }
    }

    func snapshot(markConsumed: Bool) -> (samples: [Float], newSamples: Int) {
        lock.withLock { state in
            let copy = state.samples
            let fresh = state.newSamplesSinceSnapshot
            if markConsumed {
                state.newSamplesSinceSnapshot = 0
            }
            return (copy, fresh)
        }
    }

    func dropPrefix(_ count: Int) {
        guard count > 0 else { return }
        lock.withLock { state in
            let clamped = min(count, state.samples.count)
            if clamped > 0 {
                state.samples.removeFirst(clamped)
            }
        }
    }

    func drainAndStop() async -> [Float] {
        await withCheckedContinuation { (cont: CheckedContinuation<[Float], Never>) in
            queue.async { [self] in
                let remaining = lock.withLock { state -> [Float] in
                    state.active = false
                    let out = state.samples
                    state.samples.removeAll(keepingCapacity: false)
                    state.newSamplesSinceSnapshot = 0
                    return out
                }
                cont.resume(returning: remaining)
            }
        }
    }

    func cancel() {
        lock.withLock { state in
            state.active = false
            state.samples.removeAll(keepingCapacity: false)
            state.newSamplesSinceSnapshot = 0
        }
    }
}

/// Monotonic + throttled progress tracker shared across FluidAudio's download callback queue.
private final class MonotonicDownloadTracker: @unchecked Sendable {
    private struct State {
        var progress: Double = 0.0
        var phase: String = "listing"
        var lastEmitNs: UInt64 = 0
    }

    private let state = OSAllocatedUnfairLock<State>(initialState: State())

    func update(fraction: Double, phase: String) -> (shouldEmit: Bool, progress: Double, phase: String) {
        let clamped = min(max(fraction, 0.0), 0.99)
        let now = DispatchTime.now().uptimeNanoseconds
        return state.withLock { s in
            let monotonic = max(s.progress, clamped)
            let phaseChanged = (s.phase != phase)
            let elapsed = now >= s.lastEmitNs ? (now - s.lastEmitNs) : 0
            let delta = monotonic - s.progress
            s.progress = monotonic
            s.phase = phase
            if phaseChanged || delta >= 0.01 || elapsed >= 120_000_000 {
                s.lastEmitNs = now
                return (true, monotonic, phase)
            }
            return (false, monotonic, phase)
        }
    }

    func snapshot() -> (progress: Double, phase: String) {
        state.withLock { ($0.progress, $0.phase) }
    }
}

// MARK: - Core Dictation Controller Actor

private actor DictationController {
    private enum State: String {
        case idle
        case starting
        case listening
        case finalizing
    }

    private struct SavedAudioSessionState {
        let category: AVAudioSession.Category
        let mode: AVAudioSession.Mode
        let options: AVAudioSession.CategoryOptions
    }

    private static let autoIdleTimeoutNs: UInt64 = 75_000_000_000

    nonisolated let emitter = WeakDictationEmitter()

    // Session state
    private var state: State = .idle
    private var activeEngine: String?
    private var sessionId: UInt64 = 0

    // Audio engine state
    private var audioEngine: AVAudioEngine?
    private var audioSessionActivated = false
    private var savedAudioSessionState: SavedAudioSessionState?
    private let levelThrottle = LevelThrottle()

    // Apple SFSpeechRecognizer state
    private let appleSink = AppleAudioRequestSink()
    private let speechActivity = SpeechActivityTracker()
    private var appleLocale: Locale = Locale.current
    private var appleRecognizer: SFSpeechRecognizer?
    private var appleRequest: SFSpeechAudioBufferRecognitionRequest?
    private var appleTask: SFSpeechRecognitionTask?
    private var appleRolloverTask: Task<Void, Never>?
    private var appleRestartTask: Task<Void, Never>?
    private var appleWatchdogTask: Task<Void, Never>?
    private var consecutiveAppleErrors = 0
    private var appleSegmentGeneration: UInt64 = 0
    private var lastApplePartialNs: UInt64 = 0
    private var accumulatedConfirmed: String = ""
    private var currentVolatile: String = ""
    private var appleStopContinuation: CheckedContinuation<String, Never>?
    private var appleStopTimeoutTask: Task<Void, Never>?

    // Parakeet (FluidAudio) state
    private var loadedParakeetModels: AsrModels?
    private var cachedParakeetSizeMb: Int?
    private var parakeetIdleUnloadTask: Task<Void, Never>?
    private var parakeetDownloadTask: Task<Void, Error>?
    private var parakeetDownloadTracker: MonotonicDownloadTracker?
    private var parakeetDownloading = false
    private var parakeetDownloadCancelledByDelete = false
    private var parakeetAsrManager: AsrManager?
    private var parakeetDecoderLayers: Int = 2
    private var parakeetAccumulator: ParakeetAudioAccumulator?
    private var parakeetDecodeTask: Task<Void, Never>?
    private var parakeetCommittedText: String = ""
    private var parakeetPrevWindowText: String = ""
    private var parakeetSegmentId: Int = 1
    private var latestParakeetFullText: String = ""

    // Coalesce concurrent stop() callers
    private var pendingStopWaiters: [CheckedContinuation<String, Never>] = []

    init() {}

    // MARK: - Status & Permissions

    func getStatus() -> DictationStatusSnapshot {
        let parakeetSupported = Self.isParakeetSupported()
        let cacheDir = AsrModels.defaultCacheDirectory(for: .v3)
        let downloaded = parakeetSupported && AsrModels.modelsExist(at: cacheDir, version: .v3)
        if downloaded {
            Self.excludeParakeetCacheFromBackup(cacheDir)
        }

        let progress: Double
        let phase: String?
        if parakeetDownloading {
            let snap = parakeetDownloadTracker?.snapshot() ?? (progress: 0.0, phase: "listing")
            progress = snap.progress
            phase = snap.phase
        } else if downloaded {
            progress = 1.0
            phase = "ready"
        } else {
            progress = 0.0
            phase = nil
        }

        let sizeMb: Int?
        if parakeetSupported {
            if downloaded {
                if let cached = cachedParakeetSizeMb {
                    sizeMb = cached
                } else {
                    let computed = Self.directorySizeMb(at: cacheDir) ?? 600
                    cachedParakeetSizeMb = computed
                    sizeMb = computed
                }
            } else {
                cachedParakeetSizeMb = nil
                sizeMb = 600
            }
        } else {
            cachedParakeetSizeMb = nil
            sizeMb = nil
        }

        return DictationStatusSnapshot(
            supported: true,
            platform: "ios",
            engines: parakeetSupported ? ["apple", "parakeet"] : ["apple"],
            defaultEngine: "apple",
            activeEngine: state == .idle ? nil : activeEngine,
            state: state.rawValue,
            microphonePermission: Self.microphonePermissionString(),
            speechPermission: Self.speechPermissionString(),
            parakeetSupported: parakeetSupported,
            parakeetDownloaded: downloaded,
            parakeetDownloading: parakeetDownloading,
            parakeetProgress: progress,
            parakeetPhase: phase,
            parakeetSizeMb: sizeMb
        )
    }

    func requestPermissions(engine: String) async -> DictationPermissionSnapshot {
        if AVAudioApplication.shared.recordPermission == .undetermined {
            _ = await AVAudioApplication.requestRecordPermission()
        }
        // Parakeet runs 100% via CoreML on raw microphone audio and does NOT require
        // Apple's Speech Recognition permission.
        if engine != "parakeet" && SFSpeechRecognizer.authorizationStatus() == .notDetermined {
            _ = await Self.requestSpeechAuthorization()
        }
        return DictationPermissionSnapshot(
            microphone: Self.microphonePermissionString(),
            speech: Self.speechPermissionString()
        )
    }

    // MARK: - Parakeet Model Lifecycle

    func prepareModel(engine: String) async throws -> DictationStatusSnapshot {
        guard engine == "parakeet" else {
            throw DictationPluginError(code: "INVALID_ENGINE", message: "Only the 'parakeet' engine requires a downloadable model.")
        }
        guard Self.isParakeetSupported() else {
            throw DictationPluginError(code: "UNSUPPORTED", message: "Parakeet on-device dictation requires iOS 17 or newer.")
        }

        if let existingTask = parakeetDownloadTask {
            try await existingTask.value
            return getStatus()
        }

        let dir = AsrModels.defaultCacheDirectory(for: .v3)
        Self.excludeParakeetCacheFromBackup(dir)

        parakeetIdleUnloadTask?.cancel()
        parakeetIdleUnloadTask = nil
        cachedParakeetSizeMb = nil

        let tracker = MonotonicDownloadTracker()
        parakeetDownloadTracker = tracker
        parakeetDownloading = true
        parakeetDownloadCancelledByDelete = false
        emitter.emit(.downloadProgress(progress: 0.0, phase: "listing"))
        emitter.emit(.modelState(downloaded: false, downloading: true, sizeMb: nil))

        let emitterRef = emitter
        let task = Task<Void, Error> {
            // Download + compile + verify cleanly, then drop the CoreML handles immediately so
            // downloading from Settings does not pin ~600 MB in RAM while idle.
            _ = try await AsrModels.downloadAndLoad(
                to: dir,
                version: .v3,
                progressHandler: { progress in
                    let phaseStr: String
                    switch progress.phase {
                    case .listing:
                        phaseStr = "listing"
                    case .downloading:
                        phaseStr = "downloading"
                    case .compiling:
                        phaseStr = "compiling"
                    }
                    let update = tracker.update(fraction: progress.fractionCompleted, phase: phaseStr)
                    if update.shouldEmit {
                        emitterRef.emit(.downloadProgress(progress: update.progress, phase: update.phase))
                    }
                }
            )
            Self.excludeParakeetCacheFromBackup(dir)
        }
        parakeetDownloadTask = task

        do {
            try await task.value
            if parakeetDownloadCancelledByDelete || Task.isCancelled {
                parakeetDownloadTask = nil
                parakeetDownloadTracker = nil
                parakeetDownloading = false
                parakeetDownloadCancelledByDelete = false
                cachedParakeetSizeMb = nil
                loadedParakeetModels = nil
                emitter.emit(.modelState(downloaded: false, downloading: false, sizeMb: nil))
                throw DictationPluginError(code: "DOWNLOAD_CANCELLED", message: "Parakeet model download was cancelled.")
            }
            parakeetDownloadTask = nil
            parakeetDownloadTracker = nil
            parakeetDownloading = false
            // Do not pin ~600 MB of CoreML weights in RAM while idle after Settings download.
            loadedParakeetModels = nil
            Self.excludeParakeetCacheFromBackup(dir)
            let computedSizeMb = Self.directorySizeMb(at: dir) ?? 600
            cachedParakeetSizeMb = computedSizeMb
            emitter.emit(.downloadProgress(progress: 1.0, phase: "ready"))
            emitter.emit(.modelState(downloaded: true, downloading: false, sizeMb: computedSizeMb))
            return getStatus()
        } catch {
            let wasDeleted = parakeetDownloadCancelledByDelete
            parakeetDownloadTask = nil
            parakeetDownloadTracker = nil
            parakeetDownloading = false
            parakeetDownloadCancelledByDelete = false
            cachedParakeetSizeMb = nil
            loadedParakeetModels = nil
            emitter.emit(.modelState(downloaded: false, downloading: false, sizeMb: nil))
            if wasDeleted || Task.isCancelled || error is CancellationError {
                throw DictationPluginError(code: "DOWNLOAD_CANCELLED", message: "Parakeet model download was cancelled.")
            }
            emitter.emit(.error(
                code: "MODEL_DOWNLOAD_FAILED",
                message: error.localizedDescription,
                recoverable: true
            ))
            throw DictationPluginError(code: "MODEL_DOWNLOAD_FAILED", message: error.localizedDescription)
        }
    }

    func deleteModel(engine: String) async throws -> DictationStatusSnapshot {
        guard engine == "parakeet" else {
            throw DictationPluginError(code: "INVALID_ENGINE", message: "Only the 'parakeet' model can be deleted.")
        }

        if activeEngine == "parakeet" && state != .idle {
            await cancel()
        }

        if let task = parakeetDownloadTask {
            parakeetDownloadCancelledByDelete = true
            task.cancel()
            _ = try? await task.value
            parakeetDownloadTask = nil
            parakeetDownloadTracker = nil
            parakeetDownloading = false
        }

        parakeetIdleUnloadTask?.cancel()
        parakeetIdleUnloadTask = nil
        loadedParakeetModels = nil
        cachedParakeetSizeMb = nil

        let dir = AsrModels.defaultCacheDirectory(for: .v3)
        if FileManager.default.fileExists(atPath: dir.path) {
            try FileManager.default.removeItem(at: dir)
        }
        emitter.emit(.modelState(downloaded: false, downloading: false, sizeMb: nil))
        return getStatus()
    }

    func releaseIdleParakeetModels() {
        guard state == .idle else { return }
        parakeetIdleUnloadTask?.cancel()
        parakeetIdleUnloadTask = nil
        loadedParakeetModels = nil
    }

    private func scheduleParakeetIdleUnload() {
        parakeetIdleUnloadTask?.cancel()
        parakeetIdleUnloadTask = nil
        guard loadedParakeetModels != nil else { return }
        parakeetIdleUnloadTask = Task { [weak self] in
            // Keep CoreML models warm for 5 minutes between foreground dictations for instant
            // restarts (still evicted immediately on memory warnings and app backgrounding).
            try? await Task.sleep(for: .seconds(300))
            guard !Task.isCancelled else { return }
            await self?.releaseIdleParakeetModels()
        }
    }

    // MARK: - Start / Stop / Cancel

    func start(engine: String, locale: String?) async throws -> String {
        guard state == .idle else {
            throw DictationPluginError(code: "ALREADY_ACTIVE", message: "Dictation is already running.")
        }
        guard engine == "apple" || engine == "parakeet" else {
            throw DictationPluginError(code: "INVALID_ENGINE", message: "Unsupported iOS dictation engine '\(engine)'.")
        }
        guard AVAudioApplication.shared.recordPermission == .granted else {
            throw DictationPluginError(
                code: "PERMISSION_DENIED",
                message: "Microphone permission is required for local voice dictation."
            )
        }
        if engine == "apple" {
            guard SFSpeechRecognizer.authorizationStatus() == .authorized else {
                throw DictationPluginError(
                    code: "PERMISSION_DENIED",
                    message: "Speech recognition permission is required for Apple on-device dictation."
                )
            }
        } else {
            guard Self.isParakeetSupported() else {
                throw DictationPluginError(
                    code: "UNSUPPORTED",
                    message: "Parakeet on-device dictation requires iOS 17 or newer."
                )
            }
            let dir = AsrModels.defaultCacheDirectory(for: .v3)
            guard AsrModels.modelsExist(at: dir, version: .v3) else {
                throw DictationPluginError(
                    code: "MODEL_NOT_DOWNLOADED",
                    message: "Parakeet model is not downloaded yet. Download the model first to use Parakeet dictation."
                )
            }
        }

        parakeetIdleUnloadTask?.cancel()
        parakeetIdleUnloadTask = nil

        sessionId &+= 1
        let currentSession = sessionId
        state = .starting
        activeEngine = engine
        accumulatedConfirmed = ""
        currentVolatile = ""
        latestParakeetFullText = ""
        lastApplePartialNs = 0
        levelThrottle.reset()
        emitter.emit(.state(state: State.starting.rawValue, engine: engine))

        do {
            if engine == "apple" {
                try startAppleSession(sessionId: currentSession, localeIdentifier: locale)
            } else {
                try await startParakeetSession(sessionId: currentSession)
            }
            guard sessionId == currentSession && state == .starting else {
                throw DictationPluginError(code: "CANCELLED", message: "Dictation was cancelled while starting.")
            }
            state = .listening
            emitter.emit(.state(state: State.listening.rawValue, engine: engine))
            return engine
        } catch let err as DictationPluginError {
            await cleanupAfterFailedStart(sessionId: currentSession)
            throw err
        } catch {
            await cleanupAfterFailedStart(sessionId: currentSession)
            throw DictationPluginError(code: "START_FAILED", message: error.localizedDescription)
        }
    }

    func stop() async -> String {
        switch state {
        case .idle:
            return ""
        case .finalizing:
            return await withCheckedContinuation { continuation in
                pendingStopWaiters.append(continuation)
            }
        case .starting:
            let engine = activeEngine ?? "apple"
            await cancel()
            emitter.emit(.final(engine: engine, text: ""))
            return ""
        case .listening:
            break
        }

        let engine = activeEngine ?? "apple"
        let currentSession = sessionId
        state = .finalizing
        emitter.emit(.state(state: State.finalizing.rawValue, engine: engine))

        let finalText: String
        if engine == "apple" {
            finalText = await stopAppleSession(sessionId: currentSession)
        } else {
            finalText = await stopParakeetSession(sessionId: currentSession)
        }

        // If cancel() preempted us while awaiting finalization, cancel() already transitioned
        // to idle and resumed waiters.
        if sessionId != currentSession {
            return ""
        }

        deactivateAudioSession()
        state = .idle
        activeEngine = nil
        accumulatedConfirmed = ""
        currentVolatile = ""
        latestParakeetFullText = ""
        lastApplePartialNs = 0
        scheduleParakeetIdleUnload()

        emitter.emit(.final(engine: engine, text: finalText))
        emitter.emit(.state(state: State.idle.rawValue, engine: nil))

        let waiters = pendingStopWaiters
        pendingStopWaiters.removeAll()
        for waiter in waiters {
            waiter.resume(returning: finalText)
        }
        return finalText
    }

    func cancel() async {
        let wasActive = (state != .idle)
        sessionId &+= 1
        appleSegmentGeneration &+= 1

        stopAudioEngine()

        // Clean up Apple recognizer resources
        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        appleRestartTask?.cancel()
        appleRestartTask = nil
        appleWatchdogTask?.cancel()
        appleWatchdogTask = nil
        consecutiveAppleErrors = 0
        lastApplePartialNs = 0
        appleStopTimeoutTask?.cancel()
        appleStopTimeoutTask = nil
        let oldRequest = appleRequest
        let oldTask = appleTask
        appleRequest = nil
        appleTask = nil
        appleRecognizer = nil
        appleSink.retireAndEndAudio(fallbackRequest: oldRequest, cancelTask: oldTask)

        if let cont = appleStopContinuation {
            appleStopContinuation = nil
            cont.resume(returning: "")
        }

        // Clean up Parakeet resources
        parakeetDecodeTask?.cancel()
        parakeetDecodeTask = nil
        parakeetAccumulator?.cancel()
        parakeetAccumulator = nil
        if let manager = parakeetAsrManager {
            parakeetAsrManager = nil
            await manager.cleanup()
        }
        parakeetCommittedText = ""
        parakeetPrevWindowText = ""
        parakeetSegmentId = 1

        deactivateAudioSession()

        state = .idle
        activeEngine = nil
        accumulatedConfirmed = ""
        currentVolatile = ""
        latestParakeetFullText = ""
        scheduleParakeetIdleUnload()

        let waiters = pendingStopWaiters
        pendingStopWaiters.removeAll()
        for waiter in waiters {
            waiter.resume(returning: "")
        }

        if wasActive {
            emitter.emit(.state(state: State.idle.rawValue, engine: nil))
        }
    }

    func handleLifecycleInterruption(reason: String) async {
        guard state == .listening || state == .starting else { return }
        if state == .listening {
            _ = await stop()
        } else {
            await cancel()
        }
        emitter.emit(.error(
            code: "INTERRUPTED",
            message: reason == "background"
                ? "Dictation stopped because the app moved to the background."
                : "Dictation stopped due to an audio session interruption.",
            recoverable: true
        ))
    }

    // MARK: - Apple On-Device SFSpeechRecognizer Engine

    private func startAppleSession(sessionId: UInt64, localeIdentifier: String?) throws {
        let resolvedLocale: Locale
        if let raw = localeIdentifier?.trimmingCharacters(in: .whitespacesAndNewlines), !raw.isEmpty {
            resolvedLocale = Locale(identifier: raw)
        } else {
            resolvedLocale = Locale.current
        }

        guard let recognizer = SFSpeechRecognizer(locale: resolvedLocale) ?? SFSpeechRecognizer() else {
            throw DictationPluginError(
                code: "RECOGNIZER_UNAVAILABLE",
                message: "Speech recognizer is unavailable for the selected language."
            )
        }
        guard recognizer.isAvailable else {
            throw DictationPluginError(
                code: "RECOGNIZER_UNAVAILABLE",
                message: "Apple speech recognition is currently unavailable."
            )
        }
        // Strictly enforce on-device recognition to honor the zero-cloud privacy guarantee.
        guard recognizer.supportsOnDeviceRecognition else {
            let msg = "On-device Apple dictation is not available for \(resolvedLocale.identifier) yet. Enable Dictation in iOS Settings > General > Keyboard (or download the language) or switch to Parakeet (Hex) for offline dictation."
            emitter.emit(.error(code: "ON_DEVICE_UNAVAILABLE", message: msg, recoverable: false))
            throw DictationPluginError(code: "ON_DEVICE_UNAVAILABLE", message: msg)
        }

        try activateAudioSession()

        appleLocale = resolvedLocale
        appleRecognizer = recognizer
        consecutiveAppleErrors = 0
        speechActivity.reset()
        try beginAppleRecognitionSegment(sessionId: sessionId)

        let engine = AVAudioEngine()
        let inputNode = engine.inputNode
        let hwFormat = inputNode.outputFormat(forBus: 0)
        guard hwFormat.sampleRate > 0 && hwFormat.channelCount > 0 else {
            throw DictationPluginError(
                code: "AUDIO_INPUT_UNAVAILABLE",
                message: "No active microphone input format is available."
            )
        }

        let sink = appleSink
        let throttle = levelThrottle
        let activity = speechActivity
        // Passing format: nil taps the input node's native hardware format without throwing on Bluetooth HFP routes.
        // Compute RMS locally at ~12 Hz ONLY for the native speech activity / silence tracker (do not bridge unused level events).
        inputNode.installTap(onBus: 0, bufferSize: 1024, format: nil) { buffer, _ in
            sink.append(buffer)
            if throttle.shouldEmit() {
                let rms = DictationController.computeNormalizedRms(buffer)
                activity.recordRms(rms)
            }
        }

        engine.prepare()
        try engine.start()
        audioEngine = engine

        // Periodic watchdog: heals silently wedged SFSpeechRecognitionTask after sustained voice
        // (with adaptive noise floor + backoff + restart cap) and auto-stops after 75s of continuous silence.
        appleWatchdogTask?.cancel()
        appleWatchdogTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(1))
                guard !Task.isCancelled else { break }
                await self?.checkAppleSpeechWatchdog(sessionId: sessionId)
            }
        }
    }

    private func beginAppleRecognitionSegment(
        sessionId: UInt64,
        endPrevious: Bool = false,
        cancelPreviousTask: SFSpeechRecognitionTask? = nil
    ) throws {
        guard let recognizer = appleRecognizer else {
            throw DictationPluginError(code: "RECOGNIZER_UNAVAILABLE", message: "Speech recognizer was released.")
        }

        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        speechActivity.recordSegmentStart()
        lastApplePartialNs = 0

        appleSegmentGeneration &+= 1
        let gen = appleSegmentGeneration

        let request = SFSpeechAudioBufferRecognitionRequest()
        request.shouldReportPartialResults = true
        request.addsPunctuation = true
        request.taskHint = .dictation
        request.requiresOnDeviceRecognition = true

        appleRequest = request
        appleSink.set(request, endPrevious: endPrevious, cancelPreviousTask: cancelPreviousTask)

        let task = recognizer.recognitionTask(with: request) { [weak self] result, error in
            let text = result?.bestTranscription.formattedString
            let isFinal = result?.isFinal ?? false
            let nsErr = error as NSError?
            let errDomain = nsErr?.domain
            let errCode = nsErr?.code
            let errDesc = error?.localizedDescription
            guard let self else { return }
            Task {
                await self.handleAppleRecognitionCallback(
                    sessionId: sessionId,
                    generation: gen,
                    text: text,
                    isFinal: isFinal,
                    errorDomain: errDomain,
                    errorCode: errCode,
                    errorDescription: errDesc
                )
            }
        }
        appleTask = task

        // Proactively roll over before Apple's ~60s per-task duration limit so continuous
        // multi-paragraph dictation stays uninterrupted.
        appleRolloverTask = Task { [weak self] in
            try? await Task.sleep(for: .seconds(52))
            guard !Task.isCancelled else { return }
            await self?.triggerAppleRollover(sessionId: sessionId, generation: gen)
        }
    }

    private func triggerAppleRollover(sessionId: UInt64, generation: UInt64) {
        guard self.sessionId == sessionId,
              self.appleSegmentGeneration == generation,
              state == .listening else { return }
        // Fold current hypothesis immediately and swap the audio sink to a brand new request
        // while ending the retiring request on the same FIFO serial queue so zero speech is dropped.
        let retiringRequest = appleRequest
        let retiringTask = appleTask
        if !currentVolatile.isEmpty {
            accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
            currentVolatile = ""
            emitter.emit(.partial(
                engine: "apple",
                segmentId: Int(generation),
                confirmed: accumulatedConfirmed,
                volatile: "",
                fullText: accumulatedConfirmed,
                isFinal: true
            ))
        }
        do {
            try beginAppleRecognitionSegment(
                sessionId: sessionId,
                endPrevious: true,
                cancelPreviousTask: retiringTask
            )
        } catch {
            appleSegmentGeneration &+= 1
            appleRequest = nil
            appleTask = nil
            appleSink.retireAndEndAudio(fallbackRequest: retiringRequest, cancelTask: retiringTask)
            emitter.emit(.error(
                code: "ROLLOVER_FAILED",
                message: error.localizedDescription,
                recoverable: false
            ))
            Task { await self.cancel() }
        }
    }

    private func handleAppleRecognitionCallback(
        sessionId: UInt64,
        generation: UInt64,
        text: String?,
        isFinal: Bool,
        errorDomain: String?,
        errorCode: Int?,
        errorDescription: String?
    ) {
        guard self.sessionId == sessionId,
              self.appleSegmentGeneration == generation,
              state == .listening || state == .finalizing else {
            return
        }

        if let rawText = text {
            let trimmed = rawText.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty {
                consecutiveAppleErrors = 0
                speechActivity.recordTranscript()
            }
            if isFinal {
                let segmentText = trimmed.isEmpty ? currentVolatile : trimmed
                let merged = Self.joinTranscript(accumulatedConfirmed, segmentText)
                accumulatedConfirmed = merged
                currentVolatile = ""
                lastApplePartialNs = 0

                if state == .finalizing {
                    completeAppleStop(with: merged)
                    return
                }

                emitter.emit(.partial(
                    engine: "apple",
                    segmentId: Int(generation),
                    confirmed: accumulatedConfirmed,
                    volatile: "",
                    fullText: accumulatedConfirmed,
                    isFinal: true
                ))

                // Advance generation BEFORE retiring so any late cancellation callback from the
                // retired task is rejected by the generation guard and never clears buffered audio.
                appleSegmentGeneration &+= 1
                let oldTask = appleTask
                appleTask = nil
                appleRequest = nil
                appleRolloverTask?.cancel()
                appleRolloverTask = nil
                appleSink.retireAndBeginBuffering(cancelTask: oldTask)

                appleRestartTask?.cancel()
                appleRestartTask = Task { [weak self] in
                    try? await Task.sleep(for: .milliseconds(120))
                    guard !Task.isCancelled else { return }
                    await self?.restartAppleSegmentAfterError(sessionId: sessionId, recreateRecognizer: false)
                }
                return
            } else {
                // On iOS 17+, on-device SFSpeechRecognizer can silently reset `formattedString`
                // after a pause (either to "" or directly to the opening words of the next sentence)
                // without emitting `isFinal = true`. Preserve the previous utterance in
                // `accumulatedConfirmed` so continuous multi-clause dictation never stalls.
                if trimmed.isEmpty {
                    if !currentVolatile.isEmpty {
                        accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                        currentVolatile = ""
                        lastApplePartialNs = 0
                        emitter.emit(.partial(
                            engine: "apple",
                            segmentId: Int(generation),
                            confirmed: accumulatedConfirmed,
                            volatile: "",
                            fullText: accumulatedConfirmed,
                            isFinal: true
                        ))
                    }
                    return
                }
                let nowNs = DispatchTime.now().uptimeNanoseconds
                let elapsedNs: UInt64 = (lastApplePartialNs > 0 && nowNs >= lastApplePartialNs)
                    ? (nowNs - lastApplePartialNs)
                    : 0
                if !currentVolatile.isEmpty && Self.didAppleUtteranceReset(
                    previous: currentVolatile,
                    next: trimmed,
                    elapsedNs: elapsedNs
                ) {
                    accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                }
                lastApplePartialNs = nowNs
                currentVolatile = trimmed
                let full = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                emitter.emit(.partial(
                    engine: "apple",
                    segmentId: Int(generation),
                    confirmed: accumulatedConfirmed,
                    volatile: currentVolatile,
                    fullText: full,
                    isFinal: false
                ))
            }
        }

        if let errorDescription {
            if state == .finalizing {
                let merged = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                accumulatedConfirmed = merged
                currentVolatile = ""
                completeAppleStop(with: merged)
                return
            }

            // Benign silence / no-speech timeouts occur normally whenever the user pauses to think
            // between clauses — NEVER abort dictation on silence; simply restart the next turn.
            let isBenignSilence =
                errorDomain == "kAFAssistantErrorDomain" && (errorCode == 1110 || errorCode == 203)
            let isTransientLimit =
                (errorDomain == "kAFAssistantErrorDomain" && (errorCode == 209 || errorCode == 216 || errorCode == 301 || errorCode == 1101 || errorCode == 1107 || errorCode == 1700))
                || (errorDomain == "SFSpeechErrorDomain" && (errorCode == 1 || errorCode == 4))

            if isBenignSilence || isTransientLimit {
                if !currentVolatile.isEmpty {
                    accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                    currentVolatile = ""
                    emitter.emit(.partial(
                        engine: "apple",
                        segmentId: Int(generation),
                        confirmed: accumulatedConfirmed,
                        volatile: "",
                        fullText: accumulatedConfirmed,
                        isFinal: true
                    ))
                }
                lastApplePartialNs = 0
                // Advance generation BEFORE retiring so late cancellation callbacks cannot re-enter.
                appleSegmentGeneration &+= 1
                let oldTask = appleTask
                appleTask = nil
                appleRequest = nil
                appleRolloverTask?.cancel()
                appleRolloverTask = nil
                appleSink.retireAndBeginBuffering(cancelTask: oldTask)

                if !isBenignSilence {
                    consecutiveAppleErrors += 1
                    if consecutiveAppleErrors > 5 {
                        emitter.emit(.error(
                            code: "RECOGNITION_ERROR",
                            message: errorDescription,
                            recoverable: false
                        ))
                        Task { await self.cancel() }
                        return
                    }
                }

                let delayMs = isBenignSilence ? 150 : 250
                let shouldRecreate = !isBenignSilence
                appleRestartTask?.cancel()
                appleRestartTask = Task { [weak self] in
                    try? await Task.sleep(for: .milliseconds(delayMs))
                    guard !Task.isCancelled else { return }
                    await self?.restartAppleSegmentAfterError(sessionId: sessionId, recreateRecognizer: shouldRecreate)
                }
            } else {
                emitter.emit(.error(
                    code: "RECOGNITION_ERROR",
                    message: errorDescription,
                    recoverable: false
                ))
                Task { await self.cancel() }
            }
        }
    }

    private func handleAutoIdleTimeout(sessionId: UInt64) async {
        guard self.sessionId == sessionId, state == .listening else { return }
        _ = await stop()
    }

    private func checkAppleSpeechWatchdog(sessionId: UInt64) {
        guard self.sessionId == sessionId,
              state == .listening,
              activeEngine == "apple" else {
            return
        }

        // Auto-stop after 75s of continuous silence so forgotten sessions release the mic & battery.
        if speechActivity.isAutoIdleExpired(timeoutNs: Self.autoIdleTimeoutNs) {
            appleWatchdogTask?.cancel()
            appleWatchdogTask = nil
            Task {
                await self.handleAutoIdleTimeout(sessionId: sessionId)
            }
            return
        }

        guard appleRestartTask == nil, speechActivity.isStalled() else {
            return
        }

        // Sustained voice above adaptive noise floor with zero Apple callbacks: recycle the
        // recognition task and recognizer while keeping AVAudioEngine + buffered audio live.
        let retiringGeneration = appleSegmentGeneration
        if !currentVolatile.isEmpty {
            accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
            currentVolatile = ""
            emitter.emit(.partial(
                engine: "apple",
                segmentId: Int(retiringGeneration),
                confirmed: accumulatedConfirmed,
                volatile: "",
                fullText: accumulatedConfirmed,
                isFinal: true
            ))
        }
        lastApplePartialNs = 0
        // Advance generation BEFORE retiring so late cancellation callbacks cannot re-enter.
        appleSegmentGeneration &+= 1
        speechActivity.recordWatchdogRestart()
        let oldTask = appleTask
        appleTask = nil
        appleRequest = nil
        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        appleSink.retireAndBeginBuffering(cancelTask: oldTask)

        appleRestartTask = Task { [weak self] in
            try? await Task.sleep(for: .milliseconds(120))
            guard !Task.isCancelled else { return }
            await self?.restartAppleSegmentAfterError(sessionId: sessionId, recreateRecognizer: true)
        }
    }

    private func restartAppleSegmentAfterError(sessionId: UInt64, recreateRecognizer: Bool) {
        appleRestartTask = nil
        guard self.sessionId == sessionId, state == .listening, activeEngine == "apple" else {
            return
        }
        if recreateRecognizer,
           let fresh = SFSpeechRecognizer(locale: appleLocale) ?? SFSpeechRecognizer(),
           fresh.isAvailable && fresh.supportsOnDeviceRecognition {
            appleRecognizer = fresh
        }
        do {
            try beginAppleRecognitionSegment(sessionId: sessionId)
        } catch {
            emitter.emit(.error(
                code: "RECOGNITION_ERROR",
                message: error.localizedDescription,
                recoverable: false
            ))
            Task { await self.cancel() }
        }
    }

    private func stopAppleSession(sessionId: UInt64) async -> String {
        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        appleRestartTask?.cancel()
        appleRestartTask = nil
        appleWatchdogTask?.cancel()
        appleWatchdogTask = nil
        consecutiveAppleErrors = 0

        stopAudioEngine()

        let isQuietStop = currentVolatile.isEmpty && !speechActivity.hadRecentVoice(withinNs: 1_200_000_000)

        guard appleTask != nil else {
            appleSegmentGeneration &+= 1
            let oldRequest = appleRequest
            appleRequest = nil
            appleRecognizer = nil
            appleSink.retireAndEndAudio(fallbackRequest: oldRequest)
            return Self.joinTranscript(accumulatedConfirmed, currentVolatile)
        }

        if isQuietStop {
            appleSegmentGeneration &+= 1
            let oldTask = appleTask
            let oldRequest = appleRequest
            appleTask = nil
            appleRequest = nil
            appleRecognizer = nil
            appleSink.retireAndEndAudio(fallbackRequest: oldRequest, cancelTask: oldTask)
            return Self.joinTranscript(accumulatedConfirmed, currentVolatile)
        }

        appleSink.retireAndEndAudio(fallbackRequest: appleRequest)

        let finalized = await withCheckedContinuation { (continuation: CheckedContinuation<String, Never>) in
            self.appleStopContinuation = continuation
            self.appleStopTimeoutTask = Task { [weak self] in
                try? await Task.sleep(for: .milliseconds(2500))
                guard !Task.isCancelled else { return }
                await self?.timeoutAppleStop(sessionId: sessionId)
            }
        }

        appleStopTimeoutTask?.cancel()
        appleStopTimeoutTask = nil
        appleSegmentGeneration &+= 1
        appleTask?.cancel()
        appleTask = nil
        appleRequest = nil
        appleRecognizer = nil

        return finalized
    }

    private func completeAppleStop(with text: String) {
        appleStopTimeoutTask?.cancel()
        appleStopTimeoutTask = nil
        if let cont = appleStopContinuation {
            appleStopContinuation = nil
            cont.resume(returning: text)
        }
    }

    private func timeoutAppleStop(sessionId: UInt64) {
        guard self.sessionId == sessionId else { return }
        let merged = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
        accumulatedConfirmed = merged
        currentVolatile = ""
        completeAppleStop(with: merged)
    }

    // MARK: - FluidAudio Parakeet TDT v3 Real-Time Rolling LocalAgreement-2 Engine

    private static let parakeetSampleRate = 16_000
    private static let parakeetMinDecodeSamples = 7_200 // 0.45 s before first live hypothesis
    private static let parakeetMinDeltaSamples = 3_200 // 0.20 s of new audio between decodes
    private static let parakeetPadMinimumSamples = 24_000 // 1.5 s minimum (matches Hex ParakeetClipPreparer)
    private static let parakeetSlideThresholdSamples = 192_000 // 12.0 s (comfortably inside 15 s ANE window)
    private static let parakeetKeepOverlapSamples = 32_000 // 2.0 s tail overlap when advancing mid-utterance

    private func startParakeetSession(sessionId: UInt64) async throws {
        // Start AVAudioEngine & ParakeetAudioAccumulator IMMEDIATELY before loading CoreML
        // models so the user's opening syllables are captured with 0 ms startup lag even on a
        // cold CoreML load (never clipping the beginning of a sentence!).
        parakeetCommittedText = ""
        parakeetPrevWindowText = ""
        parakeetSegmentId = 1
        latestParakeetFullText = ""
        speechActivity.reset()

        let accumulator = ParakeetAudioAccumulator()
        parakeetAccumulator = accumulator

        try activateAudioSession()

        let engine = AVAudioEngine()
        let inputNode = engine.inputNode
        let hwFormat = inputNode.outputFormat(forBus: 0)
        guard hwFormat.sampleRate > 0 && hwFormat.channelCount > 0 else {
            throw DictationPluginError(
                code: "AUDIO_INPUT_UNAVAILABLE",
                message: "No active microphone input format is available."
            )
        }

        let throttle = levelThrottle
        let activity = speechActivity
        inputNode.installTap(onBus: 0, bufferSize: 1024, format: nil) { buffer, _ in
            accumulator.append(buffer)
            if throttle.shouldEmit() {
                let rms = DictationController.computeNormalizedRms(buffer)
                activity.recordRms(rms)
            }
        }

        engine.prepare()
        try engine.start()
        audioEngine = engine

        // Now load CoreML weights (already instant on warm starts; on cold starts, opening
        // audio is already buffered safely in `accumulator`).
        let dir = AsrModels.defaultCacheDirectory(for: .v3)
        let models: AsrModels
        if let cached = loadedParakeetModels {
            models = cached
        } else {
            let loaded = try await AsrModels.downloadAndLoad(to: dir, version: .v3)
            Self.excludeParakeetCacheFromBackup(dir)
            loadedParakeetModels = loaded
            models = loaded
        }

        guard self.sessionId == sessionId && state == .starting else {
            throw DictationPluginError(code: "CANCELLED", message: "Dictation was cancelled while loading Parakeet models.")
        }

        let manager = AsrManager(config: .default)
        do {
            try await manager.loadModels(models)
            guard self.sessionId == sessionId && state == .starting else {
                await manager.cleanup()
                throw DictationPluginError(code: "CANCELLED", message: "Dictation was cancelled while initializing Parakeet.")
            }
        } catch {
            await manager.cleanup()
            throw error
        }

        parakeetAsrManager = manager
        parakeetDecoderLayers = await manager.decoderLayerCount

        // True ~450 ms live streaming loop on Apple Neural Engine using LocalAgreement-2
        // across consecutive rolling passes. Runs one immediate pass first so any audio
        // buffered during cold CoreML warm-up appears right away.
        parakeetDecodeTask?.cancel()
        parakeetDecodeTask = Task { [weak self] in
            await self?.runParakeetRollingStep(sessionId: sessionId)
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(450))
                guard !Task.isCancelled else { break }
                await self?.runParakeetRollingStep(sessionId: sessionId)
            }
        }
    }

    private func runParakeetRollingStep(sessionId: UInt64) async {
        guard self.sessionId == sessionId,
              state == .listening,
              activeEngine == "parakeet",
              let manager = parakeetAsrManager,
              let accumulator = parakeetAccumulator else {
            return
        }

        if speechActivity.isAutoIdleExpired(timeoutNs: Self.autoIdleTimeoutNs) {
            parakeetDecodeTask?.cancel()
            parakeetDecodeTask = nil
            await handleAutoIdleTimeout(sessionId: sessionId)
            return
        }

        let (samples, freshCount) = accumulator.snapshot(markConsumed: false)
        guard samples.count >= Self.parakeetMinDecodeSamples,
              freshCount >= Self.parakeetMinDeltaSamples else {
            return
        }
        _ = accumulator.snapshot(markConsumed: true)

        var padded = samples
        if padded.count < Self.parakeetPadMinimumSamples {
            padded.append(contentsOf: repeatElement(Float(0), count: Self.parakeetPadMinimumSamples - padded.count))
        }

        do {
            var decoderState = TdtDecoderState.make(decoderLayers: parakeetDecoderLayers)
            let result = try await manager.transcribe(padded, decoderState: &decoderState)
            guard self.sessionId == sessionId, state == .listening else { return }

            let rawText = result.text.trimmingCharacters(in: .whitespacesAndNewlines)
            if !rawText.isEmpty {
                speechActivity.recordTranscript()
            }

            // LocalAgreement-2: words agreed across consecutive ~450 ms passes become Orange
            // (`confirmed`), while the newest live edge streams immediately in Gray (`volatile`).
            let (windowConfirmed, windowVolatile) = Self.splitLocalAgreement(
                previous: parakeetPrevWindowText,
                current: rawText
            )
            parakeetPrevWindowText = rawText

            // Advance the rolling audio window cleanly before reaching Parakeet's 15 s ANE ceiling.
            // Keep `parakeetSegmentId` constant (1) because `parakeetCommittedText` is strictly
            // cumulative across the whole session — and deduplicate 1-4 word seam overlaps so
            // boundary words like "bug. bug." or "completely. completely." never repeat!
            if samples.count >= Self.parakeetSlideThresholdSamples {
                let commitChunk = windowConfirmed.isEmpty ? rawText : windowConfirmed
                if !commitChunk.isEmpty {
                    parakeetCommittedText = Self.joinTranscriptDeduplicatingSeam(parakeetCommittedText, commitChunk)
                }
                let trimSamples: Int
                if let timings = result.tokenTimings, !timings.isEmpty,
                   !windowConfirmed.isEmpty,
                   let cutTime = Self.estimatedCutTimeSeconds(
                    confirmedText: windowConfirmed,
                    fullText: rawText,
                    timings: timings
                   ) {
                    let computed = Int(max(0.0, cutTime - 0.04) * Double(Self.parakeetSampleRate))
                    trimSamples = min(max(computed, Self.parakeetSampleRate * 2), max(0, samples.count - Self.parakeetSampleRate))
                } else {
                    trimSamples = max(0, samples.count - Self.parakeetKeepOverlapSamples)
                }
                accumulator.dropPrefix(trimSamples)
                parakeetPrevWindowText = ""

                let fullText = parakeetCommittedText
                if !fullText.isEmpty {
                    latestParakeetFullText = fullText
                }
                emitter.emit(.partial(
                    engine: "parakeet",
                    segmentId: parakeetSegmentId,
                    confirmed: parakeetCommittedText,
                    volatile: "",
                    fullText: fullText,
                    isFinal: true
                ))
                return
            }

            let dedupRaw = Self.stripLeadingSeamOverlap(committed: parakeetCommittedText, incoming: rawText)
            let dedupConfirmed = Self.stripLeadingSeamOverlap(committed: parakeetCommittedText, incoming: windowConfirmed)
            let confirmedTotal = Self.joinTranscript(parakeetCommittedText, dedupConfirmed)
            let fullText = Self.joinTranscript(parakeetCommittedText, dedupRaw)
            if !fullText.isEmpty {
                latestParakeetFullText = fullText
            }
            emitter.emit(.partial(
                engine: "parakeet",
                segmentId: parakeetSegmentId,
                confirmed: confirmedTotal,
                volatile: windowVolatile,
                fullText: fullText,
                isFinal: false
            ))
        } catch {
            // Transient decode hiccup on silence/short frame: keep the rolling loop alive.
        }
    }

    private func stopParakeetSession(sessionId: UInt64) async -> String {
        stopAudioEngine()

        parakeetDecodeTask?.cancel()
        await parakeetDecodeTask?.value
        parakeetDecodeTask = nil

        let remainingSamples = await parakeetAccumulator?.drainAndStop() ?? []
        parakeetAccumulator = nil

        guard let manager = parakeetAsrManager else {
            return latestParakeetFullText
        }
        parakeetAsrManager = nil

        var finalText = latestParakeetFullText
        // Run one final full-context ANE pass on any remaining audio >= 0.25 s (padded to 1.5 s).
        if remainingSamples.count >= 4_000 {
            var padded = remainingSamples
            if padded.count < Self.parakeetPadMinimumSamples {
                padded.append(contentsOf: repeatElement(Float(0), count: Self.parakeetPadMinimumSamples - padded.count))
            }
            do {
                var decoderState = TdtDecoderState.make(decoderLayers: parakeetDecoderLayers)
                let result = try await manager.transcribe(padded, decoderState: &decoderState)
                let tail = result.text.trimmingCharacters(in: .whitespacesAndNewlines)
                if !tail.isEmpty {
                    finalText = Self.joinTranscriptDeduplicatingSeam(parakeetCommittedText, tail)
                }
            } catch {
                if finalText.isEmpty {
                    emitter.emit(.error(
                        code: "FINALIZE_FAILED",
                        message: error.localizedDescription,
                        recoverable: true
                    ))
                }
            }
        } else if !parakeetCommittedText.isEmpty {
            finalText = Self.joinTranscriptDeduplicatingSeam(parakeetCommittedText, parakeetPrevWindowText)
        }

        await manager.cleanup()
        parakeetCommittedText = ""
        parakeetPrevWindowText = ""
        parakeetSegmentId = 1

        return finalText
    }

    /// LocalAgreement-2: split `current` into (agreedPrefix, liveTail) by matching normalized
    /// word tokens against `previous`. Words agreed across two consecutive ~450 ms decodes
    /// promote cleanly to Orange (`confirmed`) while the active edge stays Gray (`volatile`).
    private static func splitLocalAgreement(previous: String, current: String) -> (confirmed: String, volatile: String) {
        let curTrimmed = current.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !curTrimmed.isEmpty else { return ("", "") }
        let prevWords = normalizeWords(previous)
        guard !prevWords.isEmpty else { return ("", curTrimmed) }

        let curTokens = curTrimmed.split(whereSeparator: { $0.isWhitespace }).map(String.init)
        var agreedCount = 0
        let limit = min(prevWords.count, curTokens.count)
        while agreedCount < limit {
            let curNorm = normalizeWords(curTokens[agreedCount]).joined()
            if curNorm.isEmpty || curNorm != prevWords[agreedCount] {
                break
            }
            agreedCount += 1
        }

        // Hold back the final agreed token if it's the very last word so trailing punctuation can settle.
        if agreedCount == curTokens.count && agreedCount > 1 {
            let lastChar = curTokens[agreedCount - 1].last
            if lastChar == nil || !".?!".contains(lastChar!) {
                agreedCount -= 1
            }
        }

        guard agreedCount > 0 else { return ("", curTrimmed) }
        let confirmed = curTokens.prefix(agreedCount).joined(separator: " ")
        let volatile = curTokens.dropFirst(agreedCount).joined(separator: " ")
        return (confirmed, volatile)
    }

    /// Removes 1–4 word seam overlap where the start of a new rolling Parakeet window repeats
    /// the tail of `committed` (eliminates boundary echoes like "bug. bug." or "keep this keep this").
    private static func stripLeadingSeamOverlap(committed: String, incoming: String) -> String {
        let nextTrimmed = incoming.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !committed.isEmpty, !nextTrimmed.isEmpty else { return nextTrimmed }
        let prevWords = normalizeWords(committed)
        guard !prevWords.isEmpty else { return nextTrimmed }

        let nextTokens = nextTrimmed.split(whereSeparator: { $0.isWhitespace }).map(String.init)
        let nextNorms = nextTokens.map { normalizeWords($0).joined() }
        let maxK = min(4, min(prevWords.count, nextNorms.count))
        guard maxK > 0 else { return nextTrimmed }

        for k in stride(from: maxK, through: 1, by: -1) {
            let prevSuffix = Array(prevWords.suffix(k))
            let nextPrefix = Array(nextNorms.prefix(k))
            if prevSuffix == nextPrefix {
                return nextTokens.dropFirst(k).joined(separator: " ")
            }
        }
        return nextTrimmed
    }

    private static func joinTranscriptDeduplicatingSeam(_ committed: String, _ incoming: String) -> String {
        let deduped = stripLeadingSeamOverlap(committed: committed, incoming: incoming)
        return joinTranscript(committed, deduped)
    }

    private static func estimatedCutTimeSeconds(
        confirmedText: String,
        fullText: String,
        timings: [TokenTiming]
    ) -> TimeInterval? {
        let totalWords = max(1, normalizeWords(fullText).count)
        let confirmedWords = normalizeWords(confirmedText).count
        guard confirmedWords > 0, confirmedWords <= totalWords else { return nil }
        let ratio = Double(confirmedWords) / Double(totalWords)
        let idx = min(timings.count - 1, max(0, Int(Double(timings.count) * ratio) - 1))
        return timings[idx].endTime
    }

    // MARK: - Audio Session & Engine Utilities

    private func activateAudioSession() throws {
        let session = AVAudioSession.sharedInstance()
        if session.category != .playAndRecord {
            savedAudioSessionState = SavedAudioSessionState(
                category: session.category,
                mode: session.mode,
                options: session.categoryOptions
            )
        }
        do {
            // Use .default (not .measurement) so iOS keeps hardware AGC, noise suppression,
            // and acoustic echo cancellation enabled during dictation.
            try session.setCategory(
                .playAndRecord,
                mode: .default,
                options: [.defaultToSpeaker, .allowBluetoothHFP, .mixWithOthers]
            )
            try session.setActive(true)
            audioSessionActivated = true
        } catch {
            savedAudioSessionState = nil
            throw error
        }
    }

    private func deactivateAudioSession() {
        guard audioSessionActivated else { return }
        audioSessionActivated = false
        let session = AVAudioSession.sharedInstance()
        let saved = savedAudioSessionState
        savedAudioSessionState = nil

        let targetCategory: AVAudioSession.Category
        let targetMode: AVAudioSession.Mode
        let targetOptions: AVAudioSession.CategoryOptions
        if let saved,
           saved.category != .playAndRecord,
           saved.category != .ambient,
           saved.category != .soloAmbient {
            targetCategory = saved.category
            targetMode = saved.mode
            targetOptions = saved.options
        } else {
            targetCategory = .playback
            targetMode = .default
            targetOptions = [.mixWithOthers]
        }

        // Restore playback category FIRST so Bluetooth headphones immediately exit HFP
        // and snap back to stereo A2DP, while keeping PiP and remote audio alive.
        try? session.setCategory(targetCategory, mode: targetMode, options: targetOptions)
        // Attempt deactivation only after switching back to playback; ignore busy errors
        // cleanly when PiP or WebView remote audio is actively running.
        try? session.setActive(false, options: .notifyOthersOnDeactivation)
    }

    private func stopAudioEngine() {
        guard let engine = audioEngine else { return }
        audioEngine = nil
        engine.inputNode.removeTap(onBus: 0)
        if engine.isRunning {
            engine.stop()
        }
    }

    private func cleanupAfterFailedStart(sessionId: UInt64) async {
        guard self.sessionId == sessionId else { return }
        stopAudioEngine()
        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        appleRestartTask?.cancel()
        appleRestartTask = nil
        appleWatchdogTask?.cancel()
        appleWatchdogTask = nil
        consecutiveAppleErrors = 0
        lastApplePartialNs = 0
        appleSegmentGeneration &+= 1
        let oldRequest = appleRequest
        let oldTask = appleTask
        appleTask = nil
        appleRequest = nil
        appleRecognizer = nil
        appleSink.retireAndEndAudio(fallbackRequest: oldRequest, cancelTask: oldTask)

        parakeetDecodeTask?.cancel()
        parakeetDecodeTask = nil
        parakeetAccumulator?.cancel()
        parakeetAccumulator = nil
        if let manager = parakeetAsrManager {
            parakeetAsrManager = nil
            await manager.cleanup()
        }
        parakeetCommittedText = ""
        parakeetPrevWindowText = ""
        parakeetSegmentId = 1

        deactivateAudioSession()
        state = .idle
        activeEngine = nil
        scheduleParakeetIdleUnload()
        emitter.emit(.state(state: State.idle.rawValue, engine: nil))
    }

    // MARK: - Static Helpers

    private static func isParakeetSupported() -> Bool {
        ProcessInfo.processInfo.operatingSystemVersion.majorVersion >= 17
    }

    private static func microphonePermissionString() -> String {
        switch AVAudioApplication.shared.recordPermission {
        case .granted:
            return "granted"
        case .denied:
            return "denied"
        case .undetermined:
            return "prompt"
        @unknown default:
            return "prompt"
        }
    }

    private static func speechPermissionString() -> String {
        switch SFSpeechRecognizer.authorizationStatus() {
        case .authorized:
            return "granted"
        case .denied:
            return "denied"
        case .restricted:
            return "restricted"
        case .notDetermined:
            return "prompt"
        @unknown default:
            return "prompt"
        }
    }

    private static func requestSpeechAuthorization() async -> SFSpeechRecognizerAuthorizationStatus {
        let current = SFSpeechRecognizer.authorizationStatus()
        if current != .notDetermined {
            return current
        }
        return await withCheckedContinuation { continuation in
            SFSpeechRecognizer.requestAuthorization { status in
                continuation.resume(returning: status)
            }
        }
    }

    /// AUDIT #12: Exclude downloaded ~600 MB CoreML weights and FluidAudio cache folders
    /// from iCloud / iTunes device backups.
    private static func excludeParakeetCacheFromBackup(_ modelDir: URL) {
        let candidates: [URL] = [
            modelDir,
            modelDir.deletingLastPathComponent(),
            modelDir.deletingLastPathComponent().deletingLastPathComponent()
        ]
        for candidate in candidates {
            guard candidate.path.contains("FluidAudio"),
                  FileManager.default.fileExists(atPath: candidate.path) else {
                continue
            }
            var target = candidate
            var values = URLResourceValues()
            values.isExcludedFromBackup = true
            try? target.setResourceValues(values)
        }
    }

    private static func directorySizeMb(at url: URL) -> Int? {
        guard let enumerator = FileManager.default.enumerator(
            at: url,
            includingPropertiesForKeys: [.fileSizeKey, .isRegularFileKey],
            options: [.skipsHiddenFiles]
        ) else {
            return nil
        }
        var totalBytes: Int64 = 0
        for case let fileURL as URL in enumerator {
            guard let values = try? fileURL.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey]),
                  values.isRegularFile == true,
                  let fileSize = values.fileSize else {
                continue
            }
            totalBytes += Int64(fileSize)
        }
        guard totalBytes > 0 else { return nil }
        return max(1, Int((totalBytes + 524_288) / 1_048_576))
    }

    private static func joinTranscript(_ left: String, _ right: String) -> String {
        let a = left.trimmingCharacters(in: .whitespacesAndNewlines)
        let b = right.trimmingCharacters(in: .whitespacesAndNewlines)
        if a.isEmpty { return b }
        if b.isEmpty { return a }
        if let first = b.first, ".,?!:;)]}".contains(first) {
            return a + b
        }
        return "\(a) \(b)"
    }

    private static let numberFormattingWords: Set<String> = [
        "zero", "oh", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
        "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen",
        "eighteen", "nineteen", "twenty", "thirty", "forty", "fifty", "sixty", "seventy",
        "eighty", "ninety", "hundred", "thousand", "million", "billion", "first", "second",
        "third", "fourth", "fifth", "dollar", "dollars", "cent", "cents", "euro", "euros",
        "pound", "pounds", "percent", "percentage", "point", "half", "quarter", "am", "pm",
        "oclock"
    ]

    /// Detects when Apple's on-device `SFSpeechRecognizer` silently resets `formattedString`
    /// to a brand-new sentence after a pause without emitting `isFinal = true`, while avoiding
    /// false positives on apostrophes, merged compounds ("all right" -> "alright"), and
    /// numeric/currency reformatting ("twenty five dollars" -> "$25").
    private static func didAppleUtteranceReset(
        previous: String,
        next: String,
        elapsedNs: UInt64
    ) -> Bool {
        let prevWords = normalizeWords(previous)
        let nextWords = normalizeWords(next)
        guard prevWords.count >= 2, !nextWords.isEmpty else { return false }

        // Merged-compound equivalence (e.g. "git hub" -> "github", "all right" -> "alright").
        let prevJoined = prevWords.joined()
        let nextJoined = nextWords.joined()
        if prevJoined == nextJoined || (prevJoined == "allright" && nextJoined == "alright") {
            return false
        }

        // Numeric / currency formatting tolerance (e.g. "twenty dollars" -> "$20").
        if next.contains(where: \.isNumber) && prevWords.contains(where: { numberFormattingWords.contains($0) }) {
            return false
        }

        // Whole-utterance multiset token overlap.
        var prevCounts: [String: Int] = [:]
        prevCounts.reserveCapacity(prevWords.count)
        for word in prevWords {
            prevCounts[word, default: 0] += 1
        }
        var shared = 0
        for word in nextWords {
            if let count = prevCounts[word], count > 0 {
                shared += 1
                prevCounts[word] = count - 1
            }
        }
        let overlap = Double(shared) / Double(max(prevWords.count, nextWords.count))

        if elapsedNs >= 1_000_000_000 && overlap < 0.25 {
            return true
        }
        if prevWords.count >= 4 && nextWords.count < prevWords.count && overlap < 0.20 {
            return true
        }
        return false
    }

    private static func normalizeWords(_ text: String) -> [String] {
        text
            .lowercased()
            .replacingOccurrences(of: "'", with: "")
            .replacingOccurrences(of: "\u{2019}", with: "")
            .split { !$0.isLetter && !$0.isNumber }
            .map(String.init)
            .filter { !$0.isEmpty }
    }

    static func copyPCMBuffer(_ src: AVAudioPCMBuffer) -> AVAudioPCMBuffer? {
        let frameLength = src.frameLength
        guard frameLength > 0,
              let copy = AVAudioPCMBuffer(pcmFormat: src.format, frameCapacity: frameLength) else {
            return nil
        }
        copy.frameLength = frameLength
        let srcList = UnsafeMutableAudioBufferListPointer(src.mutableAudioBufferList)
        let dstList = UnsafeMutableAudioBufferListPointer(copy.mutableAudioBufferList)
        guard srcList.count == dstList.count else { return nil }
        for idx in 0..<srcList.count {
            let bytes = Int(min(srcList[idx].mDataByteSize, dstList[idx].mDataByteSize))
            if let srcData = srcList[idx].mData, let dstData = dstList[idx].mData, bytes > 0 {
                memcpy(dstData, srcData, bytes)
                dstList[idx].mDataByteSize = UInt32(bytes)
            }
        }
        return copy
    }

    private static func computeNormalizedRms(_ buffer: AVAudioPCMBuffer) -> Double {
        let frames = Int(buffer.frameLength)
        guard frames > 0 else { return 0.0 }

        var sumSquares: Double = 0.0
        if let floatData = buffer.floatChannelData {
            let channel = floatData[0]
            for i in 0..<frames {
                let sample = Double(channel[i])
                sumSquares += sample * sample
            }
        } else if let int16Data = buffer.int16ChannelData {
            let channel = int16Data[0]
            let scale = 1.0 / 32768.0
            for i in 0..<frames {
                let sample = Double(channel[i]) * scale
                sumSquares += sample * sample
            }
        } else {
            return 0.0
        }

        let rms = sqrt(sumSquares / Double(frames))
        let db = 20.0 * log10(max(rms, 1e-6))
        // Map [-50 dB, -6 dB] linearly into [0, 1] for responsive speech level metering.
        return min(1.0, max(0.0, (db + 50.0) / 44.0))
    }
}
