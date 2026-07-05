/*
 * replay_buffer.c - Orchestrates capture→encode→buffer→save pipeline (replay mode)
 *
 * USES: nvenc_encoder.c, gpu_converter.c, frame_buffer.c, mp4_muxer.c (batch)
 *
 * Continuously captures to RAM-based circular buffer of encoded HEVC frames.
 * On save: muxes buffered frames to MP4 (no re-encoding needed).
 * Pipeline: DXGI capture → GPU color convert → NVENC → FrameBuffer ring
 *
 * ERROR HANDLING PATTERN:
 * - Early return for simple validation/precondition checks
 * - HRESULT checks use FAILED()/SUCCEEDED() macros exclusively
 * - Thread-safe state checks using InterlockedCompareExchange
 * - All errors logged; non-critical errors allow graceful degradation
 * - Returns BOOL to propagate errors; callers must check
 *
 * THREAD HANG BEHAVIOR:
 * If the buffer thread hangs (NVENC/D3D11 bad state, GPU sleep, driver crash),
 * we log the hang and leak resources safely. TerminateThread was attempted but
 * cannot safely kill NVENC threads from outside - the approach doesn't work.
 */

#include "replay_buffer.h"
#include "nvenc_encoder.h"
#include "frame_buffer.h"
#include "capture.h"
#include "config.h"
#include "util.h"
#include "logger.h"
#include "audio_capture.h"
#include "audio_device.h"
#include "aac_encoder.h"
#include "mp4_muxer.h"
#include "gpu_converter.h"
#include "constants.h"
#include "kill_feed_sampler.h"
#include "leak_tracker.h"
#include "mem_utils.h"
#include "debug_console.h"  /* For CaptureStats heartbeat gating */
#include <mmsystem.h>  /* For timeBeginPeriod/timeEndPeriod */
#include <stdio.h>     /* For snprintf */

#pragma comment(lib, "winmm.lib")

/* ============================================================================
 * INTERNAL STATE STRUCTURES
 * ============================================================================
 * These structs consolidate related state that was previously scattered
 * across individual static globals. Passed to thread proc as context.
 */

/*
 * ReplayVideoState - Video encoding pipeline state
 * Owned by: Buffer thread
 * Lifetime: Created in BufferThreadProc, destroyed on thread exit
 */
typedef struct ReplayVideoState {
    NVENCEncoder* encoder;              /* NVENC hardware encoder instance */
    FrameBuffer frameBuffer;            /* Circular buffer of encoded frames */
    BYTE seqHeader[MAX_SEQ_HEADER_SIZE];/* HEVC VPS/SPS/PPS for muxing */
    DWORD seqHeaderSize;                /* Size of sequence header */
} ReplayVideoState;

/*
 * ReplayAudioState - Audio encoding pipeline state
 * Owned by: Buffer thread, callbacks protected by lock
 * Lifetime: Created in BufferThreadProc, destroyed on thread exit
 */
typedef struct ReplayAudioState {
    AudioCaptureContext* capture;       /* WASAPI capture context */
    AACEncoder* encoder;                /* AAC MFT encoder (mixed track) */
    MuxerAudioSample* samples;          /* Circular buffer of AAC samples (mixed) */
    int sampleCount;                    /* Current sample count */
    int sampleCapacity;                 /* Allocated capacity */
    BYTE* configData;                   /* AAC AudioSpecificConfig */
    int configSize;                     /* Size of configData */
    LONGLONG maxDuration;               /* Max buffer duration (100-ns units) */
    CRITICAL_SECTION lock;              /* Protects samples array */
    BOOL lockInitialized;               /* Track CS initialization */
    int audioEvictLogCounter;           /* Log throttle (resets on buffer restart) */
    int reallocFailCount;               /* Realloc failure log cap (resets on buffer restart) */
    
    /* Per-source AAC encoders and sample buffers (for multi-track output) */
    int perSourceCount;                              /* Number of active per-source encoders */
    AACEncoder* perSourceEncoders[MAX_AUDIO_SOURCES]; /* Per-source AAC encoders */
    MuxerAudioSample* perSourceSamples[MAX_AUDIO_SOURCES]; /* Per-source sample arrays */
    int perSourceSampleCount[MAX_AUDIO_SOURCES];
    int perSourceSampleCapacity[MAX_AUDIO_SOURCES];
    BYTE* perSourceConfigData[MAX_AUDIO_SOURCES];
    int perSourceConfigSize[MAX_AUDIO_SOURCES];
    CRITICAL_SECTION perSourceLocks[MAX_AUDIO_SOURCES];
    BOOL perSourceLocksInit[MAX_AUDIO_SOURCES];
    int perSourceEvictLogCounter[MAX_AUDIO_SOURCES];
    int perSourceReallocFail[MAX_AUDIO_SOURCES];
} ReplayAudioState;

/*
 * ReplayInternalState - Combined internal state for buffer thread
 * Single instance, passed to BufferThreadProc
 */
typedef struct ReplayInternalState {
    ReplayVideoState video;
    ReplayAudioState audio;
} ReplayInternalState;

/* ============================================================================
 * MODULE STATE
 * ============================================================================
 * Single instance of internal state. Pointer used by callbacks.
 */
static ReplayInternalState g_internal = {0};

/* ---- External References ---- */
extern CaptureState g_capture;      /* From main.c - DXGI capture */
extern AppConfig g_config;          /* From main.c - Application config */

static DWORD WINAPI BufferThreadProc(LPVOID param);

/* Alias for logging */
#define ReplayLog Logger_Log

/* Per-source callback context (carries source index for the callback) */
typedef struct {
    ReplayAudioState* audio;
    int sourceIndex;
} PerSourceCallbackCtx;

static PerSourceCallbackCtx g_perSourceCbCtx[MAX_AUDIO_SOURCES] = {0};

/* Callback for draining completed encoded frames into sample buffer */
/* Called from NVENC output thread - must be thread-safe */
static void DrainCallback(EncodedFrame* frame, void* userData) {
    FrameBuffer* buffer = (FrameBuffer*)userData;
    if (frame && frame->data && buffer) {
        FrameBuffer_Add(buffer, frame);
    }
}

/* Audio callback - stores encoded AAC samples */
/* Called from audio mixer thread - protected by audio.lock */
static void AudioEncoderCallback(const AACSample* sample, void* userData) {
    ReplayAudioState* audio = (ReplayAudioState*)userData;
    if (!sample || !sample->data || sample->size <= 0 || !audio) return;
    
    EnterCriticalSection(&audio->lock);
    
    /* Time-based eviction: remove samples older than max duration */
    if (audio->sampleCount > 0 && audio->maxDuration > 0) {
        int evicted = 0;
        while (audio->sampleCount > 0) {
            LONGLONG oldest = audio->samples[0].timestamp;
            LONGLONG span = sample->timestamp - oldest;
            
            if (span <= audio->maxDuration) {
                break;  /* Within duration limit */
            }
            
            /* Evict oldest sample */
            if (audio->samples[0].data) {
                LEAK_TRACK_AAC_SAMPLE_FREE();
                SAFE_FREE(audio->samples[0].data);
            }
            memmove(audio->samples, audio->samples + 1, 
                    (audio->sampleCount - 1) * sizeof(MuxerAudioSample));
            audio->sampleCount--;
            evicted++;
        }
        
        /* Log eviction periodically */
        audio->audioEvictLogCounter++;
        if (evicted > 0 && (audio->audioEvictLogCounter % AUDIO_EVICT_LOG_INTERVAL) == 0) {
            double spanSec = 0;
            if (audio->sampleCount > 0) {
                spanSec = (sample->timestamp - audio->samples[0].timestamp) / (double)MF_UNITS_PER_SECOND;
            }
            ReplayLog("Audio eviction: removed %d samples, count=%d, span=%.2fs\n",
                      evicted, audio->sampleCount, spanSec);
        }
    }
    
    /* Grow array if needed (capacity-based) */
    if (audio->sampleCount >= audio->sampleCapacity) {
        int newCapacity = audio->sampleCapacity == 0 ? INITIAL_AUDIO_CAPACITY : audio->sampleCapacity * AUDIO_CAPACITY_GROWTH_FACTOR;
        if (newCapacity > MAX_AUDIO_SAMPLES) newCapacity = MAX_AUDIO_SAMPLES;
        
        if (audio->sampleCount >= newCapacity) {
            /* Still full after time eviction - emergency capacity eviction */
            int toKeep = (int)(newCapacity * EMERGENCY_KEEP_FRACTION);
            int toRemove = audio->sampleCount - toKeep;
            
            for (int i = 0; i < toRemove && i < audio->sampleCount; i++) {
                if (audio->samples[i].data) {
                    LEAK_TRACK_AAC_SAMPLE_FREE();
                    SAFE_FREE(audio->samples[i].data);
                }
            }
            
            memmove(audio->samples, audio->samples + toRemove, 
                    toKeep * sizeof(MuxerAudioSample));
            audio->sampleCount = toKeep;
        } else {
            MuxerAudioSample* newArr = realloc(audio->samples, 
                                                newCapacity * sizeof(MuxerAudioSample));
            if (newArr) {
                /* Zero-initialize new capacity */
                if (audio->sampleCapacity < newCapacity) {
                    memset(newArr + audio->sampleCapacity, 0, 
                           (newCapacity - audio->sampleCapacity) * sizeof(MuxerAudioSample));
                }
                audio->samples = newArr;
                audio->sampleCapacity = newCapacity;
            } else {
                if (++audio->reallocFailCount <= MAX_REALLOC_FAIL_LOGS) {
                    ReplayLog("WARNING: Audio buffer realloc failed (count=%d, capacity=%d)\n", 
                              audio->sampleCount, newCapacity);
                }
            }
        }
    }
    
    if (audio->sampleCount < audio->sampleCapacity) {
        MuxerAudioSample* dst = &audio->samples[audio->sampleCount];
        dst->data = (BYTE*)malloc(sample->size);
        if (dst->data) {
            LEAK_TRACK_AAC_SAMPLE_ALLOC();
            memcpy(dst->data, sample->data, sample->size);
            dst->size = sample->size;
            dst->timestamp = sample->timestamp;
            dst->duration = sample->duration;
            audio->sampleCount++;
        }
    }
    
    LeaveCriticalSection(&audio->lock);
}

/* Per-source AAC encoder callback - same logic as AudioEncoderCallback but for individual tracks */
static void PerSourceEncoderCallback(const AACSample* sample, void* userData) {
    PerSourceCallbackCtx* cbCtx = (PerSourceCallbackCtx*)userData;
    if (!cbCtx || !sample || !sample->data || sample->size <= 0) return;
    
    ReplayAudioState* audio = cbCtx->audio;
    int idx = cbCtx->sourceIndex;
    if (idx < 0 || idx >= MAX_AUDIO_SOURCES || !audio->perSourceLocksInit[idx]) return;
    
    EnterCriticalSection(&audio->perSourceLocks[idx]);
    
    /* Time-based eviction */
    if (audio->perSourceSampleCount[idx] > 0 && audio->maxDuration > 0) {
        int evicted = 0;
        while (audio->perSourceSampleCount[idx] > 0) {
            LONGLONG oldest = audio->perSourceSamples[idx][0].timestamp;
            LONGLONG span = sample->timestamp - oldest;
            if (span <= audio->maxDuration) break;
            
            if (audio->perSourceSamples[idx][0].data) SAFE_FREE(audio->perSourceSamples[idx][0].data);
            memmove(audio->perSourceSamples[idx], audio->perSourceSamples[idx] + 1,
                    (audio->perSourceSampleCount[idx] - 1) * sizeof(MuxerAudioSample));
            audio->perSourceSampleCount[idx]--;
            evicted++;
        }
        
        audio->perSourceEvictLogCounter[idx]++;
        if (evicted > 0 && (audio->perSourceEvictLogCounter[idx] % AUDIO_EVICT_LOG_INTERVAL) == 0) {
            double spanSec = 0;
            if (audio->perSourceSampleCount[idx] > 0) {
                spanSec = (sample->timestamp - audio->perSourceSamples[idx][0].timestamp) / (double)MF_UNITS_PER_SECOND;
            }
            ReplayLog("Audio track %d eviction: removed %d, count=%d, span=%.2fs\n",
                      idx, evicted, audio->perSourceSampleCount[idx], spanSec);
        }
    }
    
    /* Grow array if needed */
    if (audio->perSourceSampleCount[idx] >= audio->perSourceSampleCapacity[idx]) {
        int newCap = audio->perSourceSampleCapacity[idx] == 0 ? INITIAL_AUDIO_CAPACITY
                     : audio->perSourceSampleCapacity[idx] * AUDIO_CAPACITY_GROWTH_FACTOR;
        if (newCap > MAX_AUDIO_SAMPLES) newCap = MAX_AUDIO_SAMPLES;
        
        if (audio->perSourceSampleCount[idx] >= newCap) {
            /* Emergency eviction */
            int toKeep = (int)(newCap * EMERGENCY_KEEP_FRACTION);
            int toRemove = audio->perSourceSampleCount[idx] - toKeep;
            for (int i = 0; i < toRemove; i++) {
                if (audio->perSourceSamples[idx][i].data) SAFE_FREE(audio->perSourceSamples[idx][i].data);
            }
            memmove(audio->perSourceSamples[idx], audio->perSourceSamples[idx] + toRemove,
                    toKeep * sizeof(MuxerAudioSample));
            audio->perSourceSampleCount[idx] = toKeep;
        } else {
            MuxerAudioSample* newArr = realloc(audio->perSourceSamples[idx],
                                                newCap * sizeof(MuxerAudioSample));
            if (newArr) {
                if (audio->perSourceSampleCapacity[idx] < newCap) {
                    memset(newArr + audio->perSourceSampleCapacity[idx], 0,
                           (newCap - audio->perSourceSampleCapacity[idx]) * sizeof(MuxerAudioSample));
                }
                audio->perSourceSamples[idx] = newArr;
                audio->perSourceSampleCapacity[idx] = newCap;
            }
        }
    }
    
    if (audio->perSourceSampleCount[idx] < audio->perSourceSampleCapacity[idx]) {
        MuxerAudioSample* dst = &audio->perSourceSamples[idx][audio->perSourceSampleCount[idx]];
        dst->data = (BYTE*)malloc(sample->size);
        if (dst->data) {
            memcpy(dst->data, sample->data, sample->size);
            dst->size = sample->size;
            dst->timestamp = sample->timestamp;
            dst->duration = sample->duration;
            audio->perSourceSampleCount[idx]++;
        }
    }
    
    LeaveCriticalSection(&audio->perSourceLocks[idx]);
}

/* ============================================================================
 * PUBLIC API
 * ============================================================================ */

/*
 * MULTI-RESOURCE FUNCTION: ReplayBuffer_Init
 * Resources: 4 event handles + 1 critical section
 * Pattern: goto-cleanup with SAFE_CLOSE_HANDLE
 * Init: ZeroMemory ensures NULL initialization
 */
BOOL ReplayBuffer_Init(ReplayBufferState* state) {
    /* Precondition */
    LWSR_ASSERT(state != NULL);
    
    if (!state) return FALSE;
    ZeroMemory(state, sizeof(ReplayBufferState));
    
    /* Re-init robustness: tear down a prior critical section before re-zero,
     * otherwise a second Init without an intervening Shutdown would leak the CS
     * and re-Initialize over a live one. */
    if (g_internal.audio.lockInitialized) {
        ReplayLog("ReplayBuffer_Init: prior audio CS still initialized, tearing it down\n");
        DeleteCriticalSection(&g_internal.audio.lock);
        g_internal.audio.lockInitialized = FALSE;
    }
    
    /* Initialize internal state structure */
    ZeroMemory(&g_internal, sizeof(g_internal));
    
    /* Create synchronization events */
    state->hReadyEvent = CreateEvent(NULL, TRUE, FALSE, NULL);  /* Manual reset */
    if (!state->hReadyEvent) goto cleanup;
    
    state->hSaveRequestEvent = CreateEvent(NULL, FALSE, FALSE, NULL);  /* Auto reset */
    if (!state->hSaveRequestEvent) goto cleanup;
    
    state->hSaveCompleteEvent = CreateEvent(NULL, FALSE, FALSE, NULL);  /* Auto reset */
    if (!state->hSaveCompleteEvent) goto cleanup;
    
    state->hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);  /* Manual reset */
    if (!state->hStopEvent) goto cleanup;
    
    /* Initialize audio critical section */
    state->state = REPLAY_STATE_UNINITIALIZED;
    InitializeCriticalSection(&g_internal.audio.lock);
    g_internal.audio.lockInitialized = TRUE;
    return TRUE;
    
cleanup:
    ReplayLog("Failed to create synchronization events\n");
    SAFE_CLOSE_HANDLE(state->hReadyEvent);
    SAFE_CLOSE_HANDLE(state->hSaveRequestEvent);
    SAFE_CLOSE_HANDLE(state->hSaveCompleteEvent);
    SAFE_CLOSE_HANDLE(state->hStopEvent);
    return FALSE;
}

void ReplayBuffer_Shutdown(ReplayBufferState* state) {
    if (!state) return;
    if (!ReplayBuffer_Stop(state)) {
        ReplayLog("ReplayBuffer_Shutdown: buffer thread did not stop; skipping local teardown to avoid racing hung thread\n");
        return;
    }
    
    /* Close event handles - use SAFE_CLOSE_HANDLE for NULL-check and NULL-set */
    SAFE_CLOSE_HANDLE(state->hReadyEvent);
    SAFE_CLOSE_HANDLE(state->hSaveRequestEvent);
    SAFE_CLOSE_HANDLE(state->hSaveCompleteEvent);
    SAFE_CLOSE_HANDLE(state->hStopEvent);
    
    /* Clean up audio samples - must be done BEFORE deleting critical section */
    ReplayAudioState* audio = &g_internal.audio;
    if (audio->lockInitialized) {
        EnterCriticalSection(&audio->lock);
        if (audio->samples) {
            for (int i = 0; i < audio->sampleCount; i++) {
                if (audio->samples[i].data) SAFE_FREE(audio->samples[i].data);
            }
            SAFE_FREE(audio->samples);
        }
        audio->sampleCount = 0;
        audio->sampleCapacity = 0;
        audio->maxDuration = 0;
        LeaveCriticalSection(&audio->lock);
        
        DeleteCriticalSection(&audio->lock);
        audio->lockInitialized = FALSE;
    }
    
    /* Logger cleanup is handled by Logger_Shutdown in main.c */
}

BOOL ReplayBuffer_Start(ReplayBufferState* state, const AppConfig* config) {
    /* Preconditions */
    LWSR_ASSERT(state != NULL);
    LWSR_ASSERT(config != NULL);
    
    if (!state || !config) return FALSE;
    if (state->isBuffering) {
        LONG currentState = InterlockedCompareExchange(&state->state, 0, 0);
        if (currentState == REPLAY_STATE_STOPPING || currentState == REPLAY_STATE_ERROR) {
            ReplayLog("ReplayBuffer_Start: refusing start while buffer thread state=%ld is still active\n", currentState);
            return FALSE;
        }
        return TRUE;
    }
    
    state->enabled = config->replayEnabled;
    state->durationSeconds = config->replayDuration;
    state->captureSource = config->replayCaptureSource;
    state->monitorIndex = config->replayMonitorIndex;
    
    /* Copy audio settings */
    state->audioEnabled = config->audioEnabled;
    strncpy(state->audioSource1, config->audioSource1, sizeof(state->audioSource1) - 1);
    state->audioSource1[sizeof(state->audioSource1) - 1] = '\0';
    strncpy(state->audioSource2, config->audioSource2, sizeof(state->audioSource2) - 1);
    state->audioSource2[sizeof(state->audioSource2) - 1] = '\0';
    strncpy(state->audioSource3, config->audioSource3, sizeof(state->audioSource3) - 1);
    state->audioSource3[sizeof(state->audioSource3) - 1] = '\0';
    state->audioVolume1 = config->audioVolume1;
    state->audioVolume2 = config->audioVolume2;
    state->audioVolume3 = config->audioVolume3;
    
    if (!state->enabled) return FALSE;
    
    /* Validate duration */
    if (state->durationSeconds <= 0) {
        ReplayLog("ReplayBuffer_Start: Invalid duration %d seconds\n", state->durationSeconds);
        return FALSE;
    }
    
    /* Reset state machine */
    InterlockedExchange(&state->state, REPLAY_STATE_STARTING);
    InterlockedExchange(&state->framesCaptured, 0);
    InterlockedExchange(&state->audioError, AAC_OK);  // Reset audio error
    InterlockedExchange(&state->saveSuccess, FALSE);
    InterlockedExchange(&state->savePending, 0);
    state->savePath[0] = '\0';
    Markers_Init(&state->markers);
    
    /* Reset events */
    ResetEvent(state->hReadyEvent);
    ResetEvent(state->hSaveCompleteEvent);
    ResetEvent(state->hStopEvent);
    
    /* Legacy flags */
    InterlockedExchange(&state->bufferReady, FALSE);
    
    /* Reset audio buffer using new struct */
    ReplayAudioState* audio = &g_internal.audio;
    EnterCriticalSection(&audio->lock);
    for (int i = 0; i < audio->sampleCount; i++) {
        if (audio->samples[i].data) {
            SAFE_FREE(audio->samples[i].data);
        }
    }
    audio->sampleCount = 0;
    audio->maxDuration = 0;
    LeaveCriticalSection(&audio->lock);
    
    state->bufferThread = CreateThread(NULL, 0, BufferThreadProc, state, 0, NULL);
    state->isBuffering = (state->bufferThread != NULL);
    
    if (!state->isBuffering) {
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        return FALSE;
    }

    /* Fire-and-forget: buffer thread initializes NVENC/WASAPI/etc. in the
     * background and sets state->bufferReady when it has captured enough
     * frames to honor a save. All callers (F5 hotkey, auto-clip, settings)
     * gate on bufferReady independently, so returning before readiness is
     * safe. Previously we WaitForSingleObject(hReadyEvent, 5000) here so
     * the function "felt" synchronous, but that blocked whichever thread
     * called Start — currently the UI thread via WM_DEFERRED_INIT, which
     * caused the ~5s "not responding" spinner on the control panel. The
     * wait result was logged and discarded anyway; nothing depended on it. */

    return state->isBuffering;
}

BOOL ReplayBuffer_Stop(ReplayBufferState* state) {
    if (!state) return FALSE;
    if (!state->isBuffering) return TRUE;
    
    /* Log final leak tracker status before shutdown */
    LeakTracker_LogStatusForced();
    
    /* Signal stop via event (proper cross-thread communication) */
    InterlockedExchange(&state->bufferReady, FALSE);
    (void)InterlockedExchange(&state->state, REPLAY_STATE_STOPPING);
    SetEvent(state->hStopEvent);
    
    if (state->bufferThread) {
        /* 10s budget covers worst-case inner waits: kill-feed shutdown (1s),
         * audio-capture stop (3s/source + 3s mix = up to 12s theoretical but
         * < 3s in practice), and NVENC destroy (no inner timeout). */
        DWORD waitResult = WaitForSingleObject(state->bufferThread, 10000);
        
        if (waitResult == WAIT_TIMEOUT) {
            /* Thread is hung - leak resources safely (TerminateThread doesn't work
             * for NVENC threads). Keep isBuffering TRUE and keep the thread handle
             * open so callers cannot start a second buffer thread on top of it. */
            ReplayLog("WARNING: Buffer thread hung (10s timeout), refusing to mark stopped\n");

            /* Drop our handle on the encoder; the hung thread still owns it.
             * NVENC session cannot be safely destroyed from this thread. */
            ReplayVideoState* video = &g_internal.video;
            if (video->encoder) {
                video->encoder = NULL;
            }
            return FALSE;
        } else if (waitResult == WAIT_FAILED) {
            ReplayLog("WARNING: WaitForSingleObject(bufferThread) failed (GetLastError=%lu); refusing to mark stopped\n", GetLastError());
            return FALSE;
        }
        
        SAFE_CLOSE_HANDLE(state->bufferThread);
    }
    state->isBuffering = FALSE;
    InterlockedExchange(&state->bufferReady, FALSE);
    InterlockedExchange(&state->state, REPLAY_STATE_UNINITIALIZED);
    return TRUE;
}

BOOL ReplayBuffer_IsActive(const ReplayBufferState* state) {
    if (!state) return FALSE;
    LONG s = InterlockedCompareExchange((volatile LONG*)&state->state, 0, 0);
    return (s == REPLAY_STATE_STARTING ||
            s == REPLAY_STATE_CAPTURING ||
            s == REPLAY_STATE_STOPPING);
}

BOOL ReplayBuffer_SaveAsync(ReplayBufferState* state, const char* outputPath,
                            HWND notifyWindow, UINT notifyMessage) {
    // Preconditions
    LWSR_ASSERT(state != NULL);
    LWSR_ASSERT(outputPath != NULL);
    
    if (!state || !outputPath || !state->isBuffering) {
        ReplayLog("SaveAsync rejected: state=%p, path=%s, buffering=%d\n", 
                  state, outputPath ? outputPath : "NULL", state ? state->isBuffering : 0);
        return FALSE;
    }
    
    // Check state machine - must be in CAPTURING state
    LONG currentState = InterlockedCompareExchange(&state->state, REPLAY_STATE_CAPTURING, REPLAY_STATE_CAPTURING);
    if (currentState != REPLAY_STATE_CAPTURING) {
        ReplayLog("SaveAsync rejected: state=%d (expected CAPTURING=%d)\n", 
                  currentState, REPLAY_STATE_CAPTURING);
        return FALSE;
    }
    
    // Check minimum frames requirement
    LONG frames = InterlockedCompareExchange(&state->framesCaptured, 0, 0);
    if (frames < MIN_FRAMES_FOR_SAVE) {
        ReplayLog("SaveAsync rejected: only %d frames captured (need %d)\n", frames, MIN_FRAMES_FOR_SAVE);
        return FALSE;
    }

    /* Reject if DXGI hasn't delivered a fresh frame recently. Without this,
     * an FSE game (Marathon, ARK, any DX11/12 exclusive-fullscreen title)
     * causes Desktop Duplication to return WAIT_TIMEOUT continuously, and
     * Capture_GetFrameTexture re-emits the cached pre-FSE texture at full
     * fps until the ring buffer is entirely stale content. F5/auto-clip
     * then dumps 30s of frozen pre-FSE pixels. Refusing here surfaces the
     * problem (audible beep on F5, debug log line) instead of silently
     * producing wrong clips. See CAPTURE_STALENESS_THRESHOLD_MS. */
    ULONGLONG msSinceFresh = Capture_GetMsSinceLastFreshFrame(&g_capture);
    if (msSinceFresh > CAPTURE_STALENESS_THRESHOLD_MS) {
        ReplayLog("SaveAsync rejected: no fresh capture frame for %llu ms "
                  "(>%d ms threshold). Likely causes: foreground game is in fullscreen-exclusive "
                  "mode (switch to borderless windowed), display is sleeping, or session is locked. "
                  "Buffer contents would be stale.\n",
                  msSinceFresh, CAPTURE_STALENESS_THRESHOLD_MS);
        return FALSE;
    }
    
    /* CAS guard: reject if a save is already pending/in-flight. This closes
     * the producer/consumer race on savePath / notifyWindow / notifyMessage.
     * The buffer thread clears savePending after PostMessage completes. */
    if (InterlockedCompareExchange(&state->savePending, 1, 0) != 0) {
        ReplayLog("SaveAsync rejected: prior save still pending\n");
        return FALSE;
    }
    
    // Set up save parameters and notification target
    strncpy(state->savePath, outputPath, MAX_PATH - 1);
    state->savePath[MAX_PATH - 1] = '\0';
    InterlockedExchange(&state->saveSuccess, FALSE);
    state->notifyWindow = notifyWindow;
    state->notifyMessage = notifyMessage;
    
    // Signal save request - buffer thread will handle it and post notification when done
    SetEvent(state->hSaveRequestEvent);
    
    ReplayLog("SaveAsync: Save requested, will notify hwnd=%p msg=%u\n", 
              (void*)notifyWindow, notifyMessage);
    return TRUE;
}

int ReplayBuffer_EstimateRAMUsage(int durationSec, int w, int h, int fps, QualityPreset quality) {
    /* Preconditions */
    LWSR_ASSERT(durationSec > 0);
    LWSR_ASSERT(w > 0);
    LWSR_ASSERT(h > 0);
    LWSR_ASSERT(fps > 0);
    
    /* Get base bitrate from quality preset (same as encoder) */
    float baseMbps;
    switch (quality) {
        case QUALITY_LOW:      baseMbps = BITRATE_LOW_MBPS;      break;
        case QUALITY_MEDIUM:   baseMbps = BITRATE_MEDIUM_MBPS;   break;
        case QUALITY_HIGH:     baseMbps = BITRATE_HIGH_MBPS;     break;
        case QUALITY_LOSSLESS: baseMbps = BITRATE_LOSSLESS_MBPS; break;
        default:               baseMbps = BITRATE_MEDIUM_MBPS;   break;
    }
    
    float megapixels = (float)((size_t)w * (size_t)h) / 1000000.0f;
    float resScale = megapixels / 3.7f;
    if (resScale < 0.5f) resScale = 0.5f;
    if (resScale > 2.5f) resScale = 2.5f;
    float fpsScale = (float)fps / 60.0f;
    if (fpsScale < 0.5f) fpsScale = 0.5f;
    if (fpsScale > 4.0f) fpsScale = 4.0f;  // Support up to 240fps
    
    float mbps = baseMbps * resScale * fpsScale;
    float totalMB = (mbps * durationSec) / 8.0f;
    
    return (int)totalMB;
}

/* ============================================================================
 * BUFFER THREAD HELPER FUNCTIONS
 * ============================================================================ */

/**
 * Initialize capture region based on replay buffer configuration.
 * Sets up monitor bounds as configured.
 * 
 * @param state    Replay buffer state with capture source config
 * @param capture  Capture state to configure
 * @param outRect  Output rectangle for capture bounds
 * @return TRUE if capture region was configured successfully
 */
static BOOL InitCaptureRegion(ReplayBufferState* state, CaptureState* capture, RECT* outRect) {
    SetRectEmpty(outRect);
    
    // Configure monitor capture
    if (!Capture_GetMonitorBoundsByIndex(state->monitorIndex, outRect)) {
        POINT pt = {0, 0};
        Capture_GetMonitorFromPoint(pt, outRect, NULL);
    }
    Capture_SetMonitor(capture, state->monitorIndex);
    
    return !IsRectEmpty(outRect);
}

/**
 * Apply aspect ratio adjustment to capture rectangle.
 * Crops the capture region to match the configured aspect ratio.
 * 
 * @param rect   Rectangle to adjust (in/out)
 * @param width  Width to update (in/out)
 * @param height Height to update (in/out)
 */
static void ApplyAspectRatioAdjustment(RECT* rect, int* width, int* height) {
    if (g_config.replayAspectRatio <= 0) return;
    
    int ratioW = 0, ratioH = 0;
    Util_GetAspectRatioDimensions(g_config.replayAspectRatio, &ratioW, &ratioH);
    
    if (ratioW > 0 && ratioH > 0) {
        int oldW = *width, oldH = *height;
        
        /* Use utility to calculate aspect-corrected rect */
        *rect = Util_CalculateAspectRect(*rect, ratioW, ratioH);
        *width = rect->right - rect->left;
        *height = rect->bottom - rect->top;
        
        ReplayLog("Aspect ratio %d:%d applied: %dx%d -> %dx%d\n",
                  ratioW, ratioH, oldW, oldH, *width, *height);
    }
}

/**
 * Initialize video encoding pipeline (GPU converter + NVENC).
 * Creates the color converter and hardware encoder.
 * 
 * @param capture      Capture state with D3D11 device
 * @param video        Video state to initialize
 * @param gpuConverter GPU converter to initialize
 * @param width        Frame width
 * @param height       Frame height
 * @param fps          Target frame rate
 * @return TRUE if pipeline initialized successfully
 */
static BOOL InitVideoPipeline(CaptureState* capture, ReplayVideoState* video, 
                               GPUConverter* gpuConverter, int width, int height, int fps) {
    /* Initialize GPU color converter (BGRA → NV12 on GPU) */
    if (!GPUConverter_Init(gpuConverter, capture->device, width, height)) {
        ReplayLog("GPUConverter_Init failed - GPU color conversion required!\n");
        return FALSE;
    }
    ReplayLog("GPU color converter initialized (D3D11 Video Processor)\n");
    
    /* Initialize NVENC HEVC encoder with D3D11 device (native API) */
    ReplayLog("Creating NVENCEncoder (%dx%d @ %d fps, quality=%d)...\n", 
              width, height, fps, g_config.quality);
    video->encoder = NVENCEncoder_Create(capture->device, width, height, fps, g_config.quality);
    if (!video->encoder) {
        ReplayLog("NVENCEncoder_Create failed - NVIDIA GPU with NVENC required!\n");
        GPUConverter_Shutdown(gpuConverter);
        return FALSE;
    }
    ReplayLog("NVENC HEVC hardware encoder initialized (native API)\n");
    
    /* Extract HEVC sequence header (VPS/SPS/PPS) for MP4 muxing */
    if (NVENCEncoder_GetSequenceHeader(video->encoder, video->seqHeader, 
                                        sizeof(video->seqHeader), &video->seqHeaderSize)) {
        ReplayLog("HEVC sequence header extracted (%u bytes)\n", video->seqHeaderSize);
    } else {
        ReplayLog("WARNING: Failed to get HEVC sequence header - muxing may fail!\n");
        video->seqHeaderSize = 0;
    }
    
    /* Initialize frame buffer */
    if (!FrameBuffer_Init(&video->frameBuffer, g_config.replayDuration, fps, 
                          width, height, g_config.quality)) {
        ReplayLog("FrameBuffer_Init failed\n");
        NVENCEncoder_Destroy(video->encoder);
        video->encoder = NULL;
        GPUConverter_Shutdown(gpuConverter);
        return FALSE;
    }
    
    /* Set encoder callback for async mode */
    NVENCEncoder_SetCallback(video->encoder, DrainCallback, &video->frameBuffer);
    
    /* Pass sequence header to frame buffer */
    if (video->seqHeaderSize > 0) {
        FrameBuffer_SetSequenceHeader(&video->frameBuffer, video->seqHeader, video->seqHeaderSize);
    }
    
    ReplayLog("Frame buffer initialized (max %ds)\n", g_config.replayDuration);
    return TRUE;
}

/**
 * Initialize audio capture pipeline (WASAPI + AAC encoder).
 * Creates audio capture and encoder if audio sources are configured.
 * 
 * @param state Replay buffer state with audio configuration
 * @param audio Audio state to initialize
 * @param t0    Shared QPC anchor — audio and video PTS must use the same wall-clock
 *              origin or every save will be misaligned at the front edge.
 * @param outAudioError [out] Receives AAC encoder error code if encoder fails (may be NULL)
 * @return TRUE if audio is active and ready
 */
static BOOL InitAudioPipeline(ReplayBufferState* state, ReplayAudioState* audio,
                              LARGE_INTEGER t0, AACEncoderError* outAudioError) {
    if (outAudioError) *outAudioError = AAC_OK;
    
    if (!state->audioEnabled) return FALSE;
    if (!state->audioSource1[0] && !state->audioSource2[0] && !state->audioSource3[0]) return FALSE;
    
    /* Ensure audio device enumerator is initialized on this thread */
    if (!AudioDevice_Init()) {
        ReplayLog("InitAudioPipeline: AudioDevice_Init failed\n");
        return FALSE;
    }
    
    ReplayLog("Audio capture enabled, sources: [%s] [%s] [%s]\n",
              state->audioSource1[0] ? state->audioSource1 : "none",
              state->audioSource2[0] ? state->audioSource2 : "none",
              state->audioSource3[0] ? state->audioSource3 : "none");
    
    audio->capture = AudioCapture_Create(
        state->audioSource1, state->audioVolume1,
        state->audioSource2, state->audioVolume2,
        state->audioSource3, state->audioVolume3
    );
    
    if (!audio->capture) {
        ReplayLog("AudioCapture_Create failed\n");
        return FALSE;
    }
    
    AACEncoderError aacErr = AAC_OK;
    audio->encoder = AACEncoder_CreateEx(&aacErr);
    if (!audio->encoder) {
        ReplayLog("AACEncoder_Create failed (error=%d)\n", (int)aacErr);
        if (outAudioError) *outAudioError = aacErr;
        AudioCapture_Destroy(audio->capture);
        audio->capture = NULL;
        return FALSE;
    }
    
    AACEncoder_SetCallback(audio->encoder, AudioEncoderCallback, audio);
    
    /* Set audio max duration to match video buffer (in 100-ns units) */
    audio->maxDuration = (LONGLONG)g_config.replayDuration * 10000000LL;
    ReplayLog("Audio eviction enabled: max duration = %ds\n", g_config.replayDuration);
    
    /* Get AAC config for muxer */
    AACEncoder_GetConfig(audio->encoder, &audio->configData, &audio->configSize);
    
    if (!AudioCapture_StartAt(audio->capture, t0)) {
        ReplayLog("AudioCapture_StartAt failed\n");
        AACEncoder_Destroy(audio->encoder);
        AudioCapture_Destroy(audio->capture);
        audio->encoder = NULL;
        audio->capture = NULL;
        return FALSE;
    }
    
    /* Create per-source AAC encoders for multi-track output */
    audio->perSourceCount = AudioCapture_GetSourceCount(audio->capture);
    ReplayLog("Creating %d per-source AAC encoders for multi-track...\n", audio->perSourceCount);
    for (int i = 0; i < audio->perSourceCount; i++) {
        InitializeCriticalSection(&audio->perSourceLocks[i]);
        audio->perSourceLocksInit[i] = TRUE;
        
        AACEncoderError psErr = AAC_OK;
        audio->perSourceEncoders[i] = AACEncoder_CreateEx(&psErr);
        if (audio->perSourceEncoders[i]) {
            g_perSourceCbCtx[i].audio = audio;
            g_perSourceCbCtx[i].sourceIndex = i;
            AACEncoder_SetCallback(audio->perSourceEncoders[i], PerSourceEncoderCallback, &g_perSourceCbCtx[i]);
            AACEncoder_GetConfig(audio->perSourceEncoders[i], &audio->perSourceConfigData[i], &audio->perSourceConfigSize[i]);
            ReplayLog("  Per-source encoder %d created\n", i);
        } else {
            ReplayLog("  Per-source encoder %d failed (error=%d) - track will be missing\n", i, (int)psErr);
        }
    }
    
    ReplayLog("Audio capture started successfully\n");
    return TRUE;
}

/**
 * Shutdown audio pipeline and release resources.
 * 
 * @param audio Audio state to shut down
 */
static void ShutdownAudioPipeline(ReplayAudioState* audio) {
    if (audio->capture) {
        AudioCapture_Stop(audio->capture);
        AudioCapture_Destroy(audio->capture);
        audio->capture = NULL;
    }
    if (audio->encoder) {
        AACEncoder_Destroy(audio->encoder);
        audio->encoder = NULL;
    }
    
    /* Destroy per-source encoders and free their sample buffers */
    for (int i = 0; i < audio->perSourceCount; i++) {
        if (audio->perSourceEncoders[i]) {
            AACEncoder_Destroy(audio->perSourceEncoders[i]);
            audio->perSourceEncoders[i] = NULL;
        }
        if (audio->perSourceLocksInit[i]) {
            EnterCriticalSection(&audio->perSourceLocks[i]);
            for (int j = 0; j < audio->perSourceSampleCount[i]; j++) {
                if (audio->perSourceSamples[i][j].data) SAFE_FREE(audio->perSourceSamples[i][j].data);
            }
            SAFE_FREE(audio->perSourceSamples[i]);
            audio->perSourceSampleCount[i] = 0;
            audio->perSourceSampleCapacity[i] = 0;
            LeaveCriticalSection(&audio->perSourceLocks[i]);
            DeleteCriticalSection(&audio->perSourceLocks[i]);
            audio->perSourceLocksInit[i] = FALSE;
        }
    }
    audio->perSourceCount = 0;
    
    ReplayLog("Audio capture stopped\n");
}

/**
 * Shutdown video pipeline and release resources.
 * 
 * @param video        Video state to shut down
 * @param gpuConverter GPU converter to shut down
 */
static void ShutdownVideoPipeline(ReplayVideoState* video, GPUConverter* gpuConverter) {
    GPUConverter_Shutdown(gpuConverter);

    if (video->encoder) {
        /* Sync NVENC path with frameIntervalP=1 produces output on every
         * SubmitFrame call; nothing is queued to drain here. Destroy sends
         * the EOS marker internally. */
        NVENCEncoder_Destroy(video->encoder);
        video->encoder = NULL;
    }
    FrameBuffer_Shutdown(&video->frameBuffer);
}

/**
 * Deep copy audio samples for muxing.
 * Creates independent copies of audio data that can be freed after muxing.
 * 
 * @param audio      Audio state to copy from (locked externally)
 * @param outCopy    Output array pointer
 * @param outCount   Output sample count
 * @return TRUE if copy succeeded (may be 0 samples if none available)
 */
static BOOL CopyAudioSamplesForMuxing(ReplayAudioState* audio, MuxerAudioSample** outCopy, int* outCount) {
    *outCopy = NULL;
    *outCount = 0;
    
    if (audio->sampleCount <= 0 || !audio->samples || 
        !audio->configData || audio->configSize <= 0) {
        return TRUE;  /* No audio - not an error */
    }
    
    int audioCount = audio->sampleCount;
    
    /* Overflow check */
    size_t allocSize = (size_t)audioCount * sizeof(MuxerAudioSample);
    if (allocSize / sizeof(MuxerAudioSample) != (size_t)audioCount) {
        ReplayLog("WARNING: Audio allocation overflow, skipping audio\n");
        return TRUE;
    }
    
    MuxerAudioSample* audioCopy = (MuxerAudioSample*)malloc(allocSize);
    if (!audioCopy) return TRUE;
    
    /* Zero-initialize to ensure safe cleanup on partial allocation failure */
    memset(audioCopy, 0, allocSize);

    /* PTS preserved as absolute (100ns since shared t0). AlignAudioToVideoWindow
     * later rebases against the video origin so audio and video share a front edge. */
    int copiedCount = 0;

    for (int i = 0; i < audioCount; i++) {
        /* Defensive: skip zero-size or null entries (callback should already reject them) */
        if (audio->samples[i].size <= 0 || !audio->samples[i].data) {
            continue;
        }
        audioCopy[i].data = (BYTE*)malloc(audio->samples[i].size);
        if (audioCopy[i].data) {
            memcpy(audioCopy[i].data, audio->samples[i].data, audio->samples[i].size);
            audioCopy[i].size = audio->samples[i].size;
            audioCopy[i].timestamp = audio->samples[i].timestamp;
            audioCopy[i].duration = audio->samples[i].duration;
            copiedCount++;
        } else {
            /* malloc failed - free all previous copies and abort */
            ReplayLog("WARNING: Audio copy malloc failed at sample %d/%d\n", i, audioCount);
            for (int j = 0; j < i; j++) {
                if (audioCopy[j].data) free(audioCopy[j].data);
            }
            free(audioCopy);
            return TRUE;  /* Continue without audio */
        }
    }
    
    *outCopy = audioCopy;
    *outCount = copiedCount;
    return TRUE;
}

/**
 * Free audio sample copies created by CopyAudioSamplesForMuxing.
 * 
 * @param samples   Array to free
 * @param count     Number of samples
 */
static void FreeAudioSampleCopies(MuxerAudioSample* samples, int count) {
    if (!samples) return;
    for (int i = 0; i < count; i++) {
        if (samples[i].data) free(samples[i].data);
    }
    free(samples);
}

/**
 * Align an audio track to the shared video window.
 *
 * Audio samples arrive carrying absolute PTS (100ns since the shared QPC t0
 * established at capture start). Video has been rebased to start at 0 inside
 * FrameBuffer_GetFramesForMuxing after skipping leading non-keyframes; the
 * caller passes videoOriginTs (the absolute PTS of the first kept video
 * frame) so we can re-express audio in the same 0-based timebase and discard
 * any samples that fall outside the video window.
 *
 * Modifies the array in place.
 *
 * @param audio          Audio sample array (timestamps absolute, in 100ns).
 * @param audioCount     [in/out] Sample count, updated to reflect drops.
 * @param videoOriginTs  Absolute PTS of the first kept video frame.
 * @param videoDuration  Video duration in 100ns (relative, post-rebase).
 * @param label          Track label for log line.
 */
static void AlignAudioToVideoWindow(MuxerAudioSample* audio, int* audioCount,
                                    LONGLONG videoOriginTs, LONGLONG videoDuration,
                                    const char* label) {
    if (!audio || !audioCount || *audioCount <= 0 || videoDuration <= 0) return;

    int n = *audioCount;
    int writeIdx = 0;
    int droppedLeading = 0;
    int droppedTrailing = 0;

    for (int i = 0; i < n; i++) {
        LONGLONG relTs = audio[i].timestamp - videoOriginTs;
        LONGLONG relEnd = relTs + audio[i].duration;

        if (relEnd <= 0) {
            /* Fully before video starts \u2014 free and drop. */
            if (audio[i].data) free(audio[i].data);
            audio[i].data = NULL;
            droppedLeading++;
            continue;
        }
        if (relTs >= videoDuration) {
            /* Fully after video ends. */
            if (audio[i].data) free(audio[i].data);
            audio[i].data = NULL;
            droppedTrailing++;
            continue;
        }

        /* Clamp first kept sample to t=0 if it straddles the front edge so the
         * track starts at exactly the same instant as video. Subsequent samples
         * keep their natural spacing. */
        audio[writeIdx] = audio[i];
        audio[writeIdx].timestamp = relTs < 0 ? 0 : relTs;
        writeIdx++;
    }

    if (droppedLeading > 0 || droppedTrailing > 0) {
        ReplayLog("  %s aligned: dropped %d leading + %d trailing, %d remain (videoOrigin=%lldms, videoDur=%lldms)\n",
                  label, droppedLeading, droppedTrailing, writeIdx,
                  videoOriginTs / 10000, videoDuration / 10000);
    }

    *audioCount = writeIdx;
}

/**
 * Copy per-source audio samples for muxing (same pattern as CopyAudioSamplesForMuxing).
 */
static BOOL CopyPerSourceSamplesForMuxing(ReplayAudioState* audio, int srcIdx,
                                           MuxerAudioSample** outCopy, int* outCount) {
    *outCopy = NULL;
    *outCount = 0;
    
    if (srcIdx < 0 || srcIdx >= audio->perSourceCount) return TRUE;
    if (!audio->perSourceLocksInit[srcIdx]) return TRUE;
    
    EnterCriticalSection(&audio->perSourceLocks[srcIdx]);
    
    int count = audio->perSourceSampleCount[srcIdx];
    if (count <= 0 || !audio->perSourceSamples[srcIdx]) {
        LeaveCriticalSection(&audio->perSourceLocks[srcIdx]);
        return TRUE;
    }
    
    MuxerAudioSample* copy = (MuxerAudioSample*)malloc((size_t)count * sizeof(MuxerAudioSample));
    if (!copy) {
        LeaveCriticalSection(&audio->perSourceLocks[srcIdx]);
        return TRUE;
    }
    memset(copy, 0, (size_t)count * sizeof(MuxerAudioSample));

    /* PTS preserved as absolute (100ns since shared t0); AlignAudioToVideoWindow rebases later. */
    int copied = 0;

    for (int i = 0; i < count; i++) {
        MuxerAudioSample* src = &audio->perSourceSamples[srcIdx][i];
        if (src->size <= 0 || !src->data) {
            continue;
        }
        copy[i].data = (BYTE*)malloc(src->size);
        if (copy[i].data) {
            memcpy(copy[i].data, src->data, src->size);
            copy[i].size = src->size;
            copy[i].timestamp = src->timestamp;
            copy[i].duration = src->duration;
            copied++;
        } else {
            for (int j = 0; j < i; j++) { if (copy[j].data) free(copy[j].data); }
            free(copy);
            LeaveCriticalSection(&audio->perSourceLocks[srcIdx]);
            return TRUE;
        }
    }
    
    LeaveCriticalSection(&audio->perSourceLocks[srcIdx]);
    
    *outCopy = copy;
    *outCount = copied;
    return TRUE;
}

/**
 * Handle save request - muxes buffered video and audio to file.
 * Called when save event is signaled during capture loop.
 * 
 * @param state      Replay buffer state with output path
 * @param video      Video state with sample buffer
 * @param audio      Audio state with samples
 * @return TRUE if save succeeded
 */
static BOOL HandleSaveRequest(ReplayBufferState* state, ReplayVideoState* video, 
                               ReplayAudioState* audio) {
    BOOL ok = FALSE;
    MuxerAudioSample* audioCopy = NULL;
    int audioCount = 0;
    
    /* Copy mixed audio samples while holding lock */
    EnterCriticalSection(&audio->lock);
    CopyAudioSamplesForMuxing(audio, &audioCopy, &audioCount);
    LeaveCriticalSection(&audio->lock);
    
    /* Copy per-source audio samples */
    MuxerAudioSample* perSourceCopies[MAX_AUDIO_SOURCES] = {0};
    int perSourceCounts[MAX_AUDIO_SOURCES] = {0};
    for (int i = 0; i < audio->perSourceCount; i++) {
        CopyPerSourceSamplesForMuxing(audio, i, &perSourceCopies[i], &perSourceCounts[i]);
    }
    
    /* Get video samples \u2014 videoOriginTs is the absolute (shared-t0) PTS of the
     * first kept video frame. Audio is aligned against this so all tracks
     * start at exactly the same wall-clock instant. */
    MuxerSample* videoSamples = NULL;
    int videoCount = 0;
    LONGLONG videoOriginTs = 0;

    if (!FrameBuffer_GetFramesForMuxing(&video->frameBuffer, &videoSamples, &videoCount, &videoOriginTs)) {
        ReplayLog("  FrameBuffer_GetFramesForMuxing failed\n");
        FreeAudioSampleCopies(audioCopy, audioCount);
        for (int i = 0; i < audio->perSourceCount; i++) FreeAudioSampleCopies(perSourceCopies[i], perSourceCounts[i]);
        return FALSE;
    }
    
    /* Build video config */
    MuxerConfig videoConfig;
    videoConfig.width = video->frameBuffer.width;
    videoConfig.height = video->frameBuffer.height;
    videoConfig.fps = video->frameBuffer.fps;
    videoConfig.quality = video->frameBuffer.quality;
    /* seqHeader/seqHeaderSize are write-once (set during StartCapture before any save
     * can fire); lock-free read here is safe. See FrameBuffer_SetSequenceHeader. */
    videoConfig.seqHeader = video->frameBuffer.seqHeaderSize > 0 ? video->frameBuffer.seqHeader : NULL;
    videoConfig.seqHeaderSize = video->frameBuffer.seqHeaderSize;
    
    /* Align each audio track to the shared video window. */
    LONGLONG videoDuration = 0;
    if (videoSamples && videoCount > 0) {
        videoDuration = videoSamples[videoCount - 1].timestamp + videoSamples[videoCount - 1].duration;
    }

    if (audioCopy && audioCount > 0 && videoDuration > 0) {
        AlignAudioToVideoWindow(audioCopy, &audioCount, videoOriginTs, videoDuration, "Mixed audio");
    }
    for (int i = 0; i < audio->perSourceCount; i++) {
        if (perSourceCopies[i] && perSourceCounts[i] > 0 && videoDuration > 0) {
            char label[32];
            snprintf(label, sizeof(label), "Source %d audio", i);
            AlignAudioToVideoWindow(perSourceCopies[i], &perSourceCounts[i], videoOriginTs, videoDuration, label);
        }
    }
    
    /* Build multi-track audio array: track 0 = mixed, tracks 1..N = per-source */
    int totalTracks = 1 + audio->perSourceCount; /* mixed + per-source */
    MuxerAudioTrack audioTracks[1 + MAX_AUDIO_SOURCES] = {0};
    
    /* Track 0: mixed */
    audioTracks[0].samples = audioCopy;
    audioTracks[0].sampleCount = audioCount;
    audioTracks[0].config.sampleRate = AAC_SAMPLE_RATE;
    audioTracks[0].config.channels = AAC_CHANNELS;
    audioTracks[0].config.bitrate = AAC_BITRATE;
    audioTracks[0].config.configData = audio->configData;
    audioTracks[0].config.configSize = audio->configSize;
    
    /* Tracks 1..N: per-source */
    for (int i = 0; i < audio->perSourceCount; i++) {
        audioTracks[1 + i].samples = perSourceCopies[i];
        audioTracks[1 + i].sampleCount = perSourceCounts[i];
        audioTracks[1 + i].config.sampleRate = AAC_SAMPLE_RATE;
        audioTracks[1 + i].config.channels = AAC_CHANNELS;
        audioTracks[1 + i].config.bitrate = AAC_BITRATE;
        audioTracks[1 + i].config.configData = audio->perSourceConfigData[i];
        audioTracks[1 + i].config.configSize = audio->perSourceConfigSize[i];
    }
    
    /* Mux to file */
    if (audioCopy && audioCount > 0) {
        ReplayLog("  Starting save (%d audio tracks, %d mixed samples)...\n", totalTracks, audioCount);
        ok = MP4Muxer_WriteFileWithMultiAudio(state->savePath,
                                               videoSamples, videoCount, &videoConfig,
                                               audioTracks, totalTracks);
    } else {
        ReplayLog("  Starting save (video-only path)...\n");
        ok = MP4Muxer_WriteFile(state->savePath, videoSamples, videoCount, &videoConfig);
    }
    
    /* Free video samples */
    for (int i = 0; i < videoCount; i++) {
        if (videoSamples[i].data) free(videoSamples[i].data);
    }
    free(videoSamples);
    
    /* Free audio copies */
    FreeAudioSampleCopies(audioCopy, audioCount);
    for (int i = 0; i < audio->perSourceCount; i++) {
        FreeAudioSampleCopies(perSourceCopies[i], perSourceCounts[i]);
    }
    
    ReplayLog("SAVE %s\n", ok ? "OK" : "FAILED");
    return ok;
}

/* ============================================================================
 * CAPTURE THREAD
 * ============================================================================ */

static DWORD WINAPI BufferThreadProc(LPVOID param) {
    ReplayBufferState* state = (ReplayBufferState*)param;
    if (!state) return 1;
    
    /* Initialize COM on this thread for WASAPI audio device access.
     * Track whether this call actually acquired an init reference so we only
     * call CoUninitialize() when paired with a successful init. Per MSDN,
     * RPC_E_CHANGED_MODE means the thread was already initialized by someone
     * else with a different concurrency model — we did NOT take a reference
     * and must NOT uninitialize. */
    HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hrCom) && hrCom != RPC_E_CHANGED_MODE) {
        ReplayLog("BufferThread: CoInitializeEx failed (0x%08X)\n", hrCom);
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        return 1;
    }
    BOOL coInitialized = (hrCom == S_OK || hrCom == S_FALSE);
    
    /* Reset internal state at start of each run to prevent stale state
     * NOTE: We only zero the video state, not audio state.
     * The audio critical section was initialized in ReplayBuffer_Init
     * and CRITICAL_SECTION cannot be copied by value - it must remain in place. */
    ZeroMemory(&g_internal.video, sizeof(g_internal.video));
    /* Audio state (including its samples array) is cleaned up by ReplayBuffer_Start
     * before creating this thread, so we don't need to touch it here */
    
    ReplayLog("BufferThread started (ShadowPlay RAM mode)\n");
    
    ReplayLog("Config: replayEnabled=%d, duration=%d, captureSource=%d, monitorIndex=%d\n",
              g_config.replayEnabled, g_config.replayDuration, 
              g_config.replayCaptureSource, g_config.replayMonitorIndex);
              
    ReplayLog("Config: replayFPS=%d, replayAspectRatio=%d, quality=%d\n",
              g_config.replayFPS, g_config.replayAspectRatio, g_config.quality);
    
    /* Setup capture region */
    CaptureState* capture = &g_capture;
    RECT rect = {0};
    
    if (!InitCaptureRegion(state, capture, &rect)) {
        ReplayLog("InitCaptureRegion failed\n");
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        if (coInitialized) CoUninitialize();
        return 1;
    }

    /* One-shot topology dump: makes wrong-monitor configs obvious in logs
     * (e.g. user picked monitor 1 in settings but DXGI bound output 0 because
     * the PnP lock was set at app-init time before SetMonitor ran). Without
     * this, a "buffer is on wrong screen" symptom only surfaces when a profile
     * game becomes foreground and the sampler attach-time mismatch warning fires. */
    Capture_LogMonitorTopology(capture);
    
    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;
    
    ReplayLog("Raw monitor bounds: %dx%d (rect: %d,%d,%d,%d)\n", 
              width, height, rect.left, rect.top, rect.right, rect.bottom);
    
    /* Apply aspect ratio adjustment if configured */
    ApplyAspectRatioAdjustment(&rect, &width, &height);
    
    if (width <= 0 || height <= 0) {
        ReplayLog("Invalid capture size: %dx%d\n", width, height);
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        if (coInitialized) CoUninitialize();
        return 1;
    }
    
    // Update capture to use cropped region
    if (!Capture_SetRegion(capture, rect)) {
        ReplayLog("Capture_SetRegion failed - cannot capture region %d,%d,%d,%d\n",
                  rect.left, rect.top, rect.right, rect.bottom);
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        if (coInitialized) CoUninitialize();
        return 1;
    }
    
    // Re-read actual dimensions from capture state - Capture_SetRegion may clamp
    // the rect to the DXGI output bounds and re-apply even-rounding. Using the
    // capture's actual dimensions guarantees zero resizing in the pipeline.
    width = capture->captureWidth;
    height = capture->captureHeight;
    
    int fps = g_config.replayFPS;
    if (fps < MIN_FPS) fps = MIN_FPS;
    if (fps > MAX_FPS) fps = MAX_FPS;
    
    ReplayLog("Final capture params: %dx%d @ %d FPS, duration=%ds, quality=%d\n", 
              width, height, fps, g_config.replayDuration, g_config.quality);
    
    /* Initialize video encoding pipeline */
    GPUConverter gpuConverter = {0};
    ReplayVideoState* video = &g_internal.video;
    
    if (!InitVideoPipeline(capture, video, &gpuConverter, width, height, fps)) {
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        if (coInitialized) CoUninitialize();
        return 1;
    }
    
    /* Shared wall-clock anchor: audio and video MUST share this QPC value or
     * every save will be misaligned at the front edge (audio appears early /
     * video appears delayed). See AlignAudioToVideoWindow. Captured here \u2014
     * before audio init \u2014 so AudioCapture_StartAt receives the same t0 the
     * capture loop will use for video PTS. */
    LARGE_INTEGER perfFreq, lastFrameTime, captureStartTime;
    QueryPerformanceFrequency(&perfFreq);
    QueryPerformanceCounter(&captureStartTime);
    lastFrameTime = captureStartTime;

    /* Initialize audio capture if enabled */
    ReplayAudioState* audio = &g_internal.audio;
    AACEncoderError audioErr = AAC_OK;
    BOOL audioActive = InitAudioPipeline(state, audio, captureStartTime, &audioErr);
    
    /* Kill feed sampler lifecycle — bound to whichever GameProfile matches
     * the current foreground window. Created/destroyed inside the capture
     * loop based on GetForegroundWindow polling (cheap; only does real
     * lookup work when HWND actually changes). */
    KillFeedSampler* kfSampler = NULL;
    GameProfile* currentProfile = NULL;
    HWND lastForegroundHwnd = NULL;
    ULONGLONG lastForegroundPollMs = 0;
    BOOL lastAutoClipEnabled = FALSE;
    state->killFeedSampler = NULL;
    
    /* Store audio error for caller to check */
    if (state->audioEnabled && !audioActive && audioErr != AAC_OK) {
        InterlockedExchange(&state->audioError, (LONG)audioErr);
        HWND notifyWnd = state->audioInitNotifyWnd;
        if (notifyWnd) {
            if (!PostMessage(notifyWnd, WM_AUDIO_INIT_COMPLETE, (WPARAM)audioErr, 0)) {
                ReplayLog("PostMessage(WM_AUDIO_INIT_COMPLETE) failed (GetLastError=%lu)\n", GetLastError());
            }
        }
    }
    
    // Timing - use floating point for precise frame intervals
    double frameIntervalMs = 1000.0 / (double)fps;  // 16.667ms for 60fps
    const FrameTimingMode timingMode = g_config.frameTimingMode;
    ReplayLog("Frame interval: %.4f ms (target fps=%d, timing=%s)\n",
              frameIntervalMs, fps,
              timingMode == FRAME_TIMING_VFR ? "vfr" : "cfr");

    // Request high-resolution timer (1ms precision)
    timeBeginPeriod(1);
    
    int frameCount = 0;
    int lastLogFrame = 0;

    /* CFR mode tracks wall-clock "slots" of size 1/fps. Each emitted frame
     * lands on a slot; gaps from slow capture are padded with duplicates of
     * the most recent frame so output is true CFR. lastSubmittedSlot = -1
     * means no frame submitted yet; haveLastFrame gates dup injection until
     * we have valid prior NV12 content in the GPUConverter output texture. */
    LONGLONG lastSubmittedSlot = -1;
    BOOL haveLastFrame = FALSE;
    int dupFramesEmitted = 0;
    /* Cap dups per iteration so a long stall (e.g. 5s freeze) doesn't try to
     * inject hundreds of frames in one loop pass and stall the buffer thread. */
    const int MAX_DUP_FRAMES_PER_ITER = 6;

    // Diagnostic counters (reset each run)
    int attemptCount = 0;
    int captureNullCount = 0;
    int convertNullCount = 0;
    int encodeFailCount = 0;  // Diagnostic counter only (no threshold logic)
    double totalCaptureMs = 0, totalConvertMs = 0, totalSubmitMs = 0;
    int timingCount = 0;

    /* Staleness self-check: catches "loop alive but produces nothing" failures
     * (the 25.6h QPC overflow that motivated this check, plus any future encoder
     * hang / GPU lost without flag). Uses GetTickCount64 so it can't itself be
     * broken by a bad QPC calculation. */
    ULONGLONG lastStaleCheckTick = 0;
    int lastStaleCheckFrames = 0;
    int lastStaleCheckAttempts = 0;
    const ULONGLONG STALE_CHECK_INTERVAL_MS = 10000;

    /* Capture-stats heartbeat: only useful when actively investigating a
     * "clip contents wrong" report, so gated on the debug console being open.
     * Emits AcquireNextFrame result counts plus foreground/topmost-on-buffer
     * context so a repro can prove (rather than assume) whether DXGI is
     * stalled, fresh, or somewhere in between. */
    ULONGLONG lastCaptureStatsTick = 0;
    const ULONGLONG CAPTURE_STATS_INTERVAL_MS = 5000;

    // Transition to CAPTURING state. Readiness is signaled once we have frames.
    InterlockedExchange(&state->state, REPLAY_STATE_CAPTURING);
    ReplayLog("Buffer thread ready, entering capture loop\n");

    // Build wait handle array for event-driven loop
    HANDLE waitHandles[2] = { state->hStopEvent, state->hSaveRequestEvent };
    
    while (InterlockedCompareExchange(&state->state, 0, 0) == REPLAY_STATE_CAPTURING) {
        // Heartbeat every iteration (non-blocking)
        Logger_Heartbeat(THREAD_BUFFER);

        /* Staleness check: loop iterating but frameCount frozen for 10s straight
         * means something silently broke (the buffer is going stale on disk). Done
         * here so it can't be skipped by any `continue` further down. */
        {
            ULONGLONG nowTick = GetTickCount64();
            if (lastStaleCheckTick == 0) {
                lastStaleCheckTick = nowTick;
                lastStaleCheckFrames = frameCount;
                lastStaleCheckAttempts = attemptCount;
            } else if (nowTick - lastStaleCheckTick >= STALE_CHECK_INTERVAL_MS) {
                int attemptsAdvanced = attemptCount - lastStaleCheckAttempts;
                int framesAdvanced = frameCount - lastStaleCheckFrames;
                if (framesAdvanced == 0 && attemptsAdvanced > 0) {
                    ReplayLog("WARNING: Capture loop alive but produced 0 frames in %llums "
                              "(attemptCount=%d advancing, frameCount=%d stuck) "
                              "-- buffer going stale, autoclip will not fire\n",
                              nowTick - lastStaleCheckTick, attemptCount, frameCount);
                }
                lastStaleCheckTick = nowTick;
                lastStaleCheckFrames = frameCount;
                lastStaleCheckAttempts = attemptCount;
            }
        }

        /* Capture-stats heartbeat (debug-console-gated). Cheap when console
         * closed: one GetTickCount64 + one compare per iteration. */
        if (DebugConsole_IsOpen()) {
            ULONGLONG nowTick = GetTickCount64();
            if (lastCaptureStatsTick == 0) {
                lastCaptureStatsTick = nowTick;
            } else if (nowTick - lastCaptureStatsTick >= CAPTURE_STATS_INTERVAL_MS) {
                Capture_LogStatsHeartbeat(capture);
                lastCaptureStatsTick = nowTick;
            }
        }

        // Check for stop/save events with 1ms timeout (allows frame timing)
        DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, 1);
        
        if (waitResult == WAIT_OBJECT_0) {
            // Stop event signaled
            ReplayLog("Stop event received\n");
            break;
        }
        
        if (waitResult == WAIT_OBJECT_0 + 1) {
            /* Save request event signaled */
            double duration = FrameBuffer_GetDuration(&video->frameBuffer);
            int count = FrameBuffer_GetCount(&video->frameBuffer);
            
            /* Calculate actual capture stats for diagnostics */
            LARGE_INTEGER nowTime = {0};
            QueryPerformanceCounter(&nowTime);
            double realElapsedSec = (double)(nowTime.QuadPart - captureStartTime.QuadPart) / perfFreq.QuadPart;
            double actualFPS = (realElapsedSec > 0) ? frameCount / realElapsedSec : 0;
            
            /* Snapshot audio->sampleCount under its lock — diagnostic-only read,
             * but still racy without the lock since audio thread mutates it. */
            int audioSampleSnapshot = 0;
            EnterCriticalSection(&audio->lock);
            audioSampleSnapshot = audio->sampleCount;
            LeaveCriticalSection(&audio->lock);
            
            ReplayLog("SAVE REQUEST: %d video samples (%.2fs), %d audio samples, after %.2fs real time\n", 
                      count, duration, audioSampleSnapshot, realElapsedSec);
            ReplayLog("  Actual capture rate: %.2f fps (target: %d fps)\n", actualFPS, fps);
            ReplayLog("  Output path: %s\n", state->savePath);
            
            /* Use helper function for save operation */
            BOOL saveOk = HandleSaveRequest(state, video, audio);
            InterlockedExchange(&state->saveSuccess, saveOk);
            
            /* Snapshot notification target before signaling/clearing so a fast
             * second SaveAsync cannot race the read against its own write.
             * SaveAsync gates new requests on savePending until we clear it below. */
            HWND notifyWnd = state->notifyWindow;
            UINT notifyMsg = state->notifyMessage;
            state->notifyWindow = NULL;
            state->notifyMessage = 0;
            
            /* Signal completion event (for sync API) */
            SetEvent(state->hSaveCompleteEvent);
            
            /* Post async notification if window was specified */
            if (notifyWnd && notifyMsg) {
                PostMessage(notifyWnd, notifyMsg, (WPARAM)saveOk, 0);
                ReplayLog("Posted save completion to hwnd=%p msg=%u success=%d\n",
                          (void*)notifyWnd, notifyMsg, saveOk);
            }
            
            /* Release the SaveAsync gate now that savePath/notify slots are
             * free to reuse and the completion notification has been posted. */
            InterlockedExchange(&state->savePending, 0);
            
            continue;  /* Skip frame capture this iteration */
        }
        
        /* === AUDIO CAPTURE === */
        if (audioActive && audio->capture && audio->encoder) {
            /* Read and encode mixed audio (track 0) */
            BYTE audioPcmBuf[8192];
            LONGLONG audioTs = 0;
            int audioBytes = AudioCapture_Read(audio->capture, audioPcmBuf, sizeof(audioPcmBuf), &audioTs);
            if (audioBytes > 0) {
                AACEncoder_Feed(audio->encoder, audioPcmBuf, audioBytes, audioTs);
            }
            
            /* Read and encode per-source audio (tracks 1..N) */
            for (int si = 0; si < audio->perSourceCount; si++) {
                if (!audio->perSourceEncoders[si]) continue;
                BYTE srcPcmBuf[8192];
                LONGLONG srcTs = 0;
                int srcBytes = AudioCapture_ReadSource(audio->capture, si, srcPcmBuf, sizeof(srcPcmBuf), &srcTs);
                if (srcBytes > 0) {
                    AACEncoder_Feed(audio->perSourceEncoders[si], srcPcmBuf, srcBytes, srcTs);
                }
            }
        }
        
        /* === FRAME CAPTURE (GPU PATH) === */
        LARGE_INTEGER currentTime = {0};
        QueryPerformanceCounter(&currentTime);
        double frameElapsedMs = (double)(currentTime.QuadPart - lastFrameTime.QuadPart) * 1000.0 / perfFreq.QuadPart;
        
        if (frameElapsedMs >= frameIntervalMs) {
            // Use ideal next frame time (prevents drift accumulation)
            lastFrameTime.QuadPart += (LONGLONG)(frameIntervalMs * perfFreq.QuadPart / 1000.0);
            
            // But if we're way behind, reset to now (prevents "catch up" burst)
            if ((currentTime.QuadPart - lastFrameTime.QuadPart) * 1000.0 / perfFreq.QuadPart > frameIntervalMs * 2) {
                lastFrameTime = currentTime;
            }
            
            attemptCount++;

            /* Wall-clock PTS: the timestamp this frame *should* have if the
             * loop were running on the ideal grid. In CFR mode we snap to the
             * nearest 1/fps slot so output stays on a constant-frame-rate
             * grid; in VFR mode we use the raw elapsed time so the file
             * carries true capture jitter. Both keep the audio/video time
             * base in agreement, fixing the "video buffer covers more real
             * seconds than audio buffer" desync (see research notes).
             *
             * Must use the split-divide helper: the inline `delta * 1e7 / freq`
             * pattern overflows LONGLONG at ~25.6h on a 10MHz QPC, silently
             * freezing the buffer (currentSlot wraps negative, every subsequent
             * frame is rejected by the `currentSlot <= lastSubmittedSlot` skip). */
            LONGLONG elapsedHns = Util_QpcDeltaToHns(currentTime, captureStartTime, perfFreq);
            LONGLONG currentSlot = (timingMode == FRAME_TIMING_CFR)
                ? (LONGLONG)(((double)elapsedHns * fps + 5000000.0) / 10000000.0)  /* round */
                : -1;  /* unused in VFR mode */
            UINT64 newFrameTimestamp = (timingMode == FRAME_TIMING_CFR)
                ? (UINT64)((double)currentSlot * frameIntervalMs * 10000.0)
                : (UINT64)elapsedHns;

            /* CFR gap fill: re-submit the previous frame's NV12 data (still
             * present in GPUConverter outputTexture from the prior iteration
             * since we haven't called Convert yet) for every missing slot. */
            if (timingMode == FRAME_TIMING_CFR && haveLastFrame && video->encoder &&
                gpuConverter.outputTexture && currentSlot > lastSubmittedSlot + 1) {
                LONGLONG gapStart = lastSubmittedSlot + 1;
                LONGLONG gapEnd = currentSlot - 1;
                int dupsThisIter = 0;
                for (LONGLONG s = gapStart; s <= gapEnd && dupsThisIter < MAX_DUP_FRAMES_PER_ITER; s++) {
                    UINT64 dupTs = (UINT64)((double)s * frameIntervalMs * 10000.0);
                    int dupResult = NVENCEncoder_SubmitTexture(video->encoder,
                                                               gpuConverter.outputTexture,
                                                               dupTs);
                    if (dupResult != 1) break;  /* stop on failure; new frame attempt follows */
                    frameCount++;
                    dupFramesEmitted++;
                    dupsThisIter++;
                    lastSubmittedSlot = s;
                    LONG newCount = InterlockedIncrement(&state->framesCaptured);
                    if (newCount == MIN_FRAMES_FOR_SAVE) {
                        InterlockedExchange(&state->bufferReady, TRUE);
                        SetEvent(state->hReadyEvent);
                        ReplayLog("Minimum frames captured (%d), ready for saves\n", MIN_FRAMES_FOR_SAVE);
                    }
                }
            }

            /* In CFR mode, skip if this slot was already filled by a dup or
             * the loop is firing faster than the slot rate. */
            if (timingMode == FRAME_TIMING_CFR && currentSlot <= lastSubmittedSlot) {
                continue;
            }

            // GPU path: capture → color convert → NVENC (all on GPU)
            
            // Pipeline timing for diagnostics
            LARGE_INTEGER t1, t2, t3, t4;
            
            if (gpuConverter.initialized && video->encoder) {
                QueryPerformanceCounter(&t1);
                ID3D11Texture2D* bgraTexture = Capture_GetFrameTexture(capture, NULL);
                QueryPerformanceCounter(&t2);
                
                if (bgraTexture) {
                    /* Auto-clip: poll foreground at ~2Hz and swap the sampler
                     * when the active game changes. The sampler doesn't even
                     * exist when the foreground exe isn't in our catalog. */
                    if (g_config.autoClipEnabled) {
                        ULONGLONG nowMs = GetTickCount64();
                        BOOL justEnabled = !lastAutoClipEnabled;
                        lastAutoClipEnabled = TRUE;
                        if (justEnabled || nowMs - lastForegroundPollMs >= 500) {
                            lastForegroundPollMs = nowMs;
                            BOOL fgChanged = GameProfile_ForegroundChanged(&lastForegroundHwnd);
                            if (fgChanged || justEnabled) {
                                GameProfile* matched = GameProfile_GetForegroundMatch();
                                if (matched != currentProfile) {
                                    if (kfSampler) {
                                        KillFeedSampler_Shutdown(kfSampler);
                                        kfSampler = NULL;
                                        state->killFeedSampler = NULL;
                                        ReplayLog("Auto-clip sampler shut down (was bound to '%s')\n",
                                                  currentProfile ? currentProfile->id : "<none>");
                                    }
                                    currentProfile = matched;
                                    if (matched && matched->userEnabled) {
                                        kfSampler = KillFeedSampler_Init(matched, capture,
                                                                         state->autoClipWnd);
                                        if (kfSampler) {
                                            state->killFeedSampler = kfSampler;
                                            ReplayLog("Auto-clip sampler initialized for '%s' (foreground match, re-attach OK)\n",
                                                      matched->id);

                                            /* Cross-monitor sanity check: if the
                                             * profile game's window is NOT on the
                                             * monitor the buffer is capturing, the
                                             * sampler will read the wrong region
                                             * for kill-feed detection AND any clip
                                             * saved will not show the game. Log
                                             * loudly so users can correct the
                                             * replay monitor setting. */
                                            HWND fgWnd = GetForegroundWindow();
                                            if (fgWnd) {
                                                RECT wr;
                                                if (GetWindowRect(fgWnd, &wr) && !IsRectEmpty(&wr)) {
                                                    POINT center = { (wr.left + wr.right) / 2,
                                                                      (wr.top + wr.bottom) / 2 };
                                                    int gameMon = -1;
                                                    RECT gameMonRect;
                                                    if (Capture_GetMonitorFromPoint(center, &gameMonRect, &gameMon)) {
                                                        if (gameMon != state->monitorIndex) {
                                                            ReplayLog("WARNING: '%s' is on monitor %d but replay buffer "
                                                                      "is capturing monitor %d -- detection AND saved clips "
                                                                      "will be WRONG. Update Settings > Video > Replay monitor.\n",
                                                                      matched->id, gameMon, state->monitorIndex);
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    } else if (!matched) {
                                        ReplayLog("Auto-clip: foreground changed, no catalog profile matches current foreground\n");
                                    }
                                }
                            }
                        }
                    } else {
                        lastAutoClipEnabled = FALSE;
                        if (kfSampler) {
                            KillFeedSampler_Shutdown(kfSampler);
                            kfSampler = NULL;
                            state->killFeedSampler = NULL;
                            currentProfile = NULL;
                        }
                    }

                    /* Feed kill feed sampler (handles scan interval internally).
                     * Skip on stale frames: otherwise NCC would run against the
                     * cached pre-FSE texture and potentially trigger an
                     * auto-clip save on stale content. The save path also
                     * rejects on staleness, but skipping here saves the
                     * NCC CPU cost. */
                    if (kfSampler &&
                        Capture_GetMsSinceLastFreshFrame(capture) <= CAPTURE_STALENESS_THRESHOLD_MS) {
                        KillFeedSampler_FeedFrame(kfSampler, capture, bgraTexture);
                    }
                    
                    ID3D11Texture2D* nv12Texture = GPUConverter_Convert(&gpuConverter, bgraTexture);
                    QueryPerformanceCounter(&t3);
                    
                    if (nv12Texture) {
                        /* Async API: Submit frame (fast, non-blocking)
                         * Output thread will call DrainCallback when frame completes
                         * Returns: 1=success, 0=transient failure, -1=device lost */
                        int submitResult = NVENCEncoder_SubmitTexture(video->encoder, nv12Texture, newFrameTimestamp);
                        QueryPerformanceCounter(&t4);
                        
                        if (submitResult == 1) {
                            frameCount++;  // Count submissions (frames delivered via callback)
                            encodeFailCount = 0;  // Reset consecutive failure counter
                            haveLastFrame = TRUE;
                            if (timingMode == FRAME_TIMING_CFR) {
                                lastSubmittedSlot = currentSlot;
                            }
                            
                            // Update state machine frame count
                            LONG newCount = InterlockedIncrement(&state->framesCaptured);
                            
                            // Signal ready event once we have enough frames
                            if (newCount == MIN_FRAMES_FOR_SAVE) {
                                InterlockedExchange(&state->bufferReady, TRUE);
                                SetEvent(state->hReadyEvent);
                                ReplayLog("Minimum frames captured (%d), ready for saves\n", MIN_FRAMES_FOR_SAVE);
                            }
                            
                            // Accumulate timing stats (submit should be <1ms in async mode)
                            totalCaptureMs += (double)(t2.QuadPart - t1.QuadPart) * 1000.0 / perfFreq.QuadPart;
                            totalConvertMs += (double)(t3.QuadPart - t2.QuadPart) * 1000.0 / perfFreq.QuadPart;
                            totalSubmitMs += (double)(t4.QuadPart - t3.QuadPart) * 1000.0 / perfFreq.QuadPart;
                            timingCount++;
                        } else if (submitResult == -1) {
                            // Device lost - exit cleanly, HealthMonitor will detect and recover
                            ReplayLog("NVENC DEVICE LOST - exiting for HealthMonitor recovery\n");
                            break;
                        } else {
                            // submitResult == 0: Transient failure (frame dropped)
                            encodeFailCount++;  // Track for diagnostics
                            // Don't try to self-recover - HealthMonitor will detect if we get stuck
                        }
                    } else {
                        convertNullCount++;
                    }
                } else {
                    captureNullCount++;
                    
                    // Check if access was lost (monitor sleep, resolution change, etc.)
                    if (capture->accessLost) {
                        ReplayLog("DXGI access lost detected - reinitializing duplication...\n");
                        
                        // Wait for desktop to stabilize, but check stop/save events
                        DWORD stabilizeWait = WaitForMultipleObjects(2, waitHandles, FALSE, 500);
                        if (stabilizeWait == WAIT_OBJECT_0) {
                            ReplayLog("Stop event during reinit wait\n");
                            break;  // Exit capture loop
                        }
                        if (stabilizeWait == WAIT_OBJECT_0 + 1) {
                            // Save requested during reinit - can't save with stale data
                            ReplayLog("Save requested during reinit - rejecting (access lost)\n");
                            InterlockedExchange(&state->saveSuccess, FALSE);
                            SetEvent(state->hSaveCompleteEvent);
                            /* Release SaveAsync gate so caller can retry once reinit completes */
                            InterlockedExchange(&state->savePending, 0);
                        }
                        
                        if (Capture_ReinitDuplication(capture)) {
                            ReplayLog("Duplication reinitialized successfully\n");
                            captureNullCount = 0;  // Reset counter after reinit
                        } else {
                            ReplayLog("WARNING: Failed to reinit duplication, will retry...\n");
                            // Longer wait before retry, but still check events
                            WaitForMultipleObjects(2, waitHandles, FALSE, 1000);
                        }
                    }
                }
            }
            
            // Early failure detection - if first 60 attempts all fail, log warning
            if (attemptCount == 60 && frameCount == 0) {
                ReplayLog("WARNING: First 60 capture attempts all failed! Check capture source.\n");
                ReplayLog("  capture=%d, convert=%d, encode=%d\n",
                          captureNullCount, convertNullCount, encodeFailCount);
            }
            
            // Log failures and timing periodically (every 10 seconds worth of attempts)
            if (attemptCount % (fps * 10) == 0 && attemptCount > 0) {
                if (timingCount > 0) {
                    ReplayLog("Pipeline timing (avg): capture=%.2fms, convert=%.2fms, submit=%.2fms, total=%.2fms\n",
                              totalCaptureMs / timingCount, totalConvertMs / timingCount, 
                              totalSubmitMs / timingCount,
                              (totalCaptureMs + totalConvertMs + totalSubmitMs) / timingCount);
                }
                if (captureNullCount + convertNullCount + encodeFailCount > 0) {
                    ReplayLog("Frame stats: attempts=%d, success=%d, failures: capture=%d, convert=%d, encode=%d\n",
                              attemptCount, frameCount, captureNullCount, convertNullCount, encodeFailCount);
                }
            }
            
            /* Periodic log with actual FPS calculation */
            if (frameCount - lastLogFrame >= fps * 5) {
                LARGE_INTEGER nowTime = {0};
                QueryPerformanceCounter(&nowTime);
                double logElapsedSec = (double)(nowTime.QuadPart - captureStartTime.QuadPart) / perfFreq.QuadPart;
                double actualFPS = frameCount / logElapsedSec;
                double attemptFPS = attemptCount / logElapsedSec;
                
                int currentQP = NVENCEncoder_GetQP(video->encoder);
                
                /* Get frame size stats to detect quality drift */
                UINT32 lastFrameSize = 0, minFrameSize = 0, maxFrameSize = 0, avgFrameSize = 0;
                NVENCEncoder_GetFrameSizeStats(video->encoder, &lastFrameSize, &minFrameSize, &maxFrameSize, &avgFrameSize);
                
                double duration = FrameBuffer_GetDuration(&video->frameBuffer);
                int bufCount = FrameBuffer_GetCount(&video->frameBuffer);
                size_t memMB = FrameBuffer_GetMemoryUsage(&video->frameBuffer) / (1024 * 1024);
                size_t memKB = FrameBuffer_GetMemoryUsage(&video->frameBuffer) / 1024;
                int avgKBPerFrame = bufCount > 0 ? (int)(memKB / bufCount) : 0;
                ReplayLog("Status: %d/%d frames in %.1fs (encode=%.1f fps, attempt=%.1f fps, target=%d fps, dups=%d), buffer=%.1fs (%d samples, %zu MB, %d KB/frame, QP=%d)\n",
                          frameCount, attemptCount, logElapsedSec, actualFPS, attemptFPS, fps, dupFramesEmitted, duration, bufCount, memMB, avgKBPerFrame, currentQP);
                
                /* Log leak tracker status if enabled (rate-limited internally) */
                LeakTracker_LogStatus();
                ReplayLog("  Frame sizes: last=%u, min=%u, max=%u, avg=%u bytes\n",
                          lastFrameSize, minFrameSize, maxFrameSize, avgFrameSize);
                
                /* Log failure breakdown if any */
                if (captureNullCount + convertNullCount + encodeFailCount > 0) {
                    ReplayLog("  Failures: capture=%d, convert=%d, encode=%d\n",
                              captureNullCount, convertNullCount, encodeFailCount);
                }
                
                lastLogFrame = frameCount;
            }
        }
        /* No Sleep() needed - WaitForMultipleObjects provides timing */
    }
    
    /* Cleanup */
    ReplayLog("Shutting down (state=%d)...\n", InterlockedCompareExchange(&state->state, 0, 0));
    
    /* Restore timer resolution */
    timeEndPeriod(1);
    
    /* Shutdown pipelines using helper functions */
    KillFeedSampler_Shutdown(kfSampler);
    state->killFeedSampler = NULL;
    if (audioActive) {
        ShutdownAudioPipeline(audio);
    }
    ShutdownVideoPipeline(video, &gpuConverter);
    
    if (coInitialized) CoUninitialize();
    ReplayLog("BufferThread exit\n");
    return 0;
}
