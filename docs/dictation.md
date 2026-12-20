# On-Device Voice Dictation & Upstream Sync (`Hex` & `FluidAudio`)

OpenMobileGuac includes keyboard-free, strictly on-device voice dictation so you can speak full paragraphs directly into remote desktops (both Apache Guacamole and Direct Native VNC) without raising the half-screen mobile keyboard.

**Privacy invariant:** Zero audio ever leaves your device for transcription. No cloud speech API is called, and downloaded offline CoreML weights (~600 MB) are explicitly excluded from iCloud / iTunes device backups (`isExcludedFromBackup = true`).

---

## 1. End-to-End Pipeline

```mermaid
flowchart LR
    Mic["Microphone PCM / OS Speech"] --> Native["OmgDictation Native Plugin\n(iOS Swift / Android Kotlin)"]
    Native -->|"partial / final / state events\n(segmentId, confirmed, volatile, fullText)"| Ctrl["DictationController.ts"]
    Ctrl --> Committer["ClauseCommitter.ts\n(fuzzy prefix alignment + clause boundaries)"]
    Committer -->|"clause delta"| Cleaner["HexTextCleaner.ts\n(filler removal + word remappings)"]
    Cleaner -->|"cleaned delta"| Delivery["Hybrid / Smart Paste / Type\nDelivery Queue"]
    Delivery --> Host["Remote Host\n(Guacamole or Direct VNC)"]
    Ctrl --> Deck["DictationDeck.tsx\n(Gray -> Orange -> Green live viewport)"]
```

### Live Three-Stage Transcript UI (`DictationDeck.tsx`)

The compact bottom **Dictation Deck** (~88–94 pt) swaps cleanly into the bottom `Keys` slot (mutually exclusive via `toggleBottomDeck`, keeping recording alive if you switch back to `Keys`) and shows three distinct color stages:

1. **Gray (`pendingVolatile`)** — Freshly spoken live edge still being refined by the recognizer.
2. **Orange (`pendingStable`)** — Words confirmed by the recognizer (via LocalAgreement-2 on Parakeet or accumulated/refining clauses held `>= 450 ms` on Apple/Android) waiting for a clean clause or pause boundary.
3. **Green (`committedText`)** — Clauses already delivered to the remote host, scrolling smoothly upward in a 2,000-character sliding viewport (`MAX_DISPLAY_COMMITTED_CHARS`).

---

## 2. Native Recognition Engines

### iOS (`LocalDictationPlugin.swift`, iOS 17+)

Implemented in [`app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift`](../app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift) as Capacitor plugin `OmgDictation`:

1. **Apple On-Device (`apple`, zero download, default until Parakeet is downloaded):**
   - Uses `SFSpeechRecognizer` with on-device recognition enforced.
   - Serial FIFO `AppleAudioRequestSink` (bounded 24-buffer ring) swaps recognition requests seamlessly on ~52 s task rollovers without stopping `AVAudioEngine` or dropping syllables.
   - `SpeechActivityTracker` maintains an adaptive noise floor to detect and heal silently wedged `SFSpeechRecognitionTask` instances, and auto-stops forgotten sessions after 75 s of continuous silence (`autoIdleTimeoutNs`).
   - `didAppleUtteranceReset` preserves prior sentences when iOS 17+ silently resets `formattedString` after a pause without emitting `isFinal = true`.
   - `AVAudioSession` uses `.playAndRecord` with mode `.default` (preserving hardware AGC, noise suppression, and AEC) and immediately restores `.playback` on stop so Bluetooth headphones exit HFP back to stereo A2DP without killing PiP or remote audio.

2. **NVIDIA Parakeet TDT v3 CoreML (`parakeet`, opt-in ~600 MB download, auto-selected in `Auto` mode once downloaded):**
   - Powered by [`FluidInference/FluidAudio`](https://github.com/FluidInference/FluidAudio) running CoreML inference on the Apple Neural Engine (ANE).
   - **Microphone permission only** — does not require Apple's Speech Recognition permission.
   - **~450 ms Real-Time Rolling LocalAgreement-2 Loop (`runParakeetRollingStep`):**
     - `ParakeetAudioAccumulator` copies hardware tap buffers and resamples off the real-time audio thread into `16 kHz` mono `Float32` via `FluidAudio.AudioConverter(sampleRate: 16_000)` (capped at 16 s / `256,000` samples).
     - Runs a rolling ANE decode every **450 ms** once `>= 7,200` samples (`0.45 s`) are buffered and at least `3,200` new samples (`0.20 s`) have arrived.
     - Clips shorter than `24,000` samples (`1.5 s`, `parakeetPadMinimumSamples`) are zero-padded to match Hex's `ParakeetClipPreparer` stability floor.
     - `splitLocalAgreement(previous:current:)` compares normalized word prefixes across consecutive 450 ms passes: agreed prefix tokens promote to **Orange (`confirmed`)** (holding back the final unpunctuated word so trailing punctuation can settle), while the newest edge streams immediately in **Gray (`volatile`)**.
     - **Window Sliding Inside the 15 s ANE Ceiling:** Once buffered audio reaches `192,000` samples (`12.0 s`, `parakeetSlideThresholdSamples`), OMG commits the agreed chunk via `joinTranscriptDeduplicatingSeam` (stripping 1–4 word boundary echoes), trims the audio prefix using `result.tokenTimings` (`estimatedCutTimeSeconds` minus `0.04 s`, falling back to a `2.0 s` / `32,000`-sample tail overlap), keeps `segmentId` constant across cumulative output, and continues streaming uninterrupted.
     - **Zero-Lag Startup, Finalization & Memory Hygiene:** `AVAudioEngine` and `ParakeetAudioAccumulator` start *before* CoreML model loading so opening syllables are captured from `t = 0 ms`, followed by an immediate first rolling decode. On stop, any remaining `>= 4,000` samples (`0.25 s`, padded to `1.5 s`) receive one final full-context ANE pass. Loaded CoreML weights are never pinned in RAM after a Settings download, stay warm for **300 s (5 min)** of foreground idle (`scheduleParakeetIdleUnload`) for instant back-to-back dictations, and evict immediately on app backgrounding or `didReceiveMemoryWarningNotification`.
     - **Backup Exclusion:** `excludeParakeetCacheFromBackup` sets `isExcludedFromBackup = true` on the model directory and parent `FluidAudio` cache folders.

### Android (`LocalDictationPlugin.kt`)

Implemented in [`app/plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/LocalDictationPlugin.kt`](../app/plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/LocalDictationPlugin.kt):

- Uses `SpeechRecognizer.createOnDeviceSpeechRecognizer(context)` on Android 12+ (API 31+) when available, falling back to `SpeechRecognizer.createSpeechRecognizer(context)` with `EXTRA_PREFER_OFFLINE = true`.
- Chains recognition turns automatically across pauses so multi-paragraph dictation stays continuous.
- Runs all `SpeechRecognizer` calls and mutable session state strictly on Android's Main Looper.
- `prepareModel` / `deleteModel` return `UNSUPPORTED` (Parakeet CoreML is iOS 17+ only).

### Browser Development Fallback (`web`)

`createWebSpeechDictationPlugin()` in [`app/src/ui/session/DictationController.ts`](../app/src/ui/session/DictationController.ts) wraps the browser Web Speech API so the Dictation Deck can be exercised during `npm run dev` against the Demo server.

---

## 3. Clause Committing, Hex Cleanup, & Host Delivery

### `ClauseCommitter` ([`app/src/session/dictation/ClauseCommitter.ts`](../app/src/session/dictation/ClauseCommitter.ts))

Pure, DOM-free state machine that lets recognizers refine full-paragraph context while delivering completed clauses once and only once:

- **Modes:** `clause` (stream clause-by-clause while speaking, default) or `stop` (buffer until mic stop).
- **Boundaries:**
  - Strong sentence punctuation (`.`, `?`, `!`, `…`, `\n`, CJK equivalents) commits immediately once confirmed, ignoring abbreviations (`Mr.`, `Dr.`, `e.g.`, `U.S.`) and numeric punctuation (`3.14`, `1,000`, `12:30`).
  - Soft punctuation (`,`, `;`, `:`) splits mid-sentence only after `minSoftClauseWords = 10` words have accumulated.
  - Volatile boundaries wait `stableHoldMs = 750 ms`; natural pauses commit after `silenceCommitMs = 1550 ms`.
- **Fuzzy Prefix Alignment:** `alignCommittedPrefix` tolerates retroactive capitalization, punctuation, hyphenation, contractions (`do not` ↔ `don't`), and single-word edits without ever re-emitting already-delivered text, while using explicit `segmentId` rollovers and tentative-reset protection to distinguish genuine buffer resets from partial flickers.

### `HexTextCleaner` ([`app/src/session/dictation/HexTextCleaner.ts`](../app/src/session/dictation/HexTextCleaner.ts))

Deterministic post-transcription cleaner ported from `kitlangton/Hex` (`WordRemoval.swift` + `WordRemapping.swift`):

- **Filler removal (`removeFillers`):** Strips standalone vocal fillers (`uh`/`uhh`, `um`/`umm`, `er`/`err`, `hm`/`hmm`) using Unicode word-boundary lookarounds so hyphenated words like `"uh-oh"` are never corrupted, then applies Hex's 6-rule punctuation/whitespace sanitizer (`sanitizeAfterFillerRemoval`). Drops clauses that collapse to bare punctuation (e.g., `"Um."`).
- **Custom word remappings (`parseWordRemappings`):** Supports `from => to`, `from -> to`, and `from = to` lines, `#` comments, and `\n`, `\t`, `\\` escapes in replacements.
- Preserves leading whitespace (`' '` / `'\n'`) injected by `ClauseCommitter` for clean inter-clause spacing and paragraph breaks.

### Hybrid Direct-Type & Smart Paste Delivery (`DictationController.ts`)

| Delivery Mode | Behavior |
| --- | --- |
| **`hybrid`** *(default)* | Printable single-line ASCII chunks `<= 60` chars (`HYBRID_DIRECT_TYPE_MAX_LEN`) type directly via `host.typeText()` (zero remote clipboard clobbering); longer clauses, Unicode/emoji, or multiline chunks automatically use Smart Paste. |
| **`paste`** | Always delivers via Smart Paste (`sendClipboard` → wait `pasteDelayMs` → send `Ctrl+V` / `Ctrl+Shift+V` / `Meta+V` → `40 ms` `postPasteSettleMs` before the next queued clause). |
| **`type`** | Always delivers via direct keystrokes (`host.typeText()`). |

Supports configurable paste shortcuts (`auto`, `ctrl-v`, `ctrl-shift-v`, `meta-v`) and optional `autoEnter` on utterance completion.

---

## 4. Keeping Upstream Sync Live (`kitlangton/Hex` & `FluidInference/FluidAudio`)

OpenMobileGuac intentionally mirrors upstream `FluidAudio` and `HexCore` boundaries so future model improvements, quantization options, and cleanup rules can be pulled in cleanly without architectural rewrites.

### Current Pinned Dependencies

| Dependency | Location | Current Pin |
| --- | --- | --- |
| [`FluidInference/FluidAudio`](https://github.com/FluidInference/FluidAudio) | [`app/plugins/omg-pinned-tls/Package.swift`](../app/plugins/omg-pinned-tls/Package.swift) | `exact: "0.18.7"` |
| Capacitor SPM bridge | [`app/ios/App/CapApp-SPM/Package.swift`](../app/ios/App/CapApp-SPM/Package.swift) | Links local `OmgPinnedTls` package (`platforms: [.iOS(.v17)]`) |
| [`kitlangton/Hex`](https://github.com/kitlangton/Hex) | Ported pure logic (`HexCore` reference) | Tracked manually via module map below |

### Upstream Module Mapping (`HexCore` ↔ OpenMobileGuac)

| Upstream `kitlangton/Hex` / `FluidAudio` | OpenMobileGuac File | Synced Responsibilities |
| --- | --- | --- |
| `HexCore` › `WordRemoval.swift` | [`app/src/session/dictation/HexTextCleaner.ts`](../app/src/session/dictation/HexTextCleaner.ts) | Whole-word filler regex (`FILLER_WORD_RE`) and 6-rule punctuation/whitespace sanitizer (`sanitizeAfterFillerRemoval`). |
| `HexCore` › `WordRemapping.swift` | [`app/src/session/dictation/HexTextCleaner.ts`](../app/src/session/dictation/HexTextCleaner.ts) | Multiline rule parser (`parseWordRemappings`) and whole-token case-insensitive substitution. |
| `HexCore` › `ParakeetClipPreparer.swift` | [`app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift`](../app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift) | `16 kHz` mono conversion (`ParakeetAudioAccumulator`) and `1.5 s` (`24,000`-sample) minimum zero-padding (`parakeetPadMinimumSamples`) before CoreML ANE decoding. |
| `FluidAudio` (`AsrModels`, `AsrManager`, `TdtDecoderState`, `AudioConverter`, `TokenTiming`) | [`app/plugins/omg-pinned-tls/Package.swift`](../app/plugins/omg-pinned-tls/Package.swift) & [`LocalDictationPlugin.swift`](../app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift) | Model cache discovery, progress-tracked download/compile, ANE inference, decoder layer count, and token-timed sliding window cuts. |

### Step-by-Step Upgrade Checklist

Follow this checklist whenever a new `FluidAudio` release or `Hex` (`HexCore`) update ships:

1. **Review upstream changes:**
   - Check [`FluidInference/FluidAudio` Releases](https://github.com/FluidInference/FluidAudio/releases) for Swift API changes, CoreML model version bumps (e.g., newer Parakeet TDT checkpoints), `ParakeetEncoderPrecision` / ANE quantization flags, or streaming ASR primitives.
   - Check [`kitlangton/Hex`](https://github.com/kitlangton/Hex) commits touching `WordRemoval.swift`, `WordRemapping.swift`, and `ParakeetClipPreparer.swift`.

2. **Bump the exact `FluidAudio` SPM pin:**
   - Edit [`app/plugins/omg-pinned-tls/Package.swift`](../app/plugins/omg-pinned-tls/Package.swift):
     ```swift
     .package(url: "https://github.com/FluidInference/FluidAudio.git", exact: "<NEW_VERSION>")
     ```
   - Keep an **exact** pin (not `from:`) so CI and local Xcode builds remain bit-for-bit reproducible across macOS runners.
   - If Capacitor plugin dependencies or platform minimums also changed, run `cd app && npx cap sync ios` and refresh SPM resolution (`Package.resolved`) in Xcode or CI.

3. **Audit `LocalDictationPlugin.swift` against the new `FluidAudio` APIs:**
   - **Model lifecycle (`AsrModels`):** Verify `AsrModels.defaultCacheDirectory(for:)`, `AsrModels.modelsExist(at:version:)`, and `AsrModels.downloadAndLoad(to:version:progressHandler:)`. Check whether `progress.phase` added/renamed cases beyond `.listing`, `.downloading`, `.compiling`.
   - **Model precision / versions:** If `FluidAudio` adds a newer Parakeet model version or `ParakeetEncoderPrecision` option (e.g., lower-RAM/faster ANE variants), verify memory footprint on iOS (target staying safe under iOS Jetsam limits) and update `parakeetSizeMb` fallback estimates if needed.
   - **Inference (`AsrManager` & `TdtDecoderState`):** Verify `AsrManager(config:)`, `loadModels(_:)`, `decoderLayerCount`, `TdtDecoderState.make(decoderLayers:)`, `transcribe(_:decoderState:)`, `result.tokenTimings` (`TokenTiming.endTime`), `AudioConverter(sampleRate:)`, and `cleanup()`.
   - **Backup exclusion guard:** Confirm `AsrModels.defaultCacheDirectory(for:)` still includes `"FluidAudio"` in its path; if FluidAudio changes its cache root, update `excludeParakeetCacheFromBackup(_:)` so downloaded weights remain excluded from iCloud backups.

4. **Port `HexCore` text-cleanup & clip-prep updates:**
   - Diff upstream `WordRemoval.swift` and `WordRemapping.swift` against [`app/src/session/dictation/HexTextCleaner.ts`](../app/src/session/dictation/HexTextCleaner.ts). Preserve `ClauseCommitter`'s leading-whitespace invariant and add unit test cases in [`app/src/session/dictation/HexTextCleaner.test.ts`](../app/src/session/dictation/HexTextCleaner.test.ts).
   - Diff upstream `ParakeetClipPreparer.swift` against `parakeetPadMinimumSamples` and `ParakeetAudioAccumulator` in `LocalDictationPlugin.swift`.

5. **Run verification gates:**
   - Run the full web/TS verification suite locally:
     ```sh
     cd app
     npm run check
     ```
     This runs `tsc -b`, ESLint (`--max-warnings=0`), Prettier check, Vitest (including `HexTextCleaner.test.ts`, `ClauseCommitter.test.ts`, and `v30Dictation.test.tsx`), and `vite build`.
   - Verify the iOS build in [`.github/workflows/ios.yml`](../.github/workflows/ios.yml) (or locally in Xcode on macOS) to confirm Swift 5.9 compilation and SPM resolution against the new `FluidAudio` release.
   - Smoke-test on an iOS 17+ device: Settings › download & delete Parakeet model, live ~450 ms rolling Gray → Orange → Green dictation, >15 s continuous speech (12 s window slide), backgrounding/memory eviction, and confirming weights stay excluded from iCloud backups.

---

## 5. Source File Reference

| Layer | File |
| --- | --- |
| JS Plugin Contract | [`app/src/core/dictation/plugin.ts`](../app/src/core/dictation/plugin.ts) |
| iOS Native Plugin (`Apple` + `FluidAudio` Parakeet) | [`app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift`](../app/plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/LocalDictationPlugin.swift) |
| iOS SPM Manifest (`FluidAudio` pin) | [`app/plugins/omg-pinned-tls/Package.swift`](../app/plugins/omg-pinned-tls/Package.swift) |
| Android Native Plugin (`SpeechRecognizer`) | [`app/plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/LocalDictationPlugin.kt`](../app/plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/LocalDictationPlugin.kt) |
| Clause Committer & Tests | [`app/src/session/dictation/ClauseCommitter.ts`](../app/src/session/dictation/ClauseCommitter.ts), [`ClauseCommitter.test.ts`](../app/src/session/dictation/ClauseCommitter.test.ts) |
| Hex Text Cleaner & Tests | [`app/src/session/dictation/HexTextCleaner.ts`](../app/src/session/dictation/HexTextCleaner.ts), [`HexTextCleaner.test.ts`](../app/src/session/dictation/HexTextCleaner.test.ts) |
| Session Controller & Deck UI | [`app/src/ui/session/DictationController.ts`](../app/src/ui/session/DictationController.ts), [`DictationDeck.tsx`](../app/src/ui/session/DictationDeck.tsx), [`v30Dictation.test.tsx`](../app/src/ui/session/v30Dictation.test.tsx) |
