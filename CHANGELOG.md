# Changelog

Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Entry order
within a version: **Added → Changed → Deprecated → Removed → Fixed → Security**.
Each entry: `**Title** — short description.`

## [Unreleased]

### Added
- **On-screen save notice** — A small notice on the replay monitor says that a clip saved, with its length and file name, or says why it did not: replay stopped, buffer not ready, a save already writing, no new frames from the screen, or a missing save folder. Auto-clip saves, dropped auto-clips and markers show it too. The window is click-through, never takes focus, and is excluded from capture (`WDA_EXCLUDEFROMCAPTURE`), so it is not in clips. New module `src/notice.c`; `ReplayBuffer_SaveAsync` now returns a `ReplaySaveStatus`.
- **Clip length per game** — Every game profile has a Before and an After. The save key keeps Before seconds before the press, waits After seconds, then writes one clip. Auto-clip uses the same two numbers from the game that saw the kill. A second press or a kill during the wait joins the same clip, which is capped to what the buffer holds. "Everything else" applies when no game is on screen. Lengths are stored as `[Game.<id>] BeforeSec` and `AfterSec`. A press that waits plays a short tone and shows the game and the wait ("Marathon: saving in 20 s"). A press while replay is off or not ready is refused at once. One clip is written at a time with one more queued behind it; a press that would need a third is refused at once. Closing the app, turning replay off, a Settings change or replay failing during the wait writes the clip at its current length, even while another clip is being written. New module `src/clip_request.c`.
- **Game profiles in General** — A list shows every profile with its Before, After and auto-clip state, and an editor below it changes the selected one. "Add game..." lists running programs that have a window and adds a profile for one; "Remove" deletes a game you added. A line shows how long the buffer is, which profile sets it, and its RAM ceiling. `games/destiny2.ini` ships a Destiny 2 profile without kill detection; its clips still go to the `destiny2` folder.
- **Short-clip key** — `[ReplayBuffer] ShortSaveKey` (default F7, set or cleared in General) saves the last `ShortClipSeconds` (default 30, 5 to 600) at once and never waits. The clip starts on the last keyframe at or before that point, so it runs at most half a second longer.
- **Movable control bar** — Hold Ctrl and drag the bar to move it. The position is saved as `[UI] BarPlaced`, `BarX` and `BarY` in `lwsr_config.ini` and is used again while its monitor is connected. Settings follows the bar and opens above it when there is no room below (`Util_PlaceByAnchor`). "Reset position" on the General tab puts the bar back at the top centre of the primary monitor.
- **Clips folder button on the control bar** — A folder button left of the gear opens the save folder in Explorer, creating it first when it is missing. It runs the same `OpenClipsFolder` as the tray menu item.
- **"Open clips folder" in the tray menu** — Opens the save folder, creating it first when it is missing.
- **CI build and unit tests** — `.github/workflows/ci.yml` builds every pull request and runs `build.bat test`, a CPU-only test exe (`tests/test_main.c`) for config clamps, game profiles, marker times, bitrate ceilings, clip file names and the clip naming rule.
- **`scripts/probe-app.ps1`** — Starts the real exe, presses the save key and prints startup time, CPU, memory, save latency, clip bitrate and the longest gap between video frames. `-Stress` plays a noise window so runs can be compared.

### Changed
- **Bitrate is capped per quality preset** — The encoder used constant QP with no limit, so busy scenes reached 220 to 370 Mbps. It now uses capped VBR with the old QP as a floor: quiet scenes are the size they were, and busy scenes stop at the ceiling from `Util_VideoBitrateCeiling` in `src/util.c` (102 Mbps for High at 3360x1440, 60 fps). Clips declare HEVC High tier with the level chosen by the encoder. Measured with the stress probe: 359 to 369 Mbps before, 102 to 104 Mbps after; buffer peak 1.8 GB before, 0.49 GB after.
- **Settings shows the real ceiling** — The RAM line used its own formula and showed "~415 MB RAM (~29 Mbps)" for a buffer that reached 1.8 GB. It now reads the same ceiling as the encoder and is worded as a maximum: "up to ~1.4 GB RAM (max 102 Mbps)". The Quality presets are named Good, High, Ultra and Maximum.
- **New installs default to the High preset** — The default was the top preset, labelled "Lossless". Existing `Quality` values in `lwsr_config.ini` keep their meaning.
- **Auto-clip cooldown slider edits the selected game** — The slider wrote `[AutoClip] CooldownSec`, which detection never read. It now shows and saves the cooldown of the game selected in the tab, and a change does not restart the replay buffer. The unread global setting is removed.
- **A clip is filed under the game in the recorded region** — The folder and file prefix came from the topmost window on the monitor, which put gameplay clips in a `Discord` folder. `Util_PickClipWindow` now takes the focused window when it is inside the recorded crop, and otherwise the topmost real window inside the crop. The desktop, taskbars, tool, click-through, untitled and hidden windows never name a clip.
- **The replay buffer length follows the game profiles** — The Duration setting is gone. The buffer is the longest Before + After of any profile, at least the short clip and at most 1200 s. Video shows it read-only, and a change applies once, when Settings closes. `[ReplayBuffer] Duration` is still written with that length for older builds.
- **Upgrading keeps every clip as long as before** — On the first start, every profile gets Before = the old `[ReplayBuffer] Duration`, so no save key reaches back less than in 1.5.0. A game whose auto-clip was on gets After = the old `[AutoClip] DelaySec`; every other profile gets After 0. With auto-clip on, the buffer grows by DelaySec (Duration 60 and delay 30 give 90 s). `[AutoClip] DelaySec` is no longer shown or written.
- **Turning off a game's auto-clip keeps its clip lengths** — Turning off detection no longer makes the save key in that game use another profile's lengths or folder.
- **Settings layout** — The save keys moved from Video to General. Capture mouse cursor, recording border and the time limit moved from General to Video.

### Fixed
- **Saving a replay stopped capture** — The save copied every frame and wrote the MP4 on the capture thread, so each save left a hole in the next clip (1.5 to 1.6 s in the stress probe, and 186 s in one real session). Frames are now shared by reference count between the ring and the save, and a worker thread writes the file. Measured hole after a save: one frame (16.7 ms). Key press to closed file: 1.5 to 1.9 s before, 0.36 to 0.44 s after.
- **A cut-off save left an unplayable file under the clip's name** — Replay saves and recordings are written under a temporary name (`.lwsr-partial.mp4`, `.lwsr-recording.mp4`) and renamed when the file is complete. The rename is retried for 3 s when another program holds the file, and a name that is already taken gets a `_2` suffix. The app never deletes a file it finished writing.
- **Esc or Alt+F4 on the selection overlay quit the app** — Both now cancel the selection and leave the app and the replay buffer running.
- **Closing Settings turned "no limit" into a 60 s recording limit** — A time limit of 0 now means no limit, survives Settings, and can be chosen.
- **Release builds showed the generic tray icon** — The icon is loaded from the exe resource. It is added again when Explorer restarts (`TaskbarCreated`).
- **A second launch exited silently** — It now brings back the running copy's control bar.
- **A refused save left an empty game folder** — The folder is created only when the save is accepted.
- **`scripts/verify-replay-monitor.ps1` did not parse** — The file had two byte-order marks.
- **Missing auto-clip overrides read as set** — `ReadKeyExists` held its 12-character sentinel in 8 bytes, so every missing `[AutoClip.<id>]` region or cooldown key counted as present.

## [1.5.0] - 2026-12-14

### Added
- **Project Drift workflow skill for Copilot** — Added `.github/skills/lwsr-drift-workflow/` with bundled handoff, plan, and codebase-research workflow references. `.github/copilot-instructions.md` now routes handoff / next-context-window / drift research requests to the skill-local references, so the old `docs/drift/` folder is no longer required.
- **Auto-clip live detection overlay** — When *Show detection regions* is enabled in the Auto-Clip settings tab, the region overlay now also draws the live best-NCC-match rect on a 200 ms timer: **red** for scores ≥ 0.80 (would fire a save), **orange** for 0.50–0.80 (near miss). Score rendered as a `%.2f` label below the rect. New public `KillFeedSampler_GetLastMatch` in `src/kill_feed_sampler.h` exposes the published last-match state in monitor-overlay coordinates; `TemplateMatchMultiScale` extended to also out-param the matched scale's pixel dimensions; publish path in `ScanWorkerProc` guarded by a module-static `SRWLOCK`. Stale matches (> 3× scan interval) are suppressed.
- **Two new auto-clip kill templates: `finisher.png` and `runner_elim.png`** — Match alongside `runner_down.png` so Marathon finisher and elimination banners trigger clip saves in addition to the standard "RUNNER DOWN" banner. `MAX_TEMPLATES` in `src/kill_feed_sampler.c` raised from 2 to 4; two extra `LoadTemplatePNG` calls in `KillFeedSampler_Init`. Each template is loaded independently — a missing PNG logs a warning and skips that template rather than disabling the sampler. Assets present in both `static\` and `bin\static\`.
- **Producer-side kill-feed diagnostic counters** — `KillFeedSampler_FeedFrame` now tallies `feed_calls` (how many frames the capture loop offered) and `feed_queued` (how many actually replaced the worker's pending slot) per heartbeat window. Surfaces the producer/consumer gap when the worker is bottlenecked (`feed_queued` ≪ `feed_calls`) versus the calibration / template-cost path. Heartbeat line in `src/kill_feed_sampler.c` extended accordingly.

### Changed
- **Settings window fits the active tab** — The window was a fixed 600 px tall, which left the Audio and Video tabs mostly empty. `FitWindowToSection` in `src/settings_dialog.c` sizes it to the controls of the tab on show.
- **Replay region preview no longer appears when Settings opens** — The red outline now shows only after the replay Source or Aspect Ratio is changed.
- **Custom window message IDs centralized** — Moved `WM_TRAYICON`, `WM_REPLAY_SAVE_COMPLETE`, and the legacy stop-recording signal into `src/constants.h` alongside the existing auto-clip/deferred-init messages, replacing scattered `WM_USER + N` definitions in UI modules.
- **NVENC encoder thread ownership is now asserted** — `NVENCEncoder` records its creating thread and validates all public instance operations against that owner, logging and asserting on cross-thread misuse of the CUDA/NVENC context contract.
- **Memory cleanup helpers no longer include logger transitively** — `src/mem_utils.h` no longer includes `logger.h` just for `CHECK_HR_LOG`; callers that use the logging macro include `logger.h` explicitly.
- **Removed unused GPU converter device field** — `GPUConverter` no longer stores an unowned `ID3D11Device*` member that was assigned during init but never read or released.
- **Settings dialog child-control creation now logs failures** — Added a `CHECK_CTL` macro and post-create NULL checks at all 63 `CreateWindow*` callsites in `CreateGeneralSection` / `CreateVideoSection` / `CreateAudioSection`, plus the two `LoadImageA` icon loads and the top-level `s_settingsWnd` / `s_regionOverlayWnd` window creates in `src/settings_dialog.c`. Failures log file/line/`GetLastError`; downstream `SendMessage` / `AddToSection` / `ShowSection` already tolerate NULL HWNDs so the dialog still constructs. Closes item 9 of `docs/tracking/may26review/plan/settings_dialog.md`.

### Removed
- **Output Format setting** — The Video tab offered H.264, H.265, AVI and WMV, but every recording is HEVC in MP4 (`FORMAT_COUNT` is 1). The combo, its label and handler are gone from `src/settings_dialog.c`; the controls below move up one row.
- **Window and Custom Area replay sources** — The replay Source combo listed them after the monitors, but `src/replay_buffer.c` always captures a monitor. Only monitors are listed now, and `Config_Load` in `src/config.c` loads a saved window or area source as a monitor. Manual recording keeps all three modes.
- **Auto-clip `runner_down_assist` template** — `KillFeedSampler_Init` no longer loads `runner_down_assist.png`; only `runner_down.png` is matched. Combined with a tighter calibrated scan region the worst-case per-scan cost drops from ~10 s to ~50 ms in measurement, eliminating the worker bottleneck that was causing dropped frames (`feed_queued` ≪ `feed_calls`) and occasional missed auto-clips. The `runner_down_assist.png` asset itself is left in `bin\static\` and can be deleted; the loader no longer references it.

### Fixed
- **Clips had no colour tags** — The pixels are BT.709 limited range, but the HEVC stream carried no VUI colour description, so players that assume BT.601 shifted colours. `src/nvenc_encoder.c` now writes BT.709 primaries, transfer and matrix with limited range, and `src/gpu_converter.c` sets the video processor's input (full range RGB) and output (BT.709, 16-235) colour spaces explicitly instead of relying on the driver default.
- **An audio device missing at startup was never captured** — `AudioCapture_Create` in `src/audio_capture.c` dropped a source whose device could not be opened, so the 5 s recovery never retried it and later sources shifted slots. The source now keeps its slot marked invalidated, recovery picks it up when the device appears, and repeated recovery failures log only the first and every 60th attempt.
- **Audio from devices not at 48 kHz lost a fraction of a sample per packet** — `ConvertSamples` restarted the resampler at position 0 and rounded the output count down for every packet. The fractional source position now carries across packets per source.
- **A per-game auto-clip cooldown outside 5-30 s was used as is** — `CooldownSec` in a game section of `lwsr_config.ini` is now clamped like the global value, so 0 no longer saves on every scan and a negative value no longer blocks saves.
- **Auto-clip region overlay and RAM estimate used the primary monitor** — The region overlay in `src/settings_dialog.c` is now placed and sized on the replay monitor, and the RAM estimate uses the monitor chosen in the Source combo. Closing Settings now hides the overlay and stops its repaint timer.
- **Switching capture to another monitor could return the old monitor's frame** — `Capture_SetRegion` in `src/capture.c` now releases the cached GPU texture when it changes output. `Capture_GetMonitorFromPoint` loses its monitor index out parameter, which was always 0.
- **The UI kept showing recording after the recording thread gave up** — When `RecordingThread` in `src/recording.c` exits after 300 consecutive failed frames it now posts `WM_STOP_RECORDING_SIGNAL` to the overlay window, which runs the normal stop path.
- **Auto-clip could not request a save when replay was first enabled from Settings** — `autoClipWnd` was set only in `WM_DEFERRED_INIT`, which skipped it when replay was off at startup. `WinMain` now sets it next to `uiNotifyWnd`.
- **Three near-copies of the MP4 batch writer** — `MP4Muxer_WriteFile` now takes zero or more audio tracks and replaces `MP4Muxer_WriteFileWithAudio` and `MP4Muxer_WriteFileWithMultiAudio` in `src/mp4_muxer.c`.
- **Auto-clip did nothing on a fresh clone or a downloaded release** — The Marathon profile existed only in a local `bin\games` folder. `games/marathon.ini` is now tracked, `build.bat` copies `games\` and `static\marathon\` into `bin\`, and the release workflow publishes `lwsr.zip` with the exe, profiles and templates alongside `lwsr.exe`.
- **Release build hardening** — Workflow actions are pinned to commit SHAs instead of mutable tags. `/GS-` is removed from the release build, so stack buffer checks are on.
- **RAM estimate ignored the encoder's bitrate limits** — `ReplayBuffer_EstimateRAMUsage` now calls `Util_CalculateBitrate` instead of repeating the formula without its minimum and maximum.
- **Unticking Enable replay buffer during a reload left the buffer running** — The checkbox started and stopped the buffer on the UI thread while other settings restarted it on a worker, so the worker could start it again after the user turned it off. The checkbox now schedules the same worker, which stops the buffer, starts it only when replay is enabled and runs again for requests that arrive meanwhile. It then posts `WM_SYNC_REPLAY_HOTKEY` so the control window registers the replay hotkey only while replay is enabled and buffering.
- **Hotkey capture stayed armed after closing Settings** — Clicking a hotkey button and closing the window without pressing a key left the next Settings window waiting for a key. Opening Settings now clears both capture flags.
- **Typed auto-clip cooldown and save delay were ignored** — The number boxes next to the sliders now apply on focus loss like the volume boxes: clamped to the slider range, written to config and mirrored on the slider.
- **Choosing an audio separator row cleared the source** — Picking "--- System Audio (Loopback) ---" or "--- Microphones ---" set the source to none. The combo now returns to the current source.
- **Replay markers were placed wrong in short clips** — The sidecar took the clip start as save time minus the configured duration, which is wrong when the buffer holds less. The save completion message now carries the saved clip length in ms in `lParam`, set by `BufferThread_CompleteSave` in `src/replay_buffer.c`.
- **Auto-clip markers were late by the save delay** — The kill marker was added when the delayed save started. It is now added when the kill is detected (`WM_AUTOCLIP_SAVE`).
- **Long replays at high frame rates were cut short** — `MAX_BUFFER_CAPACITY` (100000 frames, 417 s at 240 fps) and `MAX_AUDIO_SAMPLES` (16384 AAC packets, about 350 s) were shorter than the 20 minute maximum. Both are now derived in `src/constants.h` from `REPLAY_DURATION_MAX_SECS`, `MAX_FPS` and the AAC frame size with the 1.5 buffer headroom.
- **AAC encoder could spin forever** — `AACEncoder_Feed` in `src/aac_encoder.c` looped without progress when the encode step failed with a full input buffer. It now returns FALSE.
- **Audio capture stop could free a source thread still running** — `AudioCapture_Stop` in `src/audio_capture.c` joined the source threads before the mix thread, whose recovery path can start a new source thread. It now joins the mix thread first.
- **Kill-feed sampler was freed under a running scan** — `KillFeedSampler_Shutdown` in `src/kill_feed_sampler.c` waited only 1 s for the worker. It now waits until the worker exits, the worker checks the stop event between template scales, and the early-exit path frees the BGRA snapshot.
- **A dead NVENC session left the replay buffer running with nothing saved** — The buffer thread checked for a `-1` submit result that `NVENCEncoder_SubmitTexture` never returns. After 300 consecutive failed submits it now stops and shows the Replay Buffer Error dialog.
- **Multi-track MP4 put audio in the wrong stream after one track failed** — `MP4Muxer_WriteFileWithMultiAudio` in `src/mp4_muxer.c` rebuilt the track-to-stream mapping from every track with samples. It now records the mapping when a stream is added, and releases the media type when `SetInputMediaType` fails.
- **F5 was refused on a still screen** — `ReplayBuffer_SaveAsync` in `src/replay_buffer.c` rejected any save after 3 s without a fresh capture frame. It now rejects only when the foreground window also covers the captured output, the exclusive-fullscreen case the check exists for.
- **Replay audio ran early after a slow save** — The audio rings in `src/audio_capture.c` hold 5 s and drop the oldest PCM when the buffer thread stops reading during a save, but `AACEncoder_Feed` advanced PTS only by frames encoded, so every later clip had audio early by the dropped amount. `AudioCapture_Read` and `AudioCapture_ReadSource` now return the capture time of the first byte returned, from a per-ring byte count and anchor, and `AACEncoder_Feed` in `src/aac_encoder.c` moves PTS forward by any gap over 8 AAC frames and logs it.
- **Manual recording never stopped cleanly and leaked memory** — `Recording_Init` was never called, so the stop event was NULL and `Recording_Stop` waited 10 s and then destroyed the encoder under the running thread. `Overlay_Create` now calls `Recording_Init` and `Overlay_Destroy` calls `Recording_Shutdown`. `EncoderCallback` in `src/recording.c` now frees each encoded frame. `RecordingThread` takes ownership of the encoder through the new `NVENCEncoder_AdoptCurrentThread`, and `Recording_Stop` takes it back after the join, so frames no longer log a thread ownership violation.
- **A hung recording thread had its pipeline freed under it** — When the thread does not exit within 10 s, `Recording_Stop` now leaves the encoder, converter and muxer in place and sets the state to ERROR, so no new recording starts on top of it.
- **Recording refused to start again after one failed start** — A failed `Recording_Start` now returns to IDLE after cleanup instead of ERROR.
- **Recording thread never exited on a dead pipeline** — `RecordingThread` checked for a `-1` result `NVENCEncoder_SubmitTexture` never returns. It now exits after 300 consecutive failed frames.
- **NVENC reported success when the frame buffer allocation failed** — `NVENCEncoder_SubmitFrame` in `src/nvenc_encoder.c` now logs and returns 0.
- **F5 stopped working until restart after a save was rejected during display recovery** — `BufferThread_HandleAccessLost` rejected a save without posting the completion message, so the in-flight flag in `src/overlay.c` never cleared and every later F5 was ignored. Both the normal and the rejected path now end in `BufferThread_CompleteSave` in `src/replay_buffer.c`.
- **Auto-clip never attached on a non-primary replay monitor** — `KillFeedSampler_Init` subtracted the capture rect's desktop coordinates from a monitor-relative region, so the scan region fell outside the capture area on any monitor not at (0,0). It now subtracts the crop offset inside the monitor. The wrong-monitor warning compared a value that was always 0 with the replay monitor index; it now checks whether the game window is on the captured output.
- **F5 could save the wrong monitor, or nothing, after Windows renumbered the displays** — The replay monitor is now stored by its PnP device ID (`[ReplayBuffer] MonitorId` in `lwsr_config.ini`) as well as its list position. `Capture_ResolveMonitor` in `src/capture.c` maps the ID to the current `EnumDisplayMonitors` index when the replay buffer starts and when Settings opens, and updates `MonitorIndex` when it moved. Existing configs adopt the ID of the monitor at their saved index, and `ReplayBuffer_Start` saves the config when the ID or index changes. If the chosen monitor is disconnected the buffer no longer falls back to another monitor; the "Replay Buffer Error" dialog says the save hotkey will not work until that monitor is connected or another is chosen in Settings.
- **F5 saved nothing when the replay monitor was not the primary** — `Capture_Init` bound DXGI output 0 and locked `targetMonitorId` to it on that first bind, so the KVM-swap gate in `Capture_SetRegion` refused every other output and the buffer thread died silently. `targetMonitorId` now names the monitor chosen by `Capture_Init` or by a `Capture_SetRegion` call that switched outputs (one writer, `SetTargetToBoundOutput` in `src/capture.c`). `Capture_ReinitDuplication` restores the crop through a new static `ApplyCrop`, which never switches outputs, so access-lost recovery still returns only to the chosen monitor. The gate and `Capture_SetMonitor` are removed. `FindOutputForRegion` returns -1 for a region that overlaps no output instead of falling back to output 0.
- **Changing the replay monitor or aspect ratio in Settings did nothing until restart** — The Source and Aspect combos in `src/settings_dialog.c` now schedule a replay pipeline reload when the value actually changed, as FPS does.
- **Replay buffer startup failures were silent** — The buffer thread now posts `WM_REPLAY_BUFFER_FAILED` (`src/constants.h`) with a `ReplayFailure` reason when it fails to start for a monitor, encoder or internal reason, and the control window shows a "Replay Buffer Error" dialog saying the save hotkey will not work. `ReplayBufferState.audioInitNotifyWnd` is renamed `uiNotifyWnd` because it now receives both messages.
- **Recording and the replay buffer could drive the shared capture state at once** — `Overlay_StartRecording` now refuses while the replay buffer runs (covering the toolbar and Enter paths, not only the Record button), and `ReplayBuffer_Start` refuses while a recording is active.
- **Hotkey rebinding could display a key that failed to register** — Replay-save and marker hotkey capture now keep the previous key and button label if `RegisterHotKey` fails, restore the old registration, log `GetLastError`, and play a warning beep instead of silently updating `g_config` to an unbound key.
- **Restoring from tray discarded visible settings/overlay windows** — `TrayIcon_Restore` now mirrors `TrayIcon_Minimize` for windows that were visible at minimize time, restoring the overlay and settings dialog when they had been shown before minimizing to tray.
- **Replay startup could miss AAC encoder initialization failures** — `WM_DEFERRED_INIT` no longer reads `g_replayBuffer.audioError` immediately after `ReplayBuffer_Start`, which became racy when replay startup was moved off the UI thread. `ReplayBufferState` now carries an `audioInitNotifyWnd`; `BufferThreadProc` posts `WM_AUDIO_INIT_COMPLETE` after async audio initialization fails, and `overlay.c` shows the existing Audio Error dialog from that message. Replay starts triggered from settings use the same notification path.
- **Replay reload could start a second buffer thread after stop timeout** — `ReplayBuffer_Stop` now returns `BOOL` and only marks the replay buffer stopped after the buffer thread actually exits. If the 10 s join times out (or wait fails), it leaves `isBuffering` true, leaves the thread handle open, and callers refuse to restart on top of the hung thread. `ReplayReloadWorker` now aborts the Stop/Start cycle on a failed stop; shutdown skips local teardown rather than freeing handles/critical sections still reachable by the hung thread.
- **Replay `bufferReady` flag could become true before a save was actually possible** — `BufferThreadProc` no longer flips `bufferReady` when entering `REPLAY_STATE_CAPTURING`; it now flips the flag only when `framesCaptured` reaches `MIN_FRAMES_FOR_SAVE`, the same point that signals `hReadyEvent`. F5 and auto-clip readiness checks now agree with `ReplayBuffer_SaveAsync`'s minimum-frame gate.
- **Audio timestamps overflowed after ~25.6 hours of continuous capture** — `AudioCapture_GetTimestamp` in `src/audio_capture.c` now uses `Util_QpcDeltaToHns` instead of the inline `(elapsed * 10000000) / perfFreq` pattern. On a 10 MHz QPC that intermediate overflows `LONGLONG` at the same ~25.6 h boundary as the replay video PTS bug, causing saved clips to drop audio because `AlignAudioToVideoWindow` sees corrupt timestamps before the video window.
- **Replay buffer silently went stale after ~25.6 hours of continuous capture** — `BufferThreadProc` in `src/replay_buffer.c` computed the wall-clock PTS for each frame as `(currentTime - captureStartTime) * 10000000LL / perfFreq.QuadPart`. On a 10 MHz QPC (Windows default) the `delta * 1e7` intermediate overflows `LONGLONG` at ~25.62 h, after which `currentSlot` becomes garbage and the CFR slot-skip check `currentSlot <= lastSubmittedSlot` is permanently true. The buffer thread kept iterating (heartbeats fine, audio fine) but stopped submitting frames, so the replay buffer slowly went stale on disk — overnight sessions had auto-clip silently dead the following day, and manual saves returned hours-old video. New `Util_QpcDeltaToHns` helper in `src/util.c` / `src/util.h` uses split-divide arithmetic that is safe for ~29 000 years on a 10 MHz QPC; the broken site is rewritten to use it. Also added a staleness self-check at the top of the buffer loop that emits a `WARNING` if `attemptCount` advances for ≥ 10 s with `frameCount` frozen, so any future "loop alive but producing nothing" failure surfaces in the log within seconds instead of going unnoticed for an entire session.
- **Audio leads video by ~0.5–1 s in saved replay clips** — `HandleSaveRequest` in `src/replay_buffer.c` was rebasing each stream to its own first sample's PTS independently: video skipped to the first keyframe (up to one GOP = `fps/2` frames ≈ 0.5 s lost from the front), audio rebased to its oldest kept sample, and each per-source track rebased to *its* oldest sample. After per-stream rebase to PTS = 0, every track started at a different wall-clock instant. The capture-side QPC anchor was also being taken twice — once inside `AudioCapture_Start` and once in `BufferThreadProc` after the audio init — adding tens of ms of additional drift. Fix: capture the QPC anchor once before audio init and pass it to `AudioCapture_StartAt` (replacing `AudioCapture_Start`); `CopyAudioSamplesForMuxing` and `CopyPerSourceSamplesForMuxing` preserve absolute (since-`t0`) PTS instead of rebasing; new `AlignAudioToVideoWindow` helper rebases every audio track against `videoOriginTs` (the absolute PTS of the first kept video frame, now wired through `FrameBuffer_GetFramesForMuxing`'s `outOriginTimestamp` out-param that was added in 1.4.1 but unused). Samples fully before `t = videoOriginTs` are dropped, samples that straddle the front edge clamp to `t = 0`, samples fully after the video window are dropped. All five tracks (video + mixed audio + up to three per-source) now share a left edge.
- **Wrong-monitor recordings after KVM swap / display topology change** — `Capture_ReinitDuplication` (`src/capture.c`) used to re-bind to `state->monitorIndex` (a DXGI output index) on every `DXGI_ERROR_ACCESS_LOST`, with no check that that index still referred to the same physical monitor. After a KVM swap (or any topology event that re-enumerated DXGI outputs), the recorder could silently start capturing a different output while the encoder kept producing the originally-configured frame size. Now identifies the capture target by **PnP device ID** (EDID-derived hardware identity) resolved via `EnumDisplayDevices` at first bind; reinit and the `Capture_SetRegion` output-switch path both refuse to bind to any output whose PnP ID does not match the locked target, leaving `accessLost = TRUE` so the buffer thread keeps polling until the real monitor reappears. Falls back to legacy index-based behaviour for displays with no PnP ID (RDP / virtual displays). New `targetMonitorId[256]` field on `CaptureState` + new static helper `FindTargetOutput` in `src/capture.c`.
- **`AreaSelector` window class was never registered → region-preview broken** — `AreaSelector_Init` (window-class registration in `src/border.c`) was defined but had no caller, so every `AreaSelector_Show` silently failed against an unregistered class and the auto-clip "show regions" preview did nothing. `WinMain` (`src/main.c`) now calls `AreaSelector_Init()` immediately after `Overlay_Create()`, logging a non-fatal warning on failure.
- **Spurious "Buffer thread hung" warning on stop** — `ReplayBuffer_Stop`'s 5 s join was shorter than the sum of inner cleanup waits (kill-feed 5 s + audio up to 12 s), so the warning fired and the AAC/FrameBuffer queues were abandoned whenever the auto-clip scanner happened to be busy at stop time. `ScanWorkerProc` in `src/kill_feed_sampler.c` now polls `hStopEvent` between templates so it exits within one template's worth of work; `KillFeedSampler_Shutdown` join reduced 5000 → 1000 ms; `ReplayBuffer_Stop` join raised 5000 → 10000 ms for audio worst-case margin. Verified on a 30 s record/stop cycle: buffer thread now exits cleanly 1.2 s after stop event.
- **The watchdog killed a healthy app after 30 s in a dialog, menu or window drag** — `CrashHandler_Heartbeat` ran only in WinMain's message loop, which modal loops bypass. The control window's 2 s `ID_TIMER_REPLAY_CHECK` timer in `src/overlay.c` now also sends the heartbeat.
- **The crash dialog closed itself after 30 s** — `DumpWriterThread` in `src/crash_handler.c` signalled completion only after the user closed the dialog, so `HandleCrash` timed out and terminated the process under it. It now signals once the dump and crash log are written, and `HandleCrash` waits for the dialog to close before terminating.
- **The close button lost settings and the last log lines** — `ID_BTN_CLOSE` in `src/overlay.c` called `ExitProcess` without `Config_Save` or `Logger_Flush`. It now saves and flushes first.
- **Settings typed into an open Settings window were lost on exit** — The save path, time limit and replay duration are read from the controls only in the settings `WM_CLOSE`, which the exit paths skipped. The close button and `Overlay_Destroy` now stop the replay buffer and then close the Settings window through `WM_CLOSE`, so no replay reload starts during exit.
- **Recordings to a folder with a non-ASCII name got a wrong file name** — The app stores and builds every path in the ANSI code page, but `src/mp4_muxer.c` converted the output path as UTF-8. All four conversions now use `CP_ACP`.
- **Debug logs filled the disk on long runs** — A log file stops at `LOG_MAX_FILE_MB` (50 MB) with a final line saying so, and startup deletes `lwsr_log_*.txt` files in the Debug folder older than `LOG_RETENTION_DAYS` (14 days). Both limits are in `src/constants.h`.

## [1.4.1] - 2026-05-28

### Added
- **Kill-feed heartbeat mirrored to debug console** — `EmitHeartbeatIfDue` in `src/kill_feed_sampler.c` now also calls `DebugConsole_Print` so live diagnostics (scans/min, best score, readback fails, last-match age, reject buckets) surface in the debug console when it's open, in addition to the file log.

### Changed
- **Inlined `displayScore` in kill-feed heartbeat log** — pure refactor in `src/kill_feed_sampler.c`, no behaviour change.
- **Win32 version resource bumped 1.3.8.0 → 1.4.1.0** (`src/lwsr.rc`). Previous tagged releases did not propagate the version into the binary; the public 1.3.8 package therefore predates every change in this changelog from 1.3.9 onward.

### Fixed
- **Build break in `replay_buffer.c`** — `HandleSaveRequest` was calling `FrameBuffer_GetFramesForMuxing` with the pre-1.4.0 three-argument signature. Updated to pass `NULL` for the new `originTimestamp` out-parameter, restoring a clean release build. Audio rebase using that timestamp can be wired up later without changing the signature again.

### Housekeeping
- Merged feature branches retired: `feature/watchdog-refactor` and `refactor/modular-capture-modes` deleted (fully merged into `main`). `feature/high-fps-support` archived as tag `archive/high-fps-support` and deleted (all valuable work already independently landed on `main`; HealthMonitor subsystem deliberately removed after CUDA NVENC rewrite obsoleted it).

## [1.4.0] - 2026-05-27

### Added
- **Recording markers** — Press F6 (configurable) to drop a timestamped bookmark during recording or replay buffering. Marker count shown in timer display. Writes a `.markers.txt` sidecar file alongside saved clips with `HH:MM:SS.mmm` timestamps. Border flashes yellow on marker drop.
- **Marker hotkey button in settings** — General tab shows current marker key with click-to-rebind.
- **Auto-clip kill feed detection** — Template-matching-based kill detection for Marathon. Scans a calibrated screen region every 2 seconds for "RUNNER DOWN" banners using Normalized Cross-Correlation (NCC). Automatically saves the replay buffer when the player gets a kill. Configurable cooldown (5–30s) and save delay (0–30s).
- **Auto-clip settings tab** — New "Auto-Clip" tab in settings with enable toggle, show-regions debug overlay, cooldown slider, and delay slider.
- **Auto-clip save delay** — Configurable delay (0–30s) between kill detection and replay save, allowing the post-kill moment to be included in the clip.
- **Auto-clip border flash** — Green border flash (distinct from yellow marker flash) on auto-clip save trigger. `Border_FlashColor(r, g, b)` API for custom flash colors.
- **Region calibration support** — Kill feed scan region stored as screen percentages (0.0–1.0) in `[AutoClip]` INI section. Resolution-agnostic — works on any monitor size.
- **Debug console for auto-clip** — Optional `AllocConsole`-based debug window showing live detection output. Toggled via "Show Regions" checkbox in Auto-Clip settings.
- **Kill-feed sampler file-log diagnostics** — Heartbeat written to `bin\Debug\lwsr_log_*.txt` every 60s with `scans`, `readback_fails` (window + lifetime), `best_score`, `last_match_age_ms`, and reject counters for cooldown / foreground / below-threshold. Throttled per-event readback-failure line (≤ 1 / 30s). All gated on `DebugConsole_IsOpen()` so off by default. Worker wait switched from `INFINITE` to a 10s quantum so the heartbeat still ticks when work flow stops entirely.
- **Multi-track audio in replay buffer** — Per-source audio output buffers (`AudioCapture_ReadSource`) and `MP4Muxer_WriteFileWithMultiAudio` for writing multiple audio tracks to saved clips.
- **AAC encoder diagnostic counters** — `AACEncoder_GetPcmBytesIngested`, `AACEncoder_GetLastEmittedTimestamp`, `AACEncoder_GetFramesEmitted` exposed for AVSYNC instrumentation. Lets save-time and tick-time logging compare ingested-PCM duration against real elapsed wall-clock time.
- **GPU readback region API** — `Capture_ReadbackRegion()` copies a sub-rect from the GPU BGRA texture to CPU memory via a reusable staging texture. Used by kill feed sampler.
- **Settings → Video source dropdown labels the primary monitor** — `Monitor N (primary)` resolved via `MonitorFromPoint` + `MONITORINFOF_PRIMARY` so users can tell which display is which without guessing.

### Changed
- **GOP interval reduced to 0.5 seconds** — `GOP_LENGTH_SECONDS` (2s) replaced with `GOP_LENGTH_FRAMES_AT(fps)` macro (`fps/2`). Saved replay clips now start within ~0.5s of requested duration instead of up to 2s short. Negligible bitrate impact on NVENC.
- **Object files moved to `bin\`** — `/Fo"bin\\"` keeps the source tree clean.

### Fixed
- **A/V desync when capture FPS drops below target** — Recording now uses real QPC-based PTS (`QPC_now - t0`) instead of synthetic `frameCount * frameInterval`. Prevents audio appearing delayed when actual fps < target fps (e.g. 112 captured at 120 label).
- **Audio/video origin mismatch in replay buffer** — `AudioCapture_StartAt(ctx, t0)` shares the same QPC reference between audio and video so PTS values align. `FrameBuffer_GetFramesForMuxing` now returns `originTimestamp` for audio rebase.
- **Missing audio track on long-uptime saves (OBS-style silence-fill)** — `MixCaptureThread` (`src/audio_capture.c`) was only emitting when WASAPI sources delivered, so any dormant or briefly-empty source caused the mix output rate to drop below 192 000 B/s. Over hours of uptime this produced an audio-shorter-than-video deficit large enough that the saved MP4 had no audio track at all (observed: `msedge_20260526_195645.mp4`, 27 654 s short after 20.7 h uptime). Mixer now starts a wall-clock rate clock on the first real PCM arrival, then unconditionally emits `processBytes` per iteration to both the mixed output buffer and every per-source ring — real PCM where sources deliver, zeroed silence for any deficit. Same approach OBS uses in `audio-io.c`. Per-source AAC tracks stay length-aligned with the mixed track. The periodic `Audio: bytes=[…]` log line reports real-PCM-bytes-read (pre-pad) so under-delivery is still visible as a diagnostic.
- **Crash (`ACCESS_VIOLATION`) when changing Replay Buffer duration while buffering** — Each dropdown click in Hours/Minutes/Seconds was triggering an in-place `ReplayBuffer_Stop` + `Start`. If `Stop` exceeded its 5 s timeout, the NVENC encoder was marked leaked and a follow-up reload crashed writing into a destroyed `CRITICAL_SECTION` (addr `0x24`). Duration changes are now collected in `g_config` during editing and applied as a single Stop/Start when the settings dialog closes.
- **UI stall (~2 s freeze) when closing settings after a replay duration change** — The close-time Stop/Start ran on the UI thread and blocked while `bufferThread` drained (heartbeat showed `MAIN last=2016ms ago`). Reload now runs on a one-shot worker thread guarded by `InterlockedCompareExchange`, so the dialog closes immediately and the recording resumes in the background.

## [1.3.12] - 2026-04-26

### Fixed
- **Aspect ratio selection was mapping to wrong ratios** — Settings dropdown stored combo index instead of the correct `Util_GetAspectRatioDimensions` index. Selecting "21:9" produced 1:1 (square) output. Now uses `CB_SETITEMDATA`/`CB_GETITEMDATA` for correct mapping.
- **Staging texture allocated every frame in NVENC encoder** — `NVENCEncoder_SubmitTexture()` was calling `CreateTexture2D`+`Release` per frame (60 GPU allocs/sec). Cached as struct field, released in `NVENCEncoder_Destroy()`.
- **NULL dereference in AAC encoder error path** — `AACEncoder_CreateEx()` called raw `Release()` on potentially NULL `outputType`/`inputType`. Replaced with `SAFE_RELEASE()`.
- **Config default mismatches** — INI fallback for Quality was `QUALITY_HIGH` (should be `QUALITY_LOSSLESS`); replay duration fallback was `60` (should be `REPLAY_DURATION_DEFAULT` = 15).
- **Static counters persisted across replay buffer restarts** — `evictLogCounter`, `audioEvictLogCounter`, `reallocFailCount` were `static` locals that never reset. Moved to struct members.
- **Duplicate `#define`s in nvenc_encoder.c** — `GOP_LENGTH_SECONDS` and `MF_UNITS_PER_SECOND` redefined locally despite being in `constants.h`.
- **GDI/GDI+ resources recreated every paint** — `border.c` and `action_toolbar.c` allocated brushes/pens/fonts per paint. Cached as file-scope statics with cleanup in shutdown.
- **`g_encoderCtx` data race** — Added `MemoryBarrier()` between struct writes and callback registration for ARM64 correctness.
- **Pixel init loop inefficiency** — Overlay's nested BGRA byte loop replaced with single-pass 32-bit fill.

### Changed
- COM threading model documented in `main.c` (STA main thread, MTA buffer thread, no cross-thread marshaling)
- `/GS-` rationale documented in `build.bat`
- `Capture_GetMonitorFromPoint()` comment clarified (always returns 0, actual matching in `Capture_SetRegion`)
- Stale "TODO: Add audio support" in `recording.h` replaced with factual note
- `config.h` aspect ratio comment updated to reference `Util_GetAspectRatioDimensions`

### Removed
- `docs/process/brainstorm.md`, `docs/process/debugging.md`, `docs/process/review.md` — consolidated

## [1.3.11] - 2026-02-14

### Changed
- **Recording now uses NVENC hardware encoder** - Same encoding path as replay buffer (symmetric architecture)
- Deleted `encoder.c`/`encoder.h` (Media Foundation path) - NVIDIA-only now, simpler codebase
- Added `StreamingMuxer` API to mp4_muxer for real-time MP4 writing (vs batch mode for replay saves)
- Moved `Encoder_GenerateFilename` to `util.c` as `Util_GenerateRecordingFilename`
- Updated all shared module docstrings with "SHARED BY:" annotations for clarity

### Fixed
- **NVENC flush loop** - Flushed frames are now actually written to muxer (was silently discarding)
- **Division guard** - Added fps=0 protection in recording thread

### Documentation
- Added "Verify, don't assume" design principle to coding rules
- Reorganized Design Principles into Scope/Process/Implementation categories
- Updated FILE_MANIFEST.md - removed encoder.c, updated recording.c description

## [1.3.10] - 2026-02-12

### Changed
- **Volume controls now editable** - Volume values can be typed directly in addition to using sliders
- Volume edit boxes use `ES_CENTER` alignment for cleaner appearance
- Volume sliders now use `TBS_TRANSPARENTBKGND` for better dark theme integration

## [1.3.9] - 2026-02-11

### Added
- **Audio volume boost support** - Volume settings now allow 0-400% (up to 4x gain) for quiet sources like microphones
- Added `AUDIO_VOLUME_MAX` constant (400) in constants.h

### Changed
- Config validation now uses `AUDIO_VOLUME_MAX` instead of hardcoded 100
- Volume sliders support 0-400% range to match boost capability

### Planned (FEATURE_PLANS.md)
- **Error Notifications** (new section #9) - Configurable popup/audio notifications when audio or video capture fails
  - Draggable notification positioning with test button
  - Windows sounds or custom audio file support
  - Auto-dismiss with configurable timeout
  - 30-second cooldown per device to prevent spam
- Added error notifications reference to Settings Pane Reorganization (General tab)

## [1.3.8] - 2026-02-08

### R2 Code Review Complete
Second-pass systematic review of all 46 source files against CODING_BEST_PRACTICE.md.

**Summary:** 70+ issues fixed across R1 and R2 passes. Codebase reduced by ~15-20% dead weight.

### Removed (R2 - unused includes)
- `<stdio.h>` from gdiplus_api.c
- `<mferror.h>` from encoder.c, mp4_muxer.c
- `<d3d11_1.h>` from gpu_converter.h
- `<string.h>` from leak_tracker.c
- `"config.h"` from leak_tracker.c (redundant - via leak_tracker.h → main.h)
- `"logger.h"` from util.c
- `"constants.h"` from util.h

### Removed (R2 - unused functions/declarations)
- `NVENCEncoder_IsAvailable`, `NVENCEncoder_ForceCleanupLeaked` from nvenc_encoder.h
- `Overlay_SetMode`, `Overlay_GetSelectedRegion`, `Overlay_SetRecordingState`, `Recording_Start`, `Recording_Stop` from overlay.h (made static in .c)
- `Config_GetPath` declaration (made static in config.c)
- 4 GDI+ function pointers from gdiplus_api.h: `AddPathLine`, `StartPathFigure`, `FillRectangle`, `DrawRectangle`

### Removed (R2 - unused constants/fields)
- `capturing` field from CaptureState struct
- `REPLAY_STATE_SAVING`, `REPLAY_STATE_RECOVERING` enum values
- `THREAD_AUDIO_SRC2` (all 3 audio source threads share `THREAD_AUDIO_SRC1`)
- 13 constants from constants.h: `MF_UNITS_PER_MILLISECOND`, `QP_INTRA_OFFSET`, `NVENC_NUM_BUFFERS`, `AUDIO_DEVICE_ID_MAX_LEN`, `AUDIO_VOLUME_MIN/MAX`, `MUTEX_ACQUIRE_TIMEOUT_MS`, `EVENT_WAIT_TIMEOUT_MS`, `THREAD_JOIN_TIMEOUT_MS`, `LOG_RATE_LIMIT`, `CONTROL_WINDOW_TOP_OFFSET`, `GDIP_STROKE_OFFSET`, `OVERLAY_HIDE_SETTLE_MS`

### Removed (R2 - dead code)
- `ALLOW_TERMINATE_THREAD` code block (~50 lines) from replay_buffer.c - TerminateThread approach doesn't work for NVENC
- Duplicate `AAC_LC_PROFILE_LEVEL`/`AAC_OUTPUT_BUFFER_SIZE` definitions

### Fixed (R2 - resource leaks)
- Wired `Overlay_Destroy()` into main.c cleanup (was never called - leaked tray icon, windows)
- Wired `AudioCapture_Shutdown()` into main.c (was leaking g_audioEnumerator)
- Wired `AudioDevice_Shutdown()` into main.c cleanup

### Changed (R2 - documentation)
- Updated docstrings in border.c, border.h, audio_device.c to match FILE_MANIFEST.md

## [1.3.7] - 2026-02-08

### Removed (R2 code review - leak_tracker.h)
- Redundant `<windows.h>` include from leak_tracker.h - already included via main.h

## [1.3.6] - 2026-02-08

### Removed (YAGNI)
- **Deleted `mem_utils.c`** - Debug memory tracking implementation that was never used
  - `DEBUG_MALLOC`/`DEBUG_FREE` macros existed but no code called them
  - `leak_tracker.c` already provides domain-level tracking (NVENC frames, AAC samples, MF objects)
  - Removed `LWSR_DEBUG_MEMORY` build flag from debug builds
- Removed debug tracking section from `mem_utils.h` (kept SAFE_* macros, CHECK_* helpers, MF_LOCK_BUFFER)

## [1.3.5] - 2026-02-08

### Changed (R2 code review - cleanup)
- **Renamed `app_context.h` to `main.h`** - honest name for what it does (extern declarations for main.c globals)
- Removed 4 unused struct definitions from main.h: `AppContext`, `RecordingContext`, `ReplayAudioContext`, `ReplayVideoContext` - YAGNI scaffolding for never-implemented "unified context" architecture
- Slimmed main.h from 175 lines to 22 lines

### Fixed (R2 code review)
- **`audio_guids.h` had broken `#ifdef`/`#else` branches** - both branches contained identical code (copy-paste error); simplified to single set of GUID definitions
- Slimmed audio_guids.h from 52 lines to 25 lines

## [1.3.4] - 2026-02-06

### Removed (R2 code review - config)
- `Config_GetPath()` declaration from config.h - made static in config.c (only used internally)

## [1.3.3] - 2026-02-06

### Fixed
- **Critical cleanup bug: `Overlay_Destroy()` was dead code since v0.9**
  - Function existed but was never called from main.c shutdown sequence
  - Consequence: System tray icon leaked (ghost icons), recording thread orphaned on exit,
    overlay windows leaked, ActionToolbar and Border modules never shut down
  - Now properly wired into main.c cleanup path

### Removed (R2 code review)
- `Overlay_GetWindow()` - declared but never called
- Unused `<wmcodecdsp.h>` include from aac_encoder.c
- Unused `"constants.h"` include from aac_encoder.h
- Unused `<functiondiscoverykeys_devpkey.h>` from audio_capture.c
- Unused `"audio_device.h"` include from audio_capture.h

### Fixed (R2 code review)
- Wired `AudioCapture_Shutdown()` into main.c (was leaking g_audioEnumerator COM object)
- Wired `AudioDevice_Shutdown()` into main.c cleanup

## [1.3.2] - 2026-02-05

### Fixed
- **Video playback stutter eliminated** - Switched to synthetic timestamps (OBS-style)
  - Root cause: Wall-clock timestamps reflected capture jitter (4-20ms frame gaps)
  - Fix: Frame N now gets timestamp `N × frameInterval` regardless of actual capture time
  - Result: 0ms jitter (was 15.68ms), perfectly uniform frame durations
  - Verified smooth playback in VLC and mpv

### Fixed (minor)
- Corrected variable name bug in status logging (`realElapsedSec` → `logElapsedSec`)

## [1.3.1] - 2026-02-02

### Removed
- **HealthMonitor module deleted** (~550 lines) - recovery logic obsolete after CUDA fix
  - D3D11 deadlocks were the only failure mode HealthMonitor recovered from
  - CUDA-based NVENC eliminated that failure mode entirely
  - Heartbeat logging remains in logger.c for debugging visibility

### Changed
- **Documentation reorganized**
  - `CLAUDE.md` → `docs/CODING_BEST_PRACTICE.md` with audit checklist
  - Added `docs/FILE_MANIFEST.md` - one-liner purpose per source file
  - Trimmed architecture docs to essentials
  - Deleted obsolete: `DEBUGGING_GUIDE.md`, `GLOBAL_VARIABLES_AUDIT.md`, `TODO.md`

## [1.3.0] - 2026-01-31

### Changed
- **NVENC encoder rewritten to use CUDA path (OBS-style)**
  - Replaced D3D11-based NVENC with CUDA-based implementation
  - NVENC session now uses `NV_ENC_DEVICE_TYPE_CUDA` instead of `NV_ENC_DEVICE_TYPE_DIRECTX`
  - Frame flow: Desktop Duplication → GPU Convert → CPU Readback → CUDA Upload → NVENC
  - Eliminates all D3D11↔NVENC resource sharing that caused driver deadlocks

### Fixed
- **GPU stall/deadlock issue RESOLVED** - Root cause was D3D11 cross-device synchronization
  - Old path: Desktop Duplication D3D11 device + separate NVENC D3D11 device + KeyedMutex = driver deadlock
  - New path: CUDA context owns NVENC, no D3D11 involvement in encoding = no deadlock
  - Tested 53+ minutes continuous 120fps encoding with zero stalls

### Technical Details
- CUDA functions loaded dynamically from nvcuda.dll (like OBS cuda-helpers.c)
- Uses `cuArray3DCreate` for NV12 input surfaces
- Uses `cuMemcpy2D` to upload CPU frames to CUDA arrays  
- Sync encode mode (no async complexity needed)
- `NVENCEncoder_SubmitTexture()` compatibility shim does CPU readback internally

### Removed
- D3D11 device creation for NVENC (was separate from capture device)
- KeyedMutex synchronization between devices
- Async encode thread and completion queue
- Session leak tracking (no longer needed without stalls)

## [1.2.19] - 2026-01-29

### Changed
- **HealthMonitor architecture redesign (split execution model)**
  - HealthMonitor now executes recovery directly instead of posting to UI thread
  - Only `ReplayBuffer_Start()` runs on main thread (requires COM for audio)
  - Removes separate cleanup thread (Q12 decision)
  - New messages: `WM_WORKER_RESTART` (recovery ok), `WM_WORKER_FAILED` (permanent failure)
  - Renamed `REPLAY_STATE_STALLED` → `REPLAY_STATE_RECOVERING`
  - Added `THREAD_HEALTH_MONITOR` enum (separate from `THREAD_WATCHDOG`)

### Added
- **Recovery failure tracking**: 3 recoveries in 5 minutes triggers permanent disable
- **Debug hotkey**: Ctrl+Shift+D forces recovery test (only when debugLogging=true)
- **docs/HEALTHMONITOR_ARCHITECTURE_DESIGN.md**: Comprehensive design document with 13 Q&A decisions

### Fixed
- **Removed ScheduleCleanup/CleanupThread** - recovery now inline in HealthMonitor thread
- **Thread state differentiation**: Crashed threads get cleanup, hung threads get abandoned (prevents deadlock)

### Documentation
- Updated CLAUDE.md heartbeat pattern section
- Updated REPLAY_BUFFER_ARCHITECTURE.md with new flow diagram
- Design doc captures rationale for breaking main-thread convention (Q11)

## [1.2.18] - 2026-01-26

### Added
- **IMFMediaBuffer Lock/Unlock helper macros in mem_utils.h**
  - `MF_LOCK_BUFFER()`: Lock with HRESULT check, LWSR_ASSERT, NULL validation, and lock flag tracking
  - `MF_LOCK_BUFFER_LOG()`: Same as above with logging on failure
  - `MF_UNLOCK_BUFFER()`: Safe unlock that only unlocks if lock flag is TRUE

### Fixed
- **aac_encoder.c (ProcessOutput)**: CRITICAL - Lock() return value was not checked; Unlock() was called unconditionally even if Lock() failed
- **aac_encoder.c (AACEncoder_Feed)**: Added LWSR_ASSERT and defensive NULL check after Lock()
- **mp4_muxer.c (WriteVideoSampleToWriter)**: Added LWSR_ASSERT and defensive NULL check after Lock() with proper Unlock on error
- **mp4_muxer.c (WriteAudioSampleToWriter)**: Added LWSR_ASSERT and defensive NULL check after Lock() with proper Unlock on error
- **encoder.c (Encoder_WriteFrame)**: Added LWSR_ASSERT and defensive NULL check after Lock()

### Improved
- **Defensive NULL checks after all IMFMediaBuffer::Lock() operations**
  - All 5 Lock() call sites now verify HRESULT before using buffer pointer
  - All 5 Lock() call sites have LWSR_ASSERT() for debug builds
  - All 5 Lock() call sites have runtime NULL checks for release builds
  - All 5 Lock() call sites have corresponding Unlock() on both success and error paths

## [1.2.17] - 2026-01-26

### Improved
- **Consolidated goto-cleanup pattern enforcement across codebase**
  - Audited 26 functions acquiring 3+ resources (see summary below)
  - Standardized on `SAFE_RELEASE`, `SAFE_FREE`, `SAFE_CLOSE_HANDLE`, `SAFE_COTASKMEM_FREE` macros
  - All cleanup paths now use SAFE_* macros instead of raw `Release()`/`free()`/`CloseHandle()`

### Changed
- **replay_buffer.c**: Refactored `ReplayBuffer_Init` from inline cleanup to proper goto-cleanup pattern
- **replay_buffer.c**: `ReplayBuffer_Shutdown` now uses `SAFE_CLOSE_HANDLE` for event handles
- **audio_capture.c**: `CreateSource` and `DestroySource` now use `SAFE_FREE`, `SAFE_RELEASE`, `SAFE_COTASKMEM_FREE`
- **audio_capture.c**: `AudioCapture_Create` refactored to goto-cleanup pattern with `SAFE_FREE`
- **audio_capture.c**: `AudioCapture_Destroy` now uses `SAFE_FREE`
- **gpu_converter.c**: `GPUConverter_Shutdown` now uses `SAFE_RELEASE` for all COM objects
- **aac_encoder.c**: `AACEncoder_Destroy` now uses `SAFE_FREE` and `SAFE_RELEASE`
- **frame_buffer.c**: `FrameBuffer_Init` refactored to goto-cleanup pattern with `SAFE_FREE`

### Added
- **mem_utils.h**: Multi-resource function comment template for documenting functions with 3+ resources

### Audit Summary
- 22 functions properly using goto-cleanup with SAFE_* macros ✅
- 3 functions fixed in this release (FrameBuffer_Init, AudioCapture_Create, AudioCapture_Destroy)
- 5 GDI/GDI+ functions use manual cleanup (acceptable pattern for these APIs)

## [1.2.16] - 2026-01-26

### Added
- **Dedicated HealthMonitor thread for stall detection**
  - New `health_monitor.h/c`: monitors worker thread heartbeats every 500ms
  - Detects soft stalls (2s warning) and hard stalls (5s critical)
  - Posts `WM_WORKER_STALLED` to UI thread for safe recovery
  - Spawns cleanup thread to safely terminate stalled threads
  - Replaces old timer-based detection that could block UI thread

### Fixed
- **Stall recovery now works correctly** - `WM_WORKER_STALLED` posted to `g_controlWnd` (where handler lives) instead of `g_overlayWnd`

### Verified
- 13+ hour continuous run: 2.9M frames @ 60 FPS, zero stalls, stable leak tracker deltas

## [1.2.15] - 2026-01-24

### Improved
- **Comprehensive line-by-line code review with fixes across 9 files**
  - Systematic review of error handling, resource management, and thread safety
  - All identified issues fixed and committed

### Fixed

**logger.c:**
- Implement missing `Logger_GetHeartbeatAge()` function (was declared but not defined)
- Fix `Logger_LogThread()` to use atomic read for `g_log.initialized`
- Add explicit casts for format specifiers in heartbeat status

**config.c:**
- Check `GetModuleFileNameA` return value, handle truncation
- Handle `strrchr()` returning NULL (no backslash in path)
- Check `CreateDirectoryA` result, fallback on failure
- Validate loaded config values (format, quality, replay duration, FPS, volumes)

**audio_device.c:**
- Check `GetCount()` HRESULT before using count
- Check all `GetId()` HRESULTs (5 occurrences)
- `GetDefaultOutput`/`GetDefaultInput` now return FALSE if GetId fails
- Replace inefficient `AudioDevice_GetById` (was enumerating all devices) with direct `IMMDeviceEnumerator::GetDevice` lookup
- Query `IMMEndpoint` for proper device type detection
- Add `IID_IMMEndpoint` GUID to audio_guids.h

**border.c:**
- Check `GetDC(NULL)` and `CreateCompatibleDC` return values
- Use goto cleanup pattern in `UpdateBorderBitmap`/`UpdatePreviewBorderBitmap`
- Fix duplicate `SetLayeredWindowAttributes` call (first was ineffective without WS_EX_LAYERED)
- Check `CreateWindowExA` return in `AreaSelector_Show`
- Use `GET_X_LPARAM`/`GET_Y_LPARAM` for proper signed coordinates

**action_toolbar.c:**
- Check `GetDC(NULL)` and `CreateCompatibleDC` return values
- Use goto cleanup pattern in `UpdateToolbarBitmap`
- Check `RegisterClassExA` return value (allow ERROR_CLASS_ALREADY_EXISTS)
- Use `GET_X_LPARAM`/`GET_Y_LPARAM` for proper signed coordinates
- Include `<windowsx.h>` with `#undef DeleteFont` to avoid macro conflict

**gdiplus_api.c:**
- Add failure checks for manual `GetProcAddress` calls (`BrushDelete`, `PenDelete`, `SetTextRenderingHint`, `DrawRectangle`, `CreatePen1`)

**util.c:**
- Add defensive division by zero protection in `Util_CalculateTimestamp`
- Add defensive division by zero protection in `Util_CalculateFrameDuration`
- `Util_CalculateAspectRect` returns sourceBounds if ratioW/H <= 0 (native mode)

**mem_utils.c:**
- Add integer overflow check in `MemDebug_Calloc` before `count * size` multiplication

**main.c:**
- Check `CreateMutexA` for `ERROR_ALREADY_EXISTS` (race condition between instances)
- Add `GdiplusAPI_Shutdown` to `Capture_Init` failure cleanup path
- Add `GdiplusAPI_Shutdown` to `Overlay_Create` failure cleanup path
- Add logger fallback when exe path has no backslash

---

## [1.2.14] - 2026-01-20

### Security
- **Comprehensive null pointer check audit at public API boundaries**
  - Added defensive runtime null guards to all public functions that had only debug assertions
  - Ensures release builds don't crash from null pointer dereferences when LWSR_ASSERT is disabled
  - Pattern: `LWSR_ASSERT(ptr != NULL)` for debug + `if (!ptr) return FALSE/NULL/0;` for production

### Technical Details

**Files modified with new null guards:**
- `capture.c` - 11 functions: Init, SetRegion, SetMonitor, SetAllMonitors, GetRefreshRate, ReinitDuplication, GetMonitorBoundsByIndex, GetMonitorFromPoint, GetAllMonitorsBounds, GetWindowRect, EnumMonitors
- `encoder.c` - 2 functions: Encoder_Init, Encoder_WriteFrame
- `border.c` - 3 functions: Border_Init, PreviewBorder_Init, AreaSelector_Init (HINSTANCE parameter)
- `action_toolbar.c` - 1 function: ActionToolbar_Init (HINSTANCE parameter)
- `logger.c` - 1 function: Logger_Init (filename/mode parameters)
- `overlay.c` - 2 functions: Overlay_Create (HINSTANCE), Overlay_GetSelectedRegion (RECT* region)
- `config.c` - 3 functions: Config_GetPath, Config_Load, Config_Save
- `util.c` - 1 function: Util_GetAspectRatioDimensions (ratioW/ratioH parameters)

**Already protected (no changes needed):**
- All `*_Destroy`, `*_Shutdown`, `*_Stop` functions
- AudioCapture_*, SampleBuffer_*, NVENCEncoder_*, AACEncoder_*, ReplayBuffer_*, GPUConverter_*, Mp4Muxer_* modules

---

## [1.2.13] - 2026-01-20

### Improved
- **Continued function refactoring for mp4_muxer.c and audio_capture.c**
  - Extended the refactoring effort to remaining long functions
  - Each helper has single responsibility with descriptive names and doc comments
  - No functional changes - same behavior, better code organization

### Technical Details

**mp4_muxer.c - Muxer Helpers:**
- `CreateHEVCMediaType()` - Creates IMFMediaType for HEVC video stream with sequence header
- `CreateAACMediaType()` - Creates IMFMediaType for AAC audio stream with AudioSpecificConfig
- `WriteVideoSampleToWriter()` - Writes single video sample to sink writer
- `WriteAudioSampleToWriter()` - Writes single audio sample to sink writer
- Both `MP4Muxer_WriteFile` and `MP4Muxer_WriteFileWithAudio` now share these helpers
- `MP4Muxer_WriteFileWithAudio` reduced from ~260 lines to ~120 lines

**audio_capture.c - Mix Thread Helpers:**
- `IsSourceDormant()` - Checks if audio source is dormant (no recent packets from virtual devices)
- `ReadFromSourceBuffer()` - Reads audio data from source's ring buffer
- `MixAudioSamples()` - Mixes multiple audio sources with volume and peak tracking
- `WriteMixedToBuffer()` - Writes mixed audio to context's output ring buffer
- `MixCaptureThread` reduced from ~250 lines to ~140 lines

**Codebase Review Complete:**
All source files reviewed for functions over 100 lines. Remaining long functions not refactored due to:
- Goto-cleanup patterns where extraction would hurt error handling clarity (aac_encoder.c, nvenc_encoder.c)
- Step-based comments already providing good readability (nvenc_encoder.c, capture.c)
- Flat repetitive operations without complex logic (config.c)
- Standard entry point patterns (main.c WinMain)

---

## [1.2.12] - 2026-01-20

### Improved
- **Refactored long functions for better maintainability**
  - Extracted helper functions from functions exceeding 100 lines
  - Each helper has single responsibility with descriptive names and doc comments
  - No functional changes - same behavior, better code organization

### Technical Details

**overlay.c - Settings Window Helpers:**
- `CreateOutputSettings()` - Format & quality dropdown creation
- `CreateCaptureCheckboxes()` - Mouse cursor & border checkbox creation
- `CreateTimeLimitControls()` - Hour/minute/second dropdown creation
- `CreateSavePathControls()` - Save path edit box and browse button
- `SettingsLayout` struct - Consolidated layout parameters for UI creation

**overlay.c - Control Panel WM_DRAWITEM Helpers:**
- `DrawModeButton()` - Renders capture mode buttons with selection/hover state
- `DrawRecordButton()` - Renders record button (red circle) / stop button (white square)
- `DrawMDL2IconButton()` - Draws Windows 11-style Segoe MDL2 Assets icon buttons
- `DrawRecordingPanel()` - Renders timer+stop panel with anti-aliased GDI+ graphics
- WM_DRAWITEM handler reduced from ~200 lines to ~50 lines

**replay_buffer.c - BufferThreadProc Helpers (previous session):**
- `InitCaptureRegion()` - Sets up monitor bounds for capture
- `ApplyAspectRatioAdjustment()` - Crops capture region for target aspect ratio
- `InitVideoPipeline()` - GPU converter + NVENC encoder initialization
- `InitAudioPipeline()` - WASAPI + AAC encoder setup
- `ShutdownAudioPipeline()` / `ShutdownVideoPipeline()` - Cleanup helpers
- `CopyAudioSamplesForMuxing()` / `FreeAudioSampleCopies()` - Audio sample management
- `HandleSaveRequest()` - Complete save operation handler
- BufferThreadProc main loop reduced from ~500 lines to ~150 lines

---

## [1.2.11] - 2026-01-20

### Improved
- **Consolidated GDI+ API loading into shared module**
  - Created `gdiplus_api.h/.c` to eliminate ~200 lines of duplicate GDI+ code between `overlay.c` and `action_toolbar.c`
  - Single `GdiplusFunctions` struct consolidates 25+ function pointers
  - Global `g_gdip` instance initialized once in `main.c`, shared by both modules
  - Improves maintainability: GDI+ changes now only need to be made in one place

### Fixed
- **Windows SDK macro conflict with GDI+ field names**
  - Issue: `DeleteBrush` and `DeletePen` are Windows SDK macros that expand to `DeleteObject`
  - Symptoms: Compiler error "struct GdiplusFunctions has no field DeleteObject"
  - Fix: Renamed struct fields to `BrushDelete` and `PenDelete` to avoid macro expansion
  - `gdiplus_api.c` uses explicit `GetProcAddress()` calls for these two functions

### Technical Details
- `gdiplus_api.h`: GDI+ types, function pointer typedefs, `GdiplusFunctions` struct, `extern g_gdip`
- `gdiplus_api.c`: `GdiplusAPI_Init()` loads gdiplus.dll, `GdiplusAPI_Shutdown()` releases resources
- `main.c`: Calls `GdiplusAPI_Init(&g_gdip)` before UI creation, `GdiplusAPI_Shutdown(&g_gdip)` at exit
- `overlay.c`: Removed `InitGdiPlus()`/`ShutdownGdiPlus()`, now uses shared `g_gdip`
- `action_toolbar.c`: Removed `InitToolbarGdiPlus()`/`ShutdownToolbarGdiPlus()`, now uses shared `g_gdip`
- Thread safety: All GDI+ operations remain main-thread-only (UI operations)

---

## [1.2.10] - 2026-01-19

### Improved
- **Added assertions throughout codebase for early error detection**
  - Created `LWSR_ASSERT` macro that logs before asserting for better diagnostics
  - Added `LWSR_ASSERT_MSG` variant for custom error messages
  - Assertions can be disabled in release builds via `LWSR_DISABLE_ASSERTS`
  - Added precondition assertions to all public-facing API functions
  - Added invariant checks for buffer indices, counts, and state consistency
  - Logger module uses standard `assert()` to avoid circular dependency

### Technical Details
- `constants.h`: Added `LWSR_ASSERT` and `LWSR_ASSERT_MSG` macros
- Modules updated with assertions:
  - `logger.c`: Format strings non-null, thread IDs in range
  - `config.c`: Config pointers non-null, buffer sizes valid
  - `capture.c`: State/bounds/region validation, monitor indices >= 0
  - `encoder.c`: Output paths non-null, dimensions positive
  - `sample_buffer.c`: Buffer indices in bounds, counts non-negative
  - `replay_buffer.c`: State pointers, config validation
  - `mp4_muxer.c`: Sample arrays, config validity
  - `audio_capture.c`: Context pointers, buffer sizes
  - `aac_encoder.c`: Encoder state, PCM data
  - `nvenc_encoder.c`: Device pointers, texture handles
  - `gpu_converter.c`: Converter state, texture validation
  - `util.c`: Dimension/FPS positive, string pointers non-null
- Assertions catch programming errors during development without runtime overhead in release builds

---

## [1.2.9] - 2026-01-19

### Improved
- **Standardized error handling across entire codebase**
  - All HRESULT checks now use `FAILED()`/`SUCCEEDED()` macros exclusively
  - Fixed `nvenc_encoder.c`: changed `hr != S_OK` to `FAILED(hr)` for correct device-removed detection
  - Added missing error logging in `gpu_converter.c` for `CreateVideoProcessorInputView` and `VideoProcessorBlt` failures
  - Documented error handling pattern in header comment of all 17 source files
  - Project-wide standards documented in `main.c` header

- **Live debug logging toggle**
  - Debug logging checkbox now takes effect immediately (no restart required)
  - Toggling off gracefully shuts down logger with final "disabled" message

- **Reduced log verbosity**
  - Removed 9 per-frame debug logs from NVENC encoder (was ~540 lines/sec at 60fps)
  - Logs now contain only meaningful events: init/shutdown, errors, rate-limited warnings

### Technical Details
- Error patterns used: goto-cleanup (multi-resource), early-return (validation), continue-on-error (loops)
- All functions return BOOL/NULL for error propagation; callers must check
- Thread-safe flags use `InterlockedExchange`/`InterlockedCompareExchange`
- See `mem_utils.h` for goto-cleanup pattern examples

---

## [1.2.8] - 2026-01-19

### Fixed
- **COM object lifecycle audit - memory leaks in error paths**
  - `aac_encoder.c` `ProcessOutput()`: Fixed leak when `MFCreateSample`/`MFCreateMemoryBuffer` fails
  - `aac_encoder.c` `AACEncoder_Create()`: Unified `MFTEnumEx` cleanup paths (was split into two branches)
  - `aac_encoder.c` `AACEncoder_Feed()`: Added error checking for `MFCreateSample`, `MFCreateMemoryBuffer`, and `Lock()`
  - `mp4_muxer.c` `WriteFileWithAudio()`: Fixed leaks when `Lock()` or `MFCreateSample()` fails in write loops

### Technical Details
- All 19 source files audited for COM lifecycle management
- Pattern enforced: check HRESULT → release on failure → cascade cleanup
- Hot-path functions (called per-frame) now have proper error handling
- Prevents memory accumulation during long recording sessions
- Files with exemplary patterns: `gpu_converter.c`, `nvenc_encoder.c`, `capture.c`

---

## [1.2.7] - 2026-01-19

### Fixed
- **Integer overflow protection for large resolutions**
  - Frame buffer size calculations now use `size_t` to prevent 32-bit overflow
  - Added overflow validation before memory allocations in `sample_buffer.c`
  - `encoder.c`: Buffer size uses safe 64-bit math, validates against `MAXDWORD` for Media Foundation API
  - `capture.c`: Row bytes calculation uses `size_t` for proper `memcpy` size
  - `util.c`: Megapixels calculation casts to `size_t` before multiplication
  - `replay_buffer.c`: RAM estimation and audio allocation include overflow checks

### Technical Details
- Pattern: `(size_t)width * (size_t)height * BYTES_PER_PIXEL` prevents overflow before cast
- Overflow check pattern: `if (count > 0 && allocSize / count != elementSize)` detects wrap
- Affected calculations: frame buffers, sample arrays, muxer allocations
- Enables safe operation with 8K+ resolutions and multi-monitor setups
- Graceful failure (returns error) instead of crash/corruption on extreme resolutions

---

## [1.2.6] - 2026-01-19

### Fixed
- **Thread safety audit - race conditions eliminated**
  - `g_isRecording` and `g_isSelecting` changed from `BOOL` to `volatile LONG` with atomic operations
  - `g_stopRecording` loop condition now uses `InterlockedCompareExchange` for proper memory barrier
  - All reads/writes of recording state flags use `InterlockedExchange`/`InterlockedCompareExchange`
  - Encoder `initialized` and `recording` flags now use atomic operations across threads
  - Logger `g_logRunning` and `g_logInitialized` use atomic operations
  - **Audio capture** `ctx->running`, `src->active`, `src->deviceInvalidated` now atomic operations
  - **Crash handler** `g_watchdogRunning`, `g_crashInProgress` now use atomic operations for thread safety
  - **NVENC encoder** `enc->stopThread`, `enc->deviceLost` now use atomic operations for output thread safety
  
### Changed
- **Atomic operations for all shared flags**
  - Recording thread loop: `while (!InterlockedCompareExchange(&g_stopRecording, 0, 0))`
  - Recording state checks: `InterlockedCompareExchange(&g_isRecording, 0, 0)`
  - State transitions: `InterlockedExchange(&g_isRecording, TRUE/FALSE)`
  - Encoder state: `InterlockedExchange(&state->initialized, TRUE/FALSE)`
  - Logger state: `InterlockedExchange(&g_logInitialized, TRUE/FALSE)`
  - Audio sources: `InterlockedExchange(&src->active, TRUE/FALSE)`
  - Audio context: `InterlockedCompareExchange(&ctx->running, 0, 0)` in thread loops
  - Watchdog: `InterlockedCompareExchange(&g_watchdogRunning, 0, 0)` in loop
  - NVENC output: `InterlockedCompareExchange(&enc->stopThread, 0, 0)` in loop
  - NVENC device lost: `InterlockedExchange(&enc->deviceLost, TRUE)` on errors
  - Crash in progress: `InterlockedCompareExchange(&g_crashInProgress, TRUE, FALSE)` (CAS)

### Technical Details
- Race condition pattern fixed: bare `while(!flag)` loops → atomic reads with memory barriers
- TOCTOU (time-of-check-time-of-use) bugs eliminated in state checks
- All cross-thread flag access now uses Windows Interlocked* functions
- Changed `volatile BOOL` → `volatile LONG` for proper atomic semantics
- Files affected: `main.c`, `overlay.c`, `encoder.c`, `encoder.h`, `logger.c`, `audio_capture.c`, `audio_capture.h`, `crash_handler.c`, `nvenc_encoder.c`

---

## [1.2.5] - 2026-01-19

### Added
- **Memory safety utilities** - New `mem_utils.h` and `mem_utils.c` files
  - `SAFE_FREE`, `SAFE_RELEASE`, `SAFE_CLOSE_HANDLE`, `SAFE_COTASKMEM_FREE` macros
  - Null-checked cleanup that sets pointers to NULL after release (prevents double-free/use-after-free)
  - Optional debug memory tracking via `LWSR_DEBUG_MEMORY` flag
  - `CHECK_ALLOC` macro for consistent allocation error handling

### Fixed
- **Memory leak in sample_buffer.c** - `WriteToFile` and `GetSamplesForMuxing` leaked array when no samples copied
- **Memory leak in aac_encoder.c** - `MFTEnumEx` leaked activates array when encoder count was 0
- **Memory leak in audio_capture.c** - `MixCaptureThread` missing NULL check after malloc
- **Memory leak in replay_buffer.c** - Missing `GPUConverter_Shutdown` on `SampleBuffer_Init` failure path
- **Inconsistent cleanup in capture.c** - `frameBufferSize` not reset properly on malloc failure

### Changed
- **Goto-cleanup pattern** - Refactored 8+ functions across 6 files to use structured cleanup
  - `capture.c`: `Capture_Init`, `InitDuplicationForOutput`, `ReleaseDuplication`, `Capture_Shutdown`
  - `encoder.c`: `Encoder_Init`, `Encoder_WriteFrame`
  - `mp4_muxer.c`: `MP4Muxer_WriteFile`, `MP4Muxer_WriteFileWithAudio`
  - `aac_encoder.c`: `AACEncoder_Create`
  - `audio_device.c`: `EnumerateDeviceType`
  - `audio_capture.c`: `CreateSource`
- **SAFE_RELEASE macro adoption** - All cleanup blocks now use shared macros instead of inline Release/NULL

---

## [1.2.4] - 2026-01-19

### Added
- **Debug logging toggle** - New checkbox in settings to enable/disable debug logging
  - Off by default for normal use (no performance overhead)
  - When enabled, logs are saved to `Debug/` folder next to the executable
  - Timestamped log files preserve history for troubleshooting
- **Audio device invalidation handling** - Graceful handling when audio devices are removed
  - Detects `AUDCLNT_E_DEVICE_INVALIDATED` and `AUDCLNT_E_SERVICE_NOT_RUNNING`
  - Logs device invalidation events for debugging
  - Consecutive error counting to detect sustained failures

### Fixed
- **D3D11 GPU synchronization** - Added `Flush()` calls before NVENC operations
  - Prevents potential hangs when GPU device becomes invalid
  - Based on NVIDIA forum recommendations for D3D11/NVENC interop
- **Settings window dimensions** - Consolidated to single constant (`SETTINGS_WIDTH`, `SETTINGS_HEIGHT`)
  - Fixes bug where window size was defined in two places with different values

### Changed
- **Repo cleanup** - Removed build artifacts and empty folders
  - Updated `.gitignore` to exclude `tools/*.exe`, `tools/*.obj`, and `Debug/`
  - Removed empty `bin/WinSpy/` folder

---

## [1.2.3] - 2026-01-15

### Fixed
- **Instant close** - App now closes instantly instead of 5-7 second delay
  - Root cause: NVIDIA driver DLL cleanup during normal process teardown
  - Solution: Use `ExitProcess(0)` after proper resource cleanup to bypass slow driver unload
  - Window hidden immediately on close to prevent visual artifacts
- **AAC encoder fallback** - Generate AudioSpecificConfig if encoder doesn't provide one
  - Prevents potential muxing issues on some systems
- **DXGI device removal handling** - Added explicit handling for `DXGI_ERROR_DEVICE_REMOVED` and `DXGI_ERROR_ACCESS_LOST`
  - Improves robustness during GPU driver updates or display changes
- **Bitrate calculation overflow** - Use double precision for intermediate calculation
  - Prevents potential overflow with high resolution/fps combinations

### Changed
- **HEVC profile handling** - Clarified that profile is embedded in VPS/SPS from NVENC encoder
  - Added documentation comments explaining MF_MT_MPEG2_PROFILE usage for HEVC passthrough
- **AAC constants** - Use named constants (`AAC_SAMPLE_RATE`, `AAC_CHANNELS`, `AAC_BITRATE`) instead of magic numbers

---

## [1.2.2] - 2026-01-12

### Added
- **Per-source volume sliders** - Each audio source now has an independent volume control (0-100%)
  - Sliders appear inline next to each audio source dropdown in settings
  - Real-time percentage label updates as slider moves
  - Volumes saved to config and persist across sessions
  - Applied during mixing: samples scaled by volume before summing
- **Application icon** - Custom icon embedded in executable
  - Multi-resolution ICO (16px to 256px) for crisp display at all sizes

### Fixed
- **Audio mixing synchronization** - Multiple audio sources now mix properly without phase issues
  - Wait for all sources to have data before mixing
  - Use minimum available bytes across all sources for each mix cycle
  - Prevents choppy/distorted audio when mixing 2+ sources

---

## [1.2.1] - 2026-01-05

### Fixed
- **Audio capture thread leak** - Per-source capture threads now properly tracked and cleaned up
  - Added `captureThread` handle to `AudioCaptureSource` struct
  - `AudioCapture_Stop()` now waits for and closes all source threads before returning
- **Replay buffer static globals** - Reset all static globals at start of `BufferThreadProc`
  - Prevents stale state from persisting between buffer start/stop cycles
  - Fixed potential memory corruption on replay buffer restart
- **AAC encoder config leak** - Added proper error handling when `GetBlob` fails after malloc
  - Memory is now freed if `GetBlob` returns failure

### Removed
- **Redundant stop flag** - Removed legacy `g_stopBuffering` flag from replay buffer
  - Flag was never read; state machine events now control all thread coordination
- **Dead code in GPU converter** - Removed unused `inputView` member from `GPUConverter` struct
  - Input view is created per-frame in `GPUConverter_Convert()`, not stored

---

## [1.2.0] - 2026-01-05

### Changed
- **State machine architecture for replay buffer** - Replaced flag-based polling with proper Windows event synchronization
  - Added `ReplayStateEnum` with clear lifecycle states (UNINITIALIZED → STARTING → CAPTURING → SAVING → STOPPING)
  - Implemented Windows events (`hReadyEvent`, `hSaveRequestEvent`, `hSaveCompleteEvent`, `hStopEvent`) for cross-thread coordination
  - Uses `WaitForMultipleObjects` in main loop instead of busy polling
  - Added `InterlockedExchange`/`InterlockedIncrement` for thread-safe state transitions
  - Minimum 30 frames required before saves allowed (prevents empty/corrupt saves)

### Removed
- **Dead code cleanup** - Removed ~700 lines of unused legacy code
  - `h264_encoder.c/h` - Media Foundation MFT encoder, replaced by native NVENC API (`nvenc_encoder.c`)
  - `color_convert.c/h` - CPU-based BGRA→NV12 conversion, replaced by GPU conversion (`gpu_converter.c`)
  - `settings.h` - Declared `Settings_Show()` but never implemented or called

### Fixed
- **Capture region validation** - Now checks `Capture_SetRegion` return value and fails early if capture cannot be set up
- **Static counter pollution** - Moved diagnostic counters from static to function scope to prevent state pollution across buffer thread restarts

---

## [1.1.1] - 2026-01-03

### Fixed
- **Video playback speed accuracy** - Videos now play at correct real-time speed
  - Issue: Video content played faster than real-time (e.g., 10 seconds of content in 6 seconds)
  - Root cause: Frame timestamps were based on frame count rather than actual wall-clock time
  - Solution: Each frame now gets a real wall-clock timestamp from capture time
  - Inspired by ReplaySorcery's timestamp approach using `av_gettime_relative()`

- **Buffer duration accuracy** - Replay buffer now contains exactly the configured duration
  - Issue: 15-second buffer was producing 26-second videos
  - Root cause: Eviction used ideal frame durations (16.67ms at 60fps) but actual capture rate was ~34fps
  - Solution: Eviction now uses timestamp difference: `newest_timestamp - oldest_timestamp > max_duration`

- **Frame duration calculation** - Each frame's duration is now the real gap since the previous frame
  - Prevents timing drift in playback
  - Clamped to 25%-400% of ideal duration to handle timing glitches

### Technical Details
- Timestamp chain: Capture → Encoder → Buffer → Muxer all use real wall-clock timestamps
- Timestamps normalized to start at 0 when saving (first frame's timestamp becomes 0)
- Added diagnostic logging showing actual vs target FPS during capture

---

## [1.1.0] - 2026-01-03

### Changed
- **Phase 1-3 Architecture Refactoring** - Modular, maintainable codebase
  - Separated concerns into dedicated modules
  - Improved code organization and single responsibility

---

## [1.0.0] - 2026-01-03

### Added
- **ShadowPlay-style Instant Replay Buffer** - RAM-based H.264 encoding with on-demand MP4 muxing
  - Configurable duration (1 second to 20 minutes)
  - Configurable frame rate (15/30/60 FPS)
  - Aspect ratio options: Native, 16:9, 21:9, 4:3, 1:1
  - Per-monitor capture source selection
  - Hotkey-triggered save (default: F4)
  - RAM usage estimate displayed in settings UI
- Real-time H.264 encoding using Media Foundation Transform (MFT)
  - Software encoder (H264 Encoder MFT) for maximum compatibility
  - BGRA to NV12 color space conversion (BT.601)
  - Low-latency encoding mode for minimal capture delay
- Circular sample buffer for encoded H.264 NAL units
  - Duration-based eviction (keeps exactly N seconds)
  - Keyframe-aligned eviction for clean seeking
  - Thread-safe with critical section locking
- H.264 passthrough muxing to MP4 container
  - No re-encoding on save (instant, <500ms)
  - Precise frame timestamps to prevent timing drift
  - Proper keyframe marking for seeking

### Fixed
- Video duration accuracy: Precise timestamp calculation prevents cumulative rounding errors
  - Old: `timestamp = frame * (10000000/fps)` accumulated 1-second drift over 15 seconds
  - New: `timestamp = (frame * 10000000) / fps` maintains exact timing
- Aspect ratio cropping for ultra-wide monitors (5120x1440 → 2560x1440 for 16:9)

### Technical Details
- Three-component architecture:
  - `h264_encoder.c` - IMFTransform-based H.264 encoding to memory
  - `sample_buffer.c` - Circular buffer + passthrough MP4 muxing
  - `replay_buffer.c` - Capture orchestration and thread management
- Debug logging to `replay_debug.txt` for troubleshooting

---

## [0.9.1] - 2025-12-31

### Added
- Stop recording widget with timer display (MM:SS format counting up)
- Click-to-stop functionality on the timer widget
- Subtle hover effect on stop recording button
- Anti-aliased red recording indicator dot using GDI+
- Vertical divider separating timer from "Stop Recording" text

### Fixed
- Timer widget and border now excluded from screen capture (WDA_EXCLUDEFROMCAPTURE)
- All overlay windows created off-screen to prevent capture artifacts
- Improved window positioning to avoid black rectangle artifacts

### Changed
- Modern dark themed stop recording indicator with rounded corners
- Consistent Segoe UI font across all UI elements

## [0.9] - 2025-12-07

### Added
- Initial release
- Area, Window, Monitor, and All Monitors capture modes
- MP4 (H.264), AVI, and WMV output formats
- Quality presets: Low, Medium, High, Lossless
- DXGI Desktop Duplication for hardware-accelerated capture
- Windows 11 Snipping Tool-style UI
- Settings panel with format, quality, time limit, save location
- Single-instance mutex for macro key/Stream Deck toggle support
- Mouse cursor capture option
- Recording border overlay option
- Configurable time limit (hours/minutes/seconds)
- Auto-save with timestamp filenames
- INI-based configuration persistence
