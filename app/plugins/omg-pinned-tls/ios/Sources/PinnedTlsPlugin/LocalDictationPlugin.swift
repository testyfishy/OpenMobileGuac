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

        notificationObservers = [bgObserver, audioObserver, routeObserver]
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
    case partial(engine: String, confirmed: String, volatile: String, fullText: String, isFinal: Bool)
    case final(engine: String, text: String)
    case level(rms: Double)
    case state(state: String, engine: String?)
    case downloadProgress(progress: Double, phase: String)
    case error(code: String, message: String, recoverable: Bool)

    func toJSObject() -> [String: Any] {
        switch self {
        case let .partial(engine, confirmed, volatile, fullText, isFinal):
            return [
                "type": "partial",
                "engine": engine,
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
        case let .level(rms):
            return [
                "type": "level",
                "rms": rms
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

/// Thread-safe holder for the active Apple recognition request so seamless rollover swaps
/// requests without stopping AVAudioEngine, blocking the real-time audio render thread,
/// or dropping syllables during brief segment restarts.
private final class AppleAudioRequestSink: @unchecked Sendable {
    private struct State {
        var request: SFSpeechAudioBufferRecognitionRequest?
        var buffering: Bool = false
        var pending: [AVAudioPCMBuffer] = []
    }

    private static let maxPendingBuffers = 24
    private let lock = OSAllocatedUnfairLock<State>(initialState: State())

    func set(_ request: SFSpeechAudioBufferRecognitionRequest?) {
        let replayed: [AVAudioPCMBuffer] = lock.withLock { state in
            state.request = request
            state.buffering = false
            let queued = state.pending
            state.pending.removeAll(keepingCapacity: false)
            return request == nil ? [] : queued
        }
        if let request {
            for buffer in replayed {
                request.append(buffer)
            }
        }
    }

    /// Detach the retiring request while buffering incoming PCM frames for the next segment.
    func beginBuffering() {
        lock.withLock { state in
            state.request = nil
            state.buffering = true
            state.pending.removeAll(keepingCapacity: true)
        }
    }

    func append(_ buffer: AVAudioPCMBuffer) {
        let target: SFSpeechAudioBufferRecognitionRequest? = lock.withLock { state in
            if let req = state.request {
                return req
            }
            if state.buffering, let copy = DictationController.copyPCMBuffer(buffer) {
                if state.pending.count >= Self.maxPendingBuffers {
                    state.pending.removeFirst()
                }
                state.pending.append(copy)
            }
            return nil
        }
        target?.append(buffer)
    }
}

/// Tracks active speech vs Apple recognition callbacks so a silently wedged
/// `SFSpeechRecognitionTask` after a pause is detected and self-healed automatically.
private final class SpeechActivityTracker: @unchecked Sendable {
    private struct State {
        var lastVoiceNs: UInt64 = 0
        var voiceStreakStartNs: UInt64 = 0
        var lastCallbackNs: UInt64 = 0
        var segmentStartNs: UInt64 = 0
    }

    private let lock = OSAllocatedUnfairLock<State>(initialState: State())

    func reset() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.lastVoiceNs = 0
            state.voiceStreakStartNs = 0
            state.lastCallbackNs = now
            state.segmentStartNs = now
        }
    }

    func recordSegmentStart() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.segmentStartNs = now
            state.voiceStreakStartNs = 0
        }
    }

    func recordTranscript() {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            state.lastCallbackNs = now
            state.voiceStreakStartNs = 0
        }
    }

    func recordRms(_ rms: Double) {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.withLock { state in
            if rms > 0.06 {
                if state.voiceStreakStartNs == 0 || (state.lastVoiceNs > 0 && now >= state.lastVoiceNs && (now - state.lastVoiceNs) > 1_400_000_000) {
                    state.voiceStreakStartNs = now
                }
                state.lastVoiceNs = now
            } else if state.lastVoiceNs > 0 && now >= state.lastVoiceNs && (now - state.lastVoiceNs) > 1_400_000_000 {
                state.voiceStreakStartNs = 0
            }
        }
    }

    func isStalled(thresholdNs: UInt64 = 2_800_000_000) -> Bool {
        let now = DispatchTime.now().uptimeNanoseconds
        return lock.withLock { state in
            guard state.voiceStreakStartNs > 0,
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

    nonisolated let emitter = WeakDictationEmitter()

    // Session state
    private var state: State = .idle
    private var activeEngine: String?
    private var sessionId: UInt64 = 0

    // Audio engine state
    private var audioEngine: AVAudioEngine?
    private var audioSessionActivated = false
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
    private var accumulatedConfirmed: String = ""
    private var currentVolatile: String = ""
    private var appleStopContinuation: CheckedContinuation<String, Never>?
    private var appleStopTimeoutTask: Task<Void, Never>?

    // Parakeet (FluidAudio) state
    private var loadedParakeetModels: AsrModels?
    private var parakeetDownloadTask: Task<AsrModels, Error>?
    private var parakeetDownloadTracker: MonotonicDownloadTracker?
    private var parakeetDownloading = false
    private var parakeetDownloadCancelledByDelete = false
    private var parakeetManager: SlidingWindowAsrManager?
    private var parakeetConsumerTask: Task<Void, Never>?
    private var parakeetAudioContinuation: AsyncStream<SendablePCMBuffer>.Continuation?
    private var parakeetAudioForwardTask: Task<Void, Never>?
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
                sizeMb = Self.directorySizeMb(at: cacheDir) ?? 600
            } else {
                sizeMb = 600
            }
        } else {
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
            _ = try await existingTask.value
            return getStatus()
        }

        let dir = AsrModels.defaultCacheDirectory(for: .v3)
        Self.excludeParakeetCacheFromBackup(dir)

        let tracker = MonotonicDownloadTracker()
        parakeetDownloadTracker = tracker
        parakeetDownloading = true
        parakeetDownloadCancelledByDelete = false
        emitter.emit(.downloadProgress(progress: 0.0, phase: "listing"))

        let emitterRef = emitter
        let task = Task<AsrModels, Error> {
            let models = try await AsrModels.downloadAndLoad(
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
            return models
        }
        parakeetDownloadTask = task

        do {
            let models = try await task.value
            if parakeetDownloadCancelledByDelete || Task.isCancelled {
                parakeetDownloadTask = nil
                parakeetDownloadTracker = nil
                parakeetDownloading = false
                parakeetDownloadCancelledByDelete = false
                throw DictationPluginError(code: "DOWNLOAD_CANCELLED", message: "Parakeet model download was cancelled.")
            }
            loadedParakeetModels = models
            parakeetDownloadTask = nil
            parakeetDownloadTracker = nil
            parakeetDownloading = false
            Self.excludeParakeetCacheFromBackup(dir)
            emitter.emit(.downloadProgress(progress: 1.0, phase: "ready"))
            return getStatus()
        } catch {
            let wasDeleted = parakeetDownloadCancelledByDelete
            parakeetDownloadTask = nil
            parakeetDownloadTracker = nil
            parakeetDownloading = false
            parakeetDownloadCancelledByDelete = false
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

        loadedParakeetModels = nil

        let dir = AsrModels.defaultCacheDirectory(for: .v3)
        if FileManager.default.fileExists(atPath: dir.path) {
            try FileManager.default.removeItem(at: dir)
        }
        return getStatus()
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

        sessionId &+= 1
        let currentSession = sessionId
        state = .starting
        activeEngine = engine
        accumulatedConfirmed = ""
        currentVolatile = ""
        latestParakeetFullText = ""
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
        appleStopTimeoutTask?.cancel()
        appleStopTimeoutTask = nil
        appleSink.set(nil)
        appleRequest?.endAudio()
        appleRequest = nil
        appleTask?.cancel()
        appleTask = nil
        appleRecognizer = nil

        if let cont = appleStopContinuation {
            appleStopContinuation = nil
            cont.resume(returning: "")
        }

        // Clean up Parakeet resources
        parakeetAudioContinuation?.finish()
        parakeetAudioContinuation = nil
        parakeetAudioForwardTask?.cancel()
        parakeetAudioForwardTask = nil
        parakeetConsumerTask?.cancel()
        parakeetConsumerTask = nil
        if let manager = parakeetManager {
            parakeetManager = nil
            await manager.cancel()
            await manager.cleanup()
        }

        deactivateAudioSession()

        state = .idle
        activeEngine = nil
        accumulatedConfirmed = ""
        currentVolatile = ""
        latestParakeetFullText = ""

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
        let emitterRef = emitter
        // Passing format: nil taps the input node's native hardware format without throwing on Bluetooth HFP routes.
        inputNode.installTap(onBus: 0, bufferSize: 1024, format: nil) { buffer, _ in
            sink.append(buffer)
            if throttle.shouldEmit() {
                let rms = DictationController.computeNormalizedRms(buffer)
                activity.recordRms(rms)
                emitterRef.emit(.level(rms: rms))
            }
        }

        engine.prepare()
        try engine.start()
        audioEngine = engine

        // Periodic watchdog: if active speech is arriving on the mic for >2.8s without any
        // SFSpeechRecognizer callback (e.g. localspeechrecognitiond silently wedged after a pause),
        // seamlessly restart the recognition segment so dictation never gets stuck.
        appleWatchdogTask?.cancel()
        appleWatchdogTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(1))
                guard !Task.isCancelled else { break }
                await self?.checkAppleSpeechWatchdog(sessionId: sessionId)
            }
        }
    }

    private func beginAppleRecognitionSegment(sessionId: UInt64) throws {
        guard let recognizer = appleRecognizer else {
            throw DictationPluginError(code: "RECOGNIZER_UNAVAILABLE", message: "Speech recognizer was released.")
        }

        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        speechActivity.recordSegmentStart()

        appleSegmentGeneration &+= 1
        let gen = appleSegmentGeneration

        let request = SFSpeechAudioBufferRecognitionRequest()
        request.shouldReportPartialResults = true
        request.addsPunctuation = true
        request.taskHint = .dictation
        request.requiresOnDeviceRecognition = true

        appleRequest = request
        appleSink.set(request)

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
        // before calling endAudio() on the retiring request so zero speech is dropped during rollover.
        let retiringRequest = appleRequest
        let retiringTask = appleTask
        if !currentVolatile.isEmpty {
            accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
            currentVolatile = ""
            emitter.emit(.partial(
                engine: "apple",
                confirmed: accumulatedConfirmed,
                volatile: "",
                fullText: accumulatedConfirmed,
                isFinal: true
            ))
        }
        do {
            try beginAppleRecognitionSegment(sessionId: sessionId)
            retiringRequest?.endAudio()
            retiringTask?.cancel()
        } catch {
            retiringRequest?.endAudio()
            retiringTask?.cancel()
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

                if state == .finalizing {
                    completeAppleStop(with: merged)
                    return
                }

                emitter.emit(.partial(
                    engine: "apple",
                    confirmed: accumulatedConfirmed,
                    volatile: "",
                    fullText: accumulatedConfirmed,
                    isFinal: true
                ))

                // Explicitly retire the finished task/request and buffer incoming audio during a
                // short 120ms turn gap so localspeechrecognitiond cleanly accepts the next task.
                let oldRequest = appleRequest
                let oldTask = appleTask
                appleTask = nil
                appleRequest = nil
                appleRolloverTask?.cancel()
                appleRolloverTask = nil
                appleSink.beginBuffering()
                oldRequest?.endAudio()
                oldTask?.cancel()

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
                        emitter.emit(.partial(
                            engine: "apple",
                            confirmed: accumulatedConfirmed,
                            volatile: "",
                            fullText: accumulatedConfirmed,
                            isFinal: true
                        ))
                    }
                    return
                }
                if !currentVolatile.isEmpty && Self.didAppleUtteranceReset(previous: currentVolatile, next: trimmed) {
                    accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                }
                currentVolatile = trimmed
                let full = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
                emitter.emit(.partial(
                    engine: "apple",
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
                        confirmed: accumulatedConfirmed,
                        volatile: "",
                        fullText: accumulatedConfirmed,
                        isFinal: true
                    ))
                }
                let oldRequest = appleRequest
                let oldTask = appleTask
                appleTask = nil
                appleRequest = nil
                appleRolloverTask?.cancel()
                appleRolloverTask = nil
                appleSink.beginBuffering()
                oldRequest?.endAudio()
                oldTask?.cancel()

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

    private func checkAppleSpeechWatchdog(sessionId: UInt64) {
        guard self.sessionId == sessionId,
              state == .listening,
              activeEngine == "apple",
              appleRestartTask == nil,
              speechActivity.isStalled() else {
            return
        }
        // Active speech detected on the mic for >2.8s with zero Apple callbacks: recycle the
        // recognition task and recognizer while keeping AVAudioEngine + buffered audio live.
        if !currentVolatile.isEmpty {
            accumulatedConfirmed = Self.joinTranscript(accumulatedConfirmed, currentVolatile)
            currentVolatile = ""
            emitter.emit(.partial(
                engine: "apple",
                confirmed: accumulatedConfirmed,
                volatile: "",
                fullText: accumulatedConfirmed,
                isFinal: true
            ))
        }
        let oldRequest = appleRequest
        let oldTask = appleTask
        appleTask = nil
        appleRequest = nil
        appleRolloverTask?.cancel()
        appleRolloverTask = nil
        appleSink.beginBuffering()
        oldRequest?.endAudio()
        oldTask?.cancel()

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
        appleSink.set(nil)

        guard appleTask != nil else {
            return Self.joinTranscript(accumulatedConfirmed, currentVolatile)
        }

        appleRequest?.endAudio()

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

    // MARK: - FluidAudio Parakeet TDT v3 CoreML Engine

    private func startParakeetSession(sessionId: UInt64) async throws {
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

        let manager = SlidingWindowAsrManager(config: .streaming)
        do {
            try await manager.loadModels(models)
            guard self.sessionId == sessionId && state == .starting else {
                await manager.cancel()
                await manager.cleanup()
                throw DictationPluginError(code: "CANCELLED", message: "Dictation was cancelled while initializing Parakeet.")
            }
            try await manager.startStreaming(source: .microphone)
            guard self.sessionId == sessionId && state == .starting else {
                await manager.cancel()
                await manager.cleanup()
                throw DictationPluginError(code: "CANCELLED", message: "Dictation was cancelled while starting Parakeet.")
            }
        } catch {
            await manager.cancel()
            await manager.cleanup()
            throw error
        }
        parakeetManager = manager

        let updates = await manager.transcriptionUpdates
        parakeetConsumerTask = Task { [weak self] in
            for await update in updates {
                guard !Task.isCancelled else { break }
                let confirmed = update.confirmedTranscript.trimmingCharacters(in: .whitespacesAndNewlines)
                let volatile = update.volatileTranscript.trimmingCharacters(in: .whitespacesAndNewlines)
                await self?.handleParakeetUpdate(
                    sessionId: sessionId,
                    confirmed: confirmed,
                    volatile: volatile,
                    isFinal: update.isConfirmed
                )
            }
        }

        // Dedicated FIFO AsyncStream ensures strictly ordered delivery from the real-time
        // AVAudioEngine tap into the SlidingWindowAsrManager actor without spawning per-buffer Tasks.
        let (audioStream, audioContinuation) = AsyncStream<SendablePCMBuffer>.makeStream(
            bufferingPolicy: .bufferingNewest(256)
        )
        parakeetAudioContinuation = audioContinuation
        parakeetAudioForwardTask = Task {
            for await item in audioStream {
                if Task.isCancelled { break }
                await manager.streamAudio(item.buffer)
            }
        }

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
        let emitterRef = emitter
        inputNode.installTap(onBus: 0, bufferSize: 1024, format: nil) { buffer, _ in
            if throttle.shouldEmit() {
                let rms = DictationController.computeNormalizedRms(buffer)
                emitterRef.emit(.level(rms: rms))
            }
            if let copy = DictationController.copyPCMBuffer(buffer) {
                audioContinuation.yield(SendablePCMBuffer(buffer: copy))
            }
        }

        engine.prepare()
        try engine.start()
        audioEngine = engine
    }

    private func handleParakeetUpdate(
        sessionId: UInt64,
        confirmed: String,
        volatile: String,
        isFinal: Bool
    ) {
        guard self.sessionId == sessionId, state == .listening || state == .finalizing else { return }
        let fullText = Self.joinTranscript(confirmed, volatile)
        if !fullText.isEmpty {
            latestParakeetFullText = fullText
        }
        emitter.emit(.partial(
            engine: "parakeet",
            confirmed: confirmed,
            volatile: volatile,
            fullText: fullText,
            isFinal: isFinal
        ))
    }

    private func stopParakeetSession(sessionId: UInt64) async -> String {
        stopAudioEngine()

        // Flush all captured audio buffers into SlidingWindowAsrManager before calling finish().
        parakeetAudioContinuation?.finish()
        parakeetAudioContinuation = nil
        await parakeetAudioForwardTask?.value
        parakeetAudioForwardTask = nil

        guard let manager = parakeetManager else {
            return latestParakeetFullText
        }
        parakeetManager = nil

        var finalText = latestParakeetFullText
        do {
            let flushed = try await manager.finish().trimmingCharacters(in: .whitespacesAndNewlines)
            if !flushed.isEmpty {
                finalText = flushed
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

        // cleanup() invokes cancel(), which closes transcriptionUpdates so consumerTask exits cleanly.
        await manager.cleanup()
        parakeetConsumerTask?.cancel()
        await parakeetConsumerTask?.value
        parakeetConsumerTask = nil

        return finalText
    }

    // MARK: - Audio Session & Engine Utilities

    private func activateAudioSession() throws {
        let session = AVAudioSession.sharedInstance()
        try session.setCategory(
            .playAndRecord,
            mode: .measurement,
            options: [.defaultToSpeaker, .allowBluetoothHFP, .mixWithOthers]
        )
        try session.setActive(true)
        audioSessionActivated = true
    }

    private func deactivateAudioSession() {
        guard audioSessionActivated else { return }
        audioSessionActivated = false
        try? AVAudioSession.sharedInstance().setActive(false, options: .notifyOthersOnDeactivation)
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
        appleSink.set(nil)
        appleTask?.cancel()
        appleTask = nil
        appleRequest = nil
        appleRecognizer = nil

        parakeetAudioContinuation?.finish()
        parakeetAudioContinuation = nil
        parakeetAudioForwardTask?.cancel()
        parakeetAudioForwardTask = nil
        parakeetConsumerTask?.cancel()
        parakeetConsumerTask = nil
        if let manager = parakeetManager {
            parakeetManager = nil
            await manager.cancel()
            await manager.cleanup()
        }

        deactivateAudioSession()
        state = .idle
        activeEngine = nil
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

    /// Detects when Apple's on-device `SFSpeechRecognizer` silently resets `formattedString`
    /// to a brand-new sentence after a pause without emitting `isFinal = true`.
    private static func didAppleUtteranceReset(previous: String, next: String) -> Bool {
        let prevWords = normalizeWords(previous)
        let nextWords = normalizeWords(next)
        guard prevWords.count >= 2, !nextWords.isEmpty else { return false }

        let prevPrefix = Set(prevWords.prefix(3))
        let nextPrefix = nextWords.prefix(3)
        let hasOpeningOverlap = nextPrefix.contains { prevPrefix.contains($0) }
        if hasOpeningOverlap { return false }

        // No shared opening words: reset if the new hypothesis shrank or previous ended a sentence.
        if nextWords.count < prevWords.count { return true }
        if let lastChar = previous.trimmingCharacters(in: .whitespacesAndNewlines).last,
           ".?!".contains(lastChar) {
            return true
        }
        return false
    }

    private static func normalizeWords(_ text: String) -> [String] {
        text
            .lowercased()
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
