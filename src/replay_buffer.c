/*
 * replay_buffer.c - Orchestrates capture→encode→buffer→save pipeline (replay mode)
 *
 * USES: nvenc_encoder.c, gpu_converter.c, frame_buffer.c, mp4_muxer.c (batch)
 *
 * Continuously captures to RAM-based circular buffer of encoded HEVC frames.
 * On save: a worker thread muxes the buffered frames to MP4 (no re-encoding needed).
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
#include <mfapi.h>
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
 * ReplayAudioTrackBuffer - One encoded AAC output track in the replay buffer.
 * Mixed audio and per-source audio differ in how PCM is produced, but encoded
 * AAC samples share the same store/evict/copy/free mechanics.
 */
typedef struct ReplayAudioTrackBuffer {
    AACEncoder* encoder;                /* AAC encoder for this output track */
    MuxerAudioSample* samples;          /* Circular buffer of AAC samples */
    int sampleCount;                    /* Current sample count */
    int sampleCapacity;                 /* Allocated capacity */
    BYTE* configData;                   /* AAC AudioSpecificConfig (owned by encoder) */
    int configSize;                     /* Size of configData */
    LONGLONG maxDuration;               /* Max buffer duration (100-ns units) */
    CRITICAL_SECTION lock;              /* Protects samples array */
    BOOL lockInitialized;               /* Track CS initialization */
    int evictLogCounter;                /* Log throttle (resets on buffer restart) */
    int reallocFailCount;               /* Realloc failure log cap (resets on buffer restart) */
    const char* logLabel;               /* Human-readable log label */
    int sourceIndex;                    /* -1 for mixed, otherwise source index */
    BOOL trackLeakSamples;              /* Preserve existing leak tracker semantics */
} ReplayAudioTrackBuffer;

/*
 * ReplayAudioState - Audio encoding pipeline state
 * Owned by: Buffer thread, callbacks protected by lock
 * Lifetime: Created in BufferThreadProc, destroyed on thread exit
 */
typedef struct ReplayAudioState {
    AudioCaptureContext* capture;       /* WASAPI capture context */
    ReplayAudioTrackBuffer mixed;       /* Mixed AAC output track */
    
    /* Per-source AAC encoders and sample buffers (for multi-track output) */
    int perSourceCount;                              /* Number of active per-source encoders */
    ReplayAudioTrackBuffer perSource[MAX_AUDIO_SOURCES]; /* Individual AAC output tracks */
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
extern volatile LONG g_isRecording; /* From main.c */

static DWORD WINAPI BufferThreadProc(LPVOID param);

/* Alias for logging */
#define ReplayLog Logger_Log

#define ENCODE_FAIL_LIMIT 300

/* Callback for draining completed encoded frames into sample buffer */
/* Called from NVENC output thread - must be thread-safe */
static void DrainCallback(EncodedFrame* frame, void* userData) {
    FrameBuffer* buffer = (FrameBuffer*)userData;
    if (frame && frame->data && buffer) {
        FrameBuffer_Add(buffer, frame);
    }
}

static void ReplayAudioTrackBuffer_SetIdentity(ReplayAudioTrackBuffer* track,
                                               const char* logLabel,
                                               int sourceIndex,
                                               BOOL trackLeakSamples) {
    track->logLabel = logLabel;
    track->sourceIndex = sourceIndex;
    track->trackLeakSamples = trackLeakSamples;
}

static void ReplayAudioTrackBuffer_InitLock(ReplayAudioTrackBuffer* track,
                                            const char* logLabel,
                                            int sourceIndex,
                                            BOOL trackLeakSamples) {
    ReplayAudioTrackBuffer_SetIdentity(track, logLabel, sourceIndex, trackLeakSamples);
    InitializeCriticalSection(&track->lock);
    track->lockInitialized = TRUE;
}

static void ReplayAudioTrackBuffer_TrackAlloc(const ReplayAudioTrackBuffer* track) {
    if (track->trackLeakSamples) {
        LEAK_TRACK_AAC_SAMPLE_ALLOC();
    }
}

static void ReplayAudioTrackBuffer_FreeSampleData(const ReplayAudioTrackBuffer* track,
                                                  MuxerAudioSample* sample) {
    if (sample && sample->data) {
        if (track->trackLeakSamples) {
            LEAK_TRACK_AAC_SAMPLE_FREE();
        }
        SAFE_FREE(sample->data);
    }
}

static void ReplayAudioTrackBuffer_ClearSamplesLocked(ReplayAudioTrackBuffer* track,
                                                      BOOL freeArray) {
    for (int i = 0; i < track->sampleCount; i++) {
        ReplayAudioTrackBuffer_FreeSampleData(track, &track->samples[i]);
    }
    if (freeArray) {
        SAFE_FREE(track->samples);
        track->sampleCapacity = 0;
    }
    track->sampleCount = 0;
}

static void ReplayAudioTrackBuffer_AddSampleLocked(ReplayAudioTrackBuffer* track,
                                                   const AACSample* sample) {
    if (!sample || !sample->data || sample->size <= 0 || !track) return;

    if (track->sampleCount > 0 && track->maxDuration > 0) {
        int evicted = 0;
        while (track->sampleCount > 0) {
            LONGLONG oldest = track->samples[0].timestamp;
            LONGLONG span = sample->timestamp - oldest;

            if (span <= track->maxDuration) {
                break;
            }

            ReplayAudioTrackBuffer_FreeSampleData(track, &track->samples[0]);
            memmove(track->samples, track->samples + 1,
                    (track->sampleCount - 1) * sizeof(MuxerAudioSample));
            track->sampleCount--;
            evicted++;
        }

        track->evictLogCounter++;
        if (evicted > 0 && (track->evictLogCounter % AUDIO_EVICT_LOG_INTERVAL) == 0) {
            double spanSec = 0;
            if (track->sampleCount > 0) {
                spanSec = (sample->timestamp - track->samples[0].timestamp) / (double)MF_UNITS_PER_SECOND;
            }
            if (track->sourceIndex >= 0) {
                ReplayLog("Audio track %d eviction: removed %d, count=%d, span=%.2fs\n",
                          track->sourceIndex, evicted, track->sampleCount, spanSec);
            } else {
                ReplayLog("Audio eviction: removed %d samples, count=%d, span=%.2fs\n",
                          evicted, track->sampleCount, spanSec);
            }
        }
    }

    if (track->sampleCount >= track->sampleCapacity) {
        int newCapacity = track->sampleCapacity == 0 ? INITIAL_AUDIO_CAPACITY : track->sampleCapacity * AUDIO_CAPACITY_GROWTH_FACTOR;
        if (newCapacity > MAX_AUDIO_SAMPLES) newCapacity = MAX_AUDIO_SAMPLES;

        if (track->sampleCount >= newCapacity) {
            int toKeep = (int)(newCapacity * EMERGENCY_KEEP_FRACTION);
            int toRemove = track->sampleCount - toKeep;

            for (int i = 0; i < toRemove && i < track->sampleCount; i++) {
                ReplayAudioTrackBuffer_FreeSampleData(track, &track->samples[i]);
            }

            memmove(track->samples, track->samples + toRemove,
                    toKeep * sizeof(MuxerAudioSample));
            track->sampleCount = toKeep;
        } else {
            MuxerAudioSample* newArr = realloc(track->samples,
                                               newCapacity * sizeof(MuxerAudioSample));
            if (newArr) {
                if (track->sampleCapacity < newCapacity) {
                    memset(newArr + track->sampleCapacity, 0,
                           (newCapacity - track->sampleCapacity) * sizeof(MuxerAudioSample));
                }
                track->samples = newArr;
                track->sampleCapacity = newCapacity;
            } else {
                if (++track->reallocFailCount <= MAX_REALLOC_FAIL_LOGS) {
                    if (track->sourceIndex >= 0) {
                        ReplayLog("WARNING: Audio track %d buffer realloc failed (count=%d, capacity=%d)\n",
                                  track->sourceIndex, track->sampleCount, newCapacity);
                    } else {
                        ReplayLog("WARNING: Audio buffer realloc failed (count=%d, capacity=%d)\n",
                                  track->sampleCount, newCapacity);
                    }
                }
            }
        }
    }

    if (track->sampleCount < track->sampleCapacity) {
        MuxerAudioSample* dst = &track->samples[track->sampleCount];
        dst->data = (BYTE*)malloc(sample->size);
        if (dst->data) {
            ReplayAudioTrackBuffer_TrackAlloc(track);
            memcpy(dst->data, sample->data, sample->size);
            dst->size = sample->size;
            dst->timestamp = sample->timestamp;
            dst->duration = sample->duration;
            track->sampleCount++;
        }
    }
}

static BOOL ReplayAudioTrackBuffer_CopySamplesForMuxingLocked(ReplayAudioTrackBuffer* track,
                                                              MuxerAudioSample** outCopy,
                                                              int* outCount) {
    *outCopy = NULL;
    *outCount = 0;

    if (track->sampleCount <= 0 || !track->samples ||
        !track->configData || track->configSize <= 0) {
        return TRUE;
    }

    int count = track->sampleCount;
    size_t allocSize = (size_t)count * sizeof(MuxerAudioSample);
    if (allocSize / sizeof(MuxerAudioSample) != (size_t)count) {
        ReplayLog("WARNING: Audio allocation overflow, skipping audio\n");
        return TRUE;
    }

    MuxerAudioSample* copy = (MuxerAudioSample*)malloc(allocSize);
    if (!copy) return TRUE;
    memset(copy, 0, allocSize);

    int copied = 0;
    for (int i = 0; i < count; i++) {
        MuxerAudioSample* src = &track->samples[i];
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
            ReplayLog("WARNING: Audio copy malloc failed at sample %d/%d\n", i, count);
            for (int j = 0; j < i; j++) {
                if (copy[j].data) free(copy[j].data);
            }
            free(copy);
            return TRUE;
        }
    }

    *outCopy = copy;
    *outCount = copied;
    return TRUE;
}

static BOOL ReplayAudioTrackBuffer_CopySamplesForMuxing(ReplayAudioTrackBuffer* track,
                                                        MuxerAudioSample** outCopy,
                                                        int* outCount) {
    *outCopy = NULL;
    *outCount = 0;

    if (!track->lockInitialized) return TRUE;

    EnterCriticalSection(&track->lock);
    BOOL ok = ReplayAudioTrackBuffer_CopySamplesForMuxingLocked(track, outCopy, outCount);
    LeaveCriticalSection(&track->lock);
    return ok;
}

/* Audio track callback - stores encoded AAC samples for one output track */
static void AudioTrackEncoderCallback(const AACSample* sample, void* userData) {
    ReplayAudioTrackBuffer* track = (ReplayAudioTrackBuffer*)userData;
    if (!sample || !sample->data || sample->size <= 0 || !track || !track->lockInitialized) return;

    EnterCriticalSection(&track->lock);
    ReplayAudioTrackBuffer_AddSampleLocked(track, sample);
    LeaveCriticalSection(&track->lock);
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
    if (g_internal.audio.mixed.lockInitialized) {
        ReplayLog("ReplayBuffer_Init: prior audio CS still initialized, tearing it down\n");
        DeleteCriticalSection(&g_internal.audio.mixed.lock);
        g_internal.audio.mixed.lockInitialized = FALSE;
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
    ReplayAudioTrackBuffer_InitLock(&g_internal.audio.mixed, "Audio", -1, TRUE);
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
    if (audio->mixed.lockInitialized) {
        EnterCriticalSection(&audio->mixed.lock);
        ReplayAudioTrackBuffer_ClearSamplesLocked(&audio->mixed, TRUE);
        audio->mixed.maxDuration = 0;
        LeaveCriticalSection(&audio->mixed.lock);
        
        DeleteCriticalSection(&audio->mixed.lock);
        audio->mixed.lockInitialized = FALSE;
    }
    
    /* Logger cleanup is handled by Logger_Shutdown in main.c */
}

BOOL ReplayBuffer_Start(ReplayBufferState* state, AppConfig* config) {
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
    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
        ReplayLog("ReplayBuffer_Start: refusing start while recording (shared NVENC and g_capture)\n");
        return FALSE;
    }
    
    state->enabled = config->replayEnabled;
    state->durationSeconds = config->replayDuration;
    state->captureSource = config->replayCaptureSource;
    BOOL hadMonitorId = config->replayMonitorId[0] != '\0';
    int monitorIndex = Capture_ResolveMonitor(config->replayMonitorId, sizeof(config->replayMonitorId),
                                              config->replayMonitorIndex);
    state->monitorIndex = monitorIndex;
    BOOL moved = monitorIndex >= 0 && monitorIndex != config->replayMonitorIndex;
    if (moved) {
        ReplayLog("ReplayBuffer_Start: replay monitor %s moved from index %d to %d\n",
                  config->replayMonitorId, config->replayMonitorIndex, monitorIndex);
        config->replayMonitorIndex = monitorIndex;
    }
    // Saved now because the app usually ends with the session, without a clean exit
    if (moved || (!hadMonitorId && config->replayMonitorId[0] != '\0')) {
        Config_Save(config);
    }
    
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
    EnterCriticalSection(&audio->mixed.lock);
    ReplayAudioTrackBuffer_ClearSamplesLocked(&audio->mixed, FALSE);
    audio->mixed.maxDuration = 0;
    LeaveCriticalSection(&audio->mixed.lock);
    
    state->bufferThread = CreateThread(NULL, 0, BufferThreadProc, state, 0, NULL);
    state->isBuffering = (state->bufferThread != NULL);
    
    if (!state->isBuffering) {
        InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
        return FALSE;
    }

    /* Fire-and-forget: the buffer thread initializes NVENC and WASAPI in the
     * background and sets bufferReady once it has enough frames. SaveAsync
     * refuses until then, so returning before readiness does not start a save.
     * Waiting on hReadyEvent here blocked the UI thread in WM_DEFERRED_INIT
     * and produced the "not responding" spinner. */

    return state->isBuffering;
}

/* Seqlock: the sequence is odd while the buffer thread writes the rectangle. */
void ReplayBuffer_SetRecordedRect(ReplayBufferState* state, RECT rect) {
    if (!state) return;
    InterlockedIncrement(&state->recordedRectSeq);
    InterlockedExchange(&state->recordedLeft, rect.left);
    InterlockedExchange(&state->recordedTop, rect.top);
    InterlockedExchange(&state->recordedRight, rect.right);
    InterlockedExchange(&state->recordedBottom, rect.bottom);
    InterlockedIncrement(&state->recordedRectSeq);
}

void ReplayBuffer_ClearRecordedRect(ReplayBufferState* state) {
    RECT none = {0};
    ReplayBuffer_SetRecordedRect(state, none);
}

BOOL ReplayBuffer_CopyRecordedRect(ReplayBufferState* state, RECT* out) {
    RECT rect;
    LONG seq;
    if (!state || !out) return FALSE;
    seq = InterlockedCompareExchange(&state->recordedRectSeq, 0, 0);
    if (seq & 1) return FALSE;
    rect.left = InterlockedCompareExchange(&state->recordedLeft, 0, 0);
    rect.top = InterlockedCompareExchange(&state->recordedTop, 0, 0);
    rect.right = InterlockedCompareExchange(&state->recordedRight, 0, 0);
    rect.bottom = InterlockedCompareExchange(&state->recordedBottom, 0, 0);
    if (InterlockedCompareExchange(&state->recordedRectSeq, 0, 0) != seq) return FALSE;
    if (rect.right <= rect.left || rect.bottom <= rect.top) return FALSE;
    *out = rect;
    return TRUE;
}

BOOL ReplayBuffer_Stop(ReplayBufferState* state) {
    if (!state) return FALSE;
    if (!state->isBuffering) {
        ReplayBuffer_ClearRecordedRect(state);
        return TRUE;
    }
    
    /* Log final leak tracker status before shutdown */
    LeakTracker_LogStatusForced();
    
    /* Signal stop via event (proper cross-thread communication) */
    InterlockedExchange(&state->bufferReady, FALSE);
    (void)InterlockedExchange(&state->state, REPLAY_STATE_STOPPING);
    SetEvent(state->hStopEvent);
    
    if (state->bufferThread) {
        /* 10s budget covers worst-case inner waits: kill-feed shutdown (no
         * timeout, but the worker checks stop between template scales),
         * audio-capture stop (3s mix + 3s/source = up to 12s theoretical but
         * < 3s in practice), and NVENC destroy (no inner timeout). */
        DWORD waitResult = WaitForSingleObject(state->bufferThread, 10000);
        if (waitResult == WAIT_TIMEOUT && InterlockedCompareExchange(&state->savePending, 0, 0)) {
            /* The buffer thread exits after the save it is writing. 20 s in all
             * stays under the 30 s watchdog when Close calls this on the UI thread. */
            ReplayLog("ReplayBuffer_Stop: a save is still writing, waiting up to 10 s more\n");
            waitResult = WaitForSingleObject(state->bufferThread, 10000);
        }
        
        if (waitResult == WAIT_TIMEOUT) {
            /* Thread is hung - leak resources safely (TerminateThread doesn't work
             * for NVENC threads). Keep isBuffering TRUE and keep the thread handle
             * open so callers cannot start a second buffer thread on top of it. */
            ReplayLog("WARNING: Buffer thread hung, refusing to mark stopped\n");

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
    ReplayBuffer_ClearRecordedRect(state);
    return TRUE;
}

BOOL ReplayBuffer_IsActive(const ReplayBufferState* state) {
    if (!state) return FALSE;
    LONG s = InterlockedCompareExchange((volatile LONG*)&state->state, 0, 0);
    return (s == REPLAY_STATE_STARTING ||
            s == REPLAY_STATE_CAPTURING ||
            s == REPLAY_STATE_STOPPING);
}

/* A still desktop or windowed app also stops fresh frames, and there the
 * cached frame is correct. Shell desktop windows cover the output too. */
static BOOL ForegroundCoversCapturedOutput(void) {
    HWND fg = GetForegroundWindow();
    if (!fg || fg == GetShellWindow()) return FALSE;
    char cls[16];
    if (GetClassNameA(fg, cls, sizeof(cls)) && strcmp(cls, "WorkerW") == 0) return FALSE;
    RECT wr;
    if (!GetWindowRect(fg, &wr)) return FALSE;
    RECT out = g_capture.outputDesc.DesktopCoordinates;
    return wr.left <= out.left && wr.top <= out.top &&
           wr.right >= out.right && wr.bottom >= out.bottom;
}

static void CreateAcceptedSaveDirectory(const char* filePath) {
    char dir[MAX_PATH];
    char* slash;
    DWORD attr;
    DWORD err;

    if (!filePath || !filePath[0]) return;
    strncpy(dir, filePath, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    slash = strrchr(dir, '\\');
    if (!slash || slash == dir) return;
    *slash = '\0';
    if (CreateDirectoryA(dir, NULL)) return;
    err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        attr = GetFileAttributesA(dir);
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return;
    }
    ReplayLog("SaveAsync: directory not created: %s (%lu)\n", dir, err);
}

ReplaySaveStatus ReplayBuffer_SaveReadiness(ReplayBufferState* state) {
    LONG currentState;
    LONG frames;

    LWSR_ASSERT(state != NULL);
    if (!state) return REPLAY_SAVE_NOT_BUFFERING;

    currentState = InterlockedCompareExchange(&state->state, 0, 0);
    if (currentState == REPLAY_STATE_ERROR) {
        ReplayLog("SaveAsync rejected: buffer is in ERROR\n");
        return REPLAY_SAVE_BUFFER_FAILED;
    }
    if (!state->isBuffering) {
        ReplayLog("SaveAsync rejected: not buffering\n");
        return REPLAY_SAVE_NOT_BUFFERING;
    }
    if (currentState != REPLAY_STATE_CAPTURING) {
        ReplayLog("SaveAsync rejected: state=%d (expected CAPTURING=%d)\n", 
                  currentState, REPLAY_STATE_CAPTURING);
        return REPLAY_SAVE_NOT_READY;
    }
    
    frames = InterlockedCompareExchange(&state->framesCaptured, 0, 0);
    if (frames < MIN_FRAMES_FOR_SAVE) {
        ReplayLog("SaveAsync rejected: only %d frames captured (need %d)\n", frames, MIN_FRAMES_FOR_SAVE);
        return REPLAY_SAVE_NOT_READY;
    }
    return REPLAY_SAVE_STARTED;
}

ReplaySaveStatus ReplayBuffer_SaveAsync(ReplayBufferState* state, const char* outputPath, int maxSeconds,
                                        HWND notifyWindow, UINT notifyMessage) {
    ReplaySaveStatus ready;

    LWSR_ASSERT(state != NULL);
    LWSR_ASSERT(outputPath != NULL);
    LWSR_ASSERT(maxSeconds >= 0);
    
    if (!state || !outputPath) {
        ReplayLog("SaveAsync rejected: state=%p, path=%s\n",
                  state, outputPath ? outputPath : "NULL");
        return state ? REPLAY_SAVE_NOT_READY : REPLAY_SAVE_NOT_BUFFERING;
    }
    ready = ReplayBuffer_SaveReadiness(state);
    if (ready != REPLAY_SAVE_STARTED) return ready;

    /* No fresh DXGI frame while a window covers the output. Capture then
     * re-emits the last texture, so the ring would be a frozen clip. Lock,
     * UAC, sleep, and exclusive fullscreen all land here. */
    ULONGLONG msSinceFresh = Capture_GetMsSinceLastFreshFrame(&g_capture);
    if (msSinceFresh > CAPTURE_STALENESS_THRESHOLD_MS && ForegroundCoversCapturedOutput()) {
        ReplayLog("SaveAsync rejected: no fresh capture frame for %llu ms "
                  "(>%d ms threshold) while the foreground window covers the output\n",
                  msSinceFresh, CAPTURE_STALENESS_THRESHOLD_MS);
        return REPLAY_SAVE_STALE;
    }
    
    /* CAS guard: reject if a save is already pending/in-flight. This closes
     * the producer/consumer race on savePath / notifyWindow / notifyMessage.
     * The buffer thread clears savePending after PostMessage completes. */
    if (InterlockedCompareExchange(&state->savePending, 1, 0) != 0) {
        ReplayLog("SaveAsync rejected: prior save still pending\n");
        return REPLAY_SAVE_ALREADY_WRITING;
    }
    
    // Set up save parameters and notification target
    strncpy(state->savePath, outputPath, MAX_PATH - 1);
    state->savePath[MAX_PATH - 1] = '\0';
    state->saveMaxSeconds = maxSeconds > 0 ? maxSeconds : 0;
    InterlockedExchange(&state->saveSuccess, FALSE);
    state->notifyWindow = notifyWindow;
    state->notifyMessage = notifyMessage;
    CreateAcceptedSaveDirectory(state->savePath);
    
    // Signal save request - buffer thread will handle it and post notification when done
    SetEvent(state->hSaveRequestEvent);
    
    ReplayLog("SaveAsync: Save requested (max %d s, 0 = whole buffer), will notify hwnd=%p msg=%u\n",
              state->saveMaxSeconds, (void*)notifyWindow, notifyMessage);
    return REPLAY_SAVE_STARTED;
}

int ReplayBuffer_EstimateRAMUsage(int durationSec, int w, int h, int fps, QualityPreset quality) {
    /* Preconditions */
    LWSR_ASSERT(durationSec > 0);
    LWSR_ASSERT(w > 0);
    LWSR_ASSERT(h > 0);
    LWSR_ASSERT(fps > 0);
    
    double bps = (double)Util_VideoBitrateCeiling(w, h, fps, quality)
               + (double)(1 + MAX_AUDIO_SOURCES) * AAC_BITRATE;
    return (int)(bps * durationSec / 8.0 / (1024.0 * 1024.0));
}

/* ============================================================================
 * BUFFER THREAD HELPER FUNCTIONS
 * ============================================================================ */

/**
 * Initialize capture region based on replay buffer configuration.
 * Sets up monitor bounds as configured.
 * 
 * @param state    Replay buffer state with capture source config
 * @param outRect  Output rectangle for capture bounds
 * @return TRUE if capture region was configured successfully
 */
static BOOL InitCaptureRegion(ReplayBufferState* state, RECT* outRect) {
    SetRectEmpty(outRect);
    if (state->monitorIndex < 0) return FALSE;
    Capture_GetMonitorBoundsByIndex(state->monitorIndex, outRect);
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
    audio->mixed.encoder = AACEncoder_CreateEx(&aacErr);
    if (!audio->mixed.encoder) {
        ReplayLog("AACEncoder_Create failed (error=%d)\n", (int)aacErr);
        if (outAudioError) *outAudioError = aacErr;
        AudioCapture_Destroy(audio->capture);
        audio->capture = NULL;
        return FALSE;
    }
    
    ReplayAudioTrackBuffer_SetIdentity(&audio->mixed, "Audio", -1, TRUE);
    AACEncoder_SetCallback(audio->mixed.encoder, AudioTrackEncoderCallback, &audio->mixed);
    
    /* Set audio max duration to match video buffer (in 100-ns units) */
    LONGLONG maxDuration = (LONGLONG)g_config.replayDuration * 10000000LL;
    audio->mixed.maxDuration = maxDuration;
    ReplayLog("Audio eviction enabled: max duration = %ds\n", g_config.replayDuration);
    
    /* Get AAC config for muxer */
    AACEncoder_GetConfig(audio->mixed.encoder, &audio->mixed.configData, &audio->mixed.configSize);
    
    if (!AudioCapture_StartAt(audio->capture, t0)) {
        ReplayLog("AudioCapture_StartAt failed\n");
        AACEncoder_Destroy(audio->mixed.encoder);
        AudioCapture_Destroy(audio->capture);
        audio->mixed.encoder = NULL;
        audio->capture = NULL;
        return FALSE;
    }
    
    /* Create per-source AAC encoders for multi-track output */
    audio->perSourceCount = AudioCapture_GetSourceCount(audio->capture);
    ReplayLog("Creating %d per-source AAC encoders for multi-track...\n", audio->perSourceCount);
    for (int i = 0; i < audio->perSourceCount; i++) {
        ReplayAudioTrackBuffer* track = &audio->perSource[i];
        ReplayAudioTrackBuffer_InitLock(track, "Audio track", i, FALSE);
        track->maxDuration = maxDuration;
        
        AACEncoderError psErr = AAC_OK;
        track->encoder = AACEncoder_CreateEx(&psErr);
        if (track->encoder) {
            AACEncoder_SetCallback(track->encoder, AudioTrackEncoderCallback, track);
            AACEncoder_GetConfig(track->encoder, &track->configData, &track->configSize);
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
    if (audio->mixed.encoder) {
        AACEncoder_Destroy(audio->mixed.encoder);
        audio->mixed.encoder = NULL;
    }
    
    /* Destroy per-source encoders and free their sample buffers */
    for (int i = 0; i < audio->perSourceCount; i++) {
        ReplayAudioTrackBuffer* track = &audio->perSource[i];
        if (track->encoder) {
            AACEncoder_Destroy(track->encoder);
            track->encoder = NULL;
        }
        if (track->lockInitialized) {
            EnterCriticalSection(&track->lock);
            ReplayAudioTrackBuffer_ClearSamplesLocked(track, TRUE);
            LeaveCriticalSection(&track->lock);
            DeleteCriticalSection(&track->lock);
            track->lockInitialized = FALSE;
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
 * Free audio sample copies created for muxing.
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

/* One save, written by a worker thread so capture never waits for the disk.
 * It owns copies of everything the write reads, so the run can stop while the
 * file is still being written. */
typedef struct SaveJob {
    HANDLE worker;
    char path[MAX_PATH];
    BufferedFrame* frames;
    int frameCount;
    MuxerConfig videoConfig;
    BYTE seqHeader[MAX_SEQ_HEADER_SIZE];
    MuxerAudioTrack tracks[1 + MAX_AUDIO_SOURCES];
    int trackCount;
    ULONGLONG clipMs;
    BOOL ok;
} SaveJob;

/* Takes ownership of samples. A track whose codec config cannot be copied is dropped. */
static void SaveJob_AddTrack(SaveJob* job, const ReplayAudioTrackBuffer* source,
                             MuxerAudioSample* samples, int sampleCount) {
    BYTE* config = samples ? (BYTE*)malloc((size_t)source->configSize) : NULL;
    if (config) {
        memcpy(config, source->configData, (size_t)source->configSize);
    } else {
        FreeAudioSampleCopies(samples, sampleCount);
        samples = NULL;
        sampleCount = 0;
    }
    MuxerAudioTrack* track = &job->tracks[job->trackCount++];
    track->samples = samples;
    track->sampleCount = sampleCount;
    track->config.sampleRate = AAC_SAMPLE_RATE;
    track->config.channels = AAC_CHANNELS;
    track->config.bitrate = AAC_BITRATE;
    track->config.configData = config;
    track->config.configSize = config ? source->configSize : 0;
}

static void SaveJob_ReleaseSamples(SaveJob* job) {
    FrameBuffer_ReleaseFrames(job->frames, job->frameCount);
    for (int t = 0; t < job->trackCount; t++) {
        FreeAudioSampleCopies((MuxerAudioSample*)job->tracks[t].samples, job->tracks[t].sampleCount);
        free(job->tracks[t].config.configData);
    }
}

/**
 * Build a save from what the buffers hold now, on the buffer thread.
 * 
 * @param state      Replay buffer state with output path
 * @param video      Video state with sample buffer
 * @param audio      Audio state with samples
 * @return The job, or NULL if there is nothing to save
 */
static SaveJob* SaveJob_Create(ReplayBufferState* state, ReplayVideoState* video, 
                               ReplayAudioState* audio) {
    SaveJob* job = (SaveJob*)calloc(1, sizeof(SaveJob));
    if (!job) return NULL;
    
    MuxerAudioSample* audioCopy = NULL;
    int audioCount = 0;
    
    ReplayAudioTrackBuffer_CopySamplesForMuxing(&audio->mixed, &audioCopy, &audioCount);
    
    /* Copy per-source audio samples */
    MuxerAudioSample* perSourceCopies[MAX_AUDIO_SOURCES] = {0};
    int perSourceCounts[MAX_AUDIO_SOURCES] = {0};
    for (int i = 0; i < audio->perSourceCount; i++) {
        ReplayAudioTrackBuffer_CopySamplesForMuxing(&audio->perSource[i], &perSourceCopies[i], &perSourceCounts[i]);
    }
    
    /* Get video samples \u2014 videoOriginTs is the absolute (shared-t0) PTS of the
     * first kept video frame. Audio is aligned against this so all tracks
     * start at exactly the same wall-clock instant. */
    LONGLONG videoOriginTs = 0;

    LONGLONG maxDuration = (LONGLONG)state->saveMaxSeconds * MF_UNITS_PER_SECOND;
    if (!FrameBuffer_GetFramesForMuxing(&video->frameBuffer, maxDuration,
                                        &job->frames, &job->frameCount, &videoOriginTs)) {
        ReplayLog("  FrameBuffer_GetFramesForMuxing failed\n");
        FreeAudioSampleCopies(audioCopy, audioCount);
        for (int i = 0; i < audio->perSourceCount; i++) FreeAudioSampleCopies(perSourceCopies[i], perSourceCounts[i]);
        free(job);
        return NULL;
    }
    strncpy(job->path, state->savePath, MAX_PATH - 1);
    
    /* Build video config */
    MuxerConfig* videoConfig = &job->videoConfig;
    videoConfig->width = video->frameBuffer.width;
    videoConfig->height = video->frameBuffer.height;
    videoConfig->fps = video->frameBuffer.fps;
    videoConfig->quality = video->frameBuffer.quality;
    /* seqHeader/seqHeaderSize are write-once (set during StartCapture before any save
     * can fire); lock-free read here is safe. See FrameBuffer_SetSequenceHeader. */
    videoConfig->seqHeaderSize = video->frameBuffer.seqHeaderSize;
    memcpy(job->seqHeader, video->frameBuffer.seqHeader, videoConfig->seqHeaderSize);
    videoConfig->seqHeader = videoConfig->seqHeaderSize > 0 ? job->seqHeader : NULL;
    
    /* Align each audio track to the shared video window. */
    const BufferedFrame* lastFrame = &job->frames[job->frameCount - 1];
    LONGLONG videoDuration = lastFrame->timestamp + lastFrame->duration;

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
    
    SaveJob_AddTrack(job, &audio->mixed, audioCopy, audioCount);
    for (int i = 0; i < audio->perSourceCount; i++) {
        SaveJob_AddTrack(job, &audio->perSource[i], perSourceCopies[i], perSourceCounts[i]);
    }
    
    job->clipMs = (ULONGLONG)(videoDuration / 10000);
    return job;
}

/* Writes under a temporary name and renames once the file is closed, so a
 * clip under its final name is always complete. Leaves job->path naming the
 * file that holds the clip. */
static DWORD WINAPI SaveJob_WorkerProc(LPVOID param) {
    SaveJob* job = (SaveJob*)param;
    MuxerSample* samples = NULL;
    char partial[MAX_PATH];
    BOOL viaPartial;
    
    /* MP4Muxer_WriteFile needs COM and Media Foundation on the calling thread.
     * The thread's own MFStartup reference also keeps Media Foundation up if
     * WinMain shuts down while a stuck write outlives ReplayBuffer_Stop. */
    HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hrMf = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hrCom) || FAILED(hrMf)) {
        ReplayLog("Save worker: COM/MF init failed (0x%08X, 0x%08X)\n", hrCom, hrMf);
        goto cleanup;
    }

    viaPartial = Util_ClipInProgressPath(job->path, UTIL_CLIP_PARTIAL_SUFFIX,
                                         partial, sizeof(partial));
    if (!viaPartial) {
        ReplayLog("Save worker: no room for a temporary name, writing %s directly\n", job->path);
    }
    
    samples = (MuxerSample*)malloc((size_t)job->frameCount * sizeof(MuxerSample));
    if (!samples) goto cleanup;
    for (int i = 0; i < job->frameCount; i++) {
        samples[i].data = job->frames[i].payload->data;
        samples[i].size = job->frames[i].payload->size;
        samples[i].timestamp = job->frames[i].timestamp;
        samples[i].duration = job->frames[i].duration;
        samples[i].isKeyframe = job->frames[i].isKeyframe;
    }
    job->ok = MP4Muxer_WriteFile(viaPartial ? partial : job->path, samples, job->frameCount,
                                 &job->videoConfig, job->tracks, job->trackCount);
    if (!job->ok) {
        if (viaPartial) Util_ClipDiscardPartial(partial);
    } else if (viaPartial) {
        char used[MAX_PATH];
        if (Util_ClipPublish(partial, job->path, used, sizeof(used))) {
            if (strcmp(used, job->path) != 0) {
                ReplayLog("Save worker: %s was taken\n", job->path);
            }
            strncpy(job->path, used, MAX_PATH - 1);
        } else {
            ReplayLog("Save worker: could not rename %s (error %lu); the clip is complete and kept under that name\n",
                      partial, GetLastError());
            strncpy(job->path, partial, MAX_PATH - 1);
        }
        job->path[MAX_PATH - 1] = '\0';
    }
    
cleanup:
    ReplayLog("SAVE %s\n", job->ok ? "OK" : "FAILED");
    if (job->ok) ReplayLog("  Saved %s\n", job->path);
    SAFE_FREE(samples);
    SaveJob_ReleaseSamples(job);
    if (SUCCEEDED(hrMf)) MFShutdown();
    if (SUCCEEDED(hrCom)) CoUninitialize();
    return 0;
}

/* ============================================================================
 * CAPTURE THREAD
 * ============================================================================ */

static void BufferThread_Fail(ReplayBufferState* state, ReplayFailure why) {
    InterlockedExchange(&state->bufferReady, FALSE);
    LONG prev = InterlockedExchange(&state->state, REPLAY_STATE_ERROR);
    ReplayLog("Buffer thread failed: reason=%d prev=%ld\n", (int)why, prev);
    if (prev != REPLAY_STATE_STOPPING && state->uiNotifyWnd) {
        PostMessage(state->uiNotifyWnd, WM_REPLAY_BUFFER_FAILED, (WPARAM)why, 0);
    }
}

static BOOL BufferThread_InitCOM(ReplayBufferState* state, BOOL* outCoInitialized) {
    if (outCoInitialized) *outCoInitialized = FALSE;

    /* Initialize COM on this thread for WASAPI audio device access.
     * Track whether this call actually acquired an init reference so we only
     * call CoUninitialize() when paired with a successful init. Per MSDN,
     * RPC_E_CHANGED_MODE means the thread was already initialized by someone
     * else with a different concurrency model — we did NOT take a reference
     * and must NOT uninitialize. */
    HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hrCom) && hrCom != RPC_E_CHANGED_MODE) {
        ReplayLog("BufferThread: CoInitializeEx failed (0x%08X)\n", hrCom);
        BufferThread_Fail(state, REPLAY_FAIL_INTERNAL);
        return FALSE;
    }

    if (outCoInitialized) {
        *outCoInitialized = (hrCom == S_OK || hrCom == S_FALSE);
    }
    return TRUE;
}

static void BufferThread_UninitCOM(BOOL coInitialized) {
    if (coInitialized) CoUninitialize();
}

static void BufferThread_ResetPerRunState(void) {
    /* Reset internal state at start of each run to prevent stale state.
     * NOTE: We only zero the video state, not audio state.
     * The audio critical section was initialized in ReplayBuffer_Init
     * and CRITICAL_SECTION cannot be copied by value - it must remain in place. */
    ZeroMemory(&g_internal.video, sizeof(g_internal.video));
    /* Audio state (including its samples array) is cleaned up by ReplayBuffer_Start
     * before creating this thread, so we don't need to touch it here. */
}

static BOOL BufferThread_SetupCaptureRegion(ReplayBufferState* state, CaptureState* capture,
                                            RECT* outRect, int* outWidth, int* outHeight,
                                            int* outFps) {
    RECT rect = {0};

    if (!InitCaptureRegion(state, &rect)) {
        ReplayLog("InitCaptureRegion failed\n");
        BufferThread_Fail(state, REPLAY_FAIL_MONITOR);
        return FALSE;
    }

    int width = rect.right - rect.left;
    int height = rect.bottom - rect.top;

    ReplayLog("Raw monitor bounds: %dx%d (rect: %d,%d,%d,%d)\n",
              width, height, rect.left, rect.top, rect.right, rect.bottom);

    ApplyAspectRatioAdjustment(&rect, &width, &height);

    if (width <= 0 || height <= 0) {
        ReplayLog("Invalid capture size: %dx%d\n", width, height);
        BufferThread_Fail(state, REPLAY_FAIL_MONITOR);
        return FALSE;
    }

    if (!Capture_SetRegion(capture, rect)) {
        ReplayLog("Capture_SetRegion failed - cannot capture region %d,%d,%d,%d\n",
                  rect.left, rect.top, rect.right, rect.bottom);
        BufferThread_Fail(state, REPLAY_FAIL_MONITOR);
        return FALSE;
    }

    Capture_LogMonitorTopology(capture);

    /* Re-read actual dimensions from capture state - Capture_SetRegion may clamp
     * the rect to the DXGI output bounds and re-apply even-rounding. Using the
     * capture's actual dimensions guarantees zero resizing in the pipeline. */
    width = capture->captureWidth;
    height = capture->captureHeight;
    ReplayBuffer_SetRecordedRect(state, capture->captureRect);

    int fps = g_config.replayFPS;
    if (fps < MIN_FPS) fps = MIN_FPS;
    if (fps > MAX_FPS) fps = MAX_FPS;

    ReplayLog("Final capture params: %dx%d @ %d FPS, duration=%ds, quality=%d\n",
              width, height, fps, g_config.replayDuration, g_config.quality);

    if (outRect) *outRect = rect;
    if (outWidth) *outWidth = width;
    if (outHeight) *outHeight = height;
    if (outFps) *outFps = fps;
    return TRUE;
}

static BOOL BufferThread_StartVideoPipeline(ReplayBufferState* state, CaptureState* capture,
                                            ReplayVideoState* video, GPUConverter* gpuConverter,
                                            int width, int height, int fps) {
    if (!InitVideoPipeline(capture, video, gpuConverter, width, height, fps)) {
        BufferThread_Fail(state, REPLAY_FAIL_ENCODER);
        return FALSE;
    }
    return TRUE;
}

static void BufferThread_InitTimingAnchor(LARGE_INTEGER* perfFreq,
                                          LARGE_INTEGER* captureStartTime,
                                          LARGE_INTEGER* lastFrameTime) {
    QueryPerformanceFrequency(perfFreq);
    QueryPerformanceCounter(captureStartTime);
    *lastFrameTime = *captureStartTime;
}

static void BufferThread_ReportAudioInitFailureIfNeeded(ReplayBufferState* state,
                                                        BOOL audioActive,
                                                        AACEncoderError audioErr) {
    if (state->audioEnabled && !audioActive && audioErr != AAC_OK) {
        InterlockedExchange(&state->audioError, (LONG)audioErr);
        HWND notifyWnd = state->uiNotifyWnd;
        if (notifyWnd) {
            if (!PostMessage(notifyWnd, WM_AUDIO_INIT_COMPLETE, (WPARAM)audioErr, 0)) {
                ReplayLog("PostMessage(WM_AUDIO_INIT_COMPLETE) failed (GetLastError=%lu)\n", GetLastError());
            }
        }
    }
}

static void BufferThread_RunLoopHeartbeats(CaptureState* capture,
                                           int frameCount, int attemptCount,
                                           ULONGLONG* lastStaleCheckTick,
                                           int* lastStaleCheckFrames,
                                           int* lastStaleCheckAttempts,
                                           ULONGLONG staleCheckIntervalMs,
                                           ULONGLONG* lastCaptureStatsTick,
                                           ULONGLONG captureStatsIntervalMs) {
    Logger_Heartbeat(THREAD_BUFFER);

    /* Staleness check: loop iterating but frameCount frozen for 10s straight
     * means something silently broke (the buffer is going stale on disk). Done
     * here so it can't be skipped by any `continue` further down. */
    {
        ULONGLONG nowTick = GetTickCount64();
        if (*lastStaleCheckTick == 0) {
            *lastStaleCheckTick = nowTick;
            *lastStaleCheckFrames = frameCount;
            *lastStaleCheckAttempts = attemptCount;
        } else if (nowTick - *lastStaleCheckTick >= staleCheckIntervalMs) {
            int attemptsAdvanced = attemptCount - *lastStaleCheckAttempts;
            int framesAdvanced = frameCount - *lastStaleCheckFrames;
            if (framesAdvanced == 0 && attemptsAdvanced > 0) {
                ReplayLog("WARNING: Capture loop alive but produced 0 frames in %llums "
                          "(attemptCount=%d advancing, frameCount=%d stuck) "
                          "-- buffer going stale, autoclip will not fire\n",
                          nowTick - *lastStaleCheckTick, attemptCount, frameCount);
            }
            *lastStaleCheckTick = nowTick;
            *lastStaleCheckFrames = frameCount;
            *lastStaleCheckAttempts = attemptCount;
        }
    }

    /* Capture-stats heartbeat (debug-console-gated). Cheap when console
     * closed: one GetTickCount64 + one compare per iteration. */
    if (DebugConsole_IsOpen()) {
        ULONGLONG nowTick = GetTickCount64();
        if (*lastCaptureStatsTick == 0) {
            *lastCaptureStatsTick = nowTick;
        } else if (nowTick - *lastCaptureStatsTick >= captureStatsIntervalMs) {
            Capture_LogStatsHeartbeat(capture);
            *lastCaptureStatsTick = nowTick;
        }
    }
}

typedef enum BufferThreadEventResult {
    BUFFER_THREAD_EVENT_NONE = 0,
    BUFFER_THREAD_EVENT_STOP
} BufferThreadEventResult;

typedef enum BufferThreadFrameResult {
    BUFFER_THREAD_FRAME_CONTINUE = 0,
    BUFFER_THREAD_FRAME_BREAK
} BufferThreadFrameResult;

typedef struct BufferFrameTimingState {
    double frameIntervalMs;
    FrameTimingMode timingMode;
    LARGE_INTEGER lastFrameTime;
    LONGLONG lastSubmittedSlot;
    BOOL haveLastFrame;
    int dupFramesEmitted;
    int maxDupFramesPerIter;
} BufferFrameTimingState;

typedef struct BufferAutoClipState {
    KillFeedSampler* sampler;
    GameProfile* currentProfile;
    HWND lastForegroundHwnd;
    ULONGLONG lastForegroundPollMs;
    BOOL lastAutoClipEnabled;
} BufferAutoClipState;

static void BufferThread_InitFrameTiming(BufferFrameTimingState* timing,
                                         int fps,
                                         LARGE_INTEGER captureStartTime) {
    timing->frameIntervalMs = 1000.0 / (double)fps;
    timing->timingMode = g_config.frameTimingMode;
    timing->lastFrameTime = captureStartTime;
    timing->lastSubmittedSlot = -1;
    timing->haveLastFrame = FALSE;
    timing->dupFramesEmitted = 0;
    timing->maxDupFramesPerIter = 6;
}

static void BufferThread_SignalReadyIfNeeded(ReplayBufferState* state, LONG newCount) {
    if (newCount == MIN_FRAMES_FOR_SAVE) {
        InterlockedExchange(&state->bufferReady, TRUE);
        SetEvent(state->hReadyEvent);
        ReplayLog("Minimum frames captured (%d), ready for saves\n", MIN_FRAMES_FOR_SAVE);
    }
}

static BOOL BufferThread_PrepareFrameTiming(BufferFrameTimingState* timing,
                                            int fps,
                                            LARGE_INTEGER perfFreq,
                                            LARGE_INTEGER captureStartTime,
                                            LONGLONG* outCurrentSlot,
                                            UINT64* outNewFrameTimestamp) {
    LARGE_INTEGER currentTime = {0};
    QueryPerformanceCounter(&currentTime);
    double frameElapsedMs = (double)(currentTime.QuadPart - timing->lastFrameTime.QuadPart) * 1000.0 / perfFreq.QuadPart;

    if (frameElapsedMs < timing->frameIntervalMs) {
        return FALSE;
    }

    timing->lastFrameTime.QuadPart += (LONGLONG)(timing->frameIntervalMs * perfFreq.QuadPart / 1000.0);

    if ((currentTime.QuadPart - timing->lastFrameTime.QuadPart) * 1000.0 / perfFreq.QuadPart > timing->frameIntervalMs * 2) {
        timing->lastFrameTime = currentTime;
    }

    LONGLONG elapsedHns = Util_QpcDeltaToHns(currentTime, captureStartTime, perfFreq);
    LONGLONG currentSlot = (timing->timingMode == FRAME_TIMING_CFR)
        ? (LONGLONG)(((double)elapsedHns * fps + 5000000.0) / 10000000.0)
        : -1;
    UINT64 newFrameTimestamp = (timing->timingMode == FRAME_TIMING_CFR)
        ? (UINT64)((double)currentSlot * timing->frameIntervalMs * 10000.0)
        : (UINT64)elapsedHns;

    if (outCurrentSlot) *outCurrentSlot = currentSlot;
    if (outNewFrameTimestamp) *outNewFrameTimestamp = newFrameTimestamp;
    return TRUE;
}

static void BufferThread_EmitCfrDuplicates(ReplayBufferState* state,
                                           ReplayVideoState* video,
                                           GPUConverter* gpuConverter,
                                           BufferFrameTimingState* timing,
                                           LONGLONG currentSlot,
                                           int* frameCount) {
    if (timing->timingMode != FRAME_TIMING_CFR || !timing->haveLastFrame ||
        !video->encoder || !gpuConverter->outputTexture ||
        currentSlot <= timing->lastSubmittedSlot + 1) {
        return;
    }

    LONGLONG gapStart = timing->lastSubmittedSlot + 1;
    LONGLONG gapEnd = currentSlot - 1;
    int dupsThisIter = 0;
    for (LONGLONG s = gapStart; s <= gapEnd && dupsThisIter < timing->maxDupFramesPerIter; s++) {
        UINT64 dupTs = (UINT64)((double)s * timing->frameIntervalMs * 10000.0);
        int dupResult = NVENCEncoder_SubmitTexture(video->encoder,
                                                   gpuConverter->outputTexture,
                                                   dupTs);
        if (dupResult != 1) break;
        (*frameCount)++;
        timing->dupFramesEmitted++;
        dupsThisIter++;
        timing->lastSubmittedSlot = s;
        LONG newCount = InterlockedIncrement(&state->framesCaptured);
        BufferThread_SignalReadyIfNeeded(state, newCount);
    }
}

static void BufferThread_InitAutoClipState(BufferAutoClipState* autoClip, ReplayBufferState* state) {
    ZeroMemory(autoClip, sizeof(*autoClip));
    state->killFeedSampler = NULL;
}

static void BufferThread_ShutdownAutoClipState(BufferAutoClipState* autoClip, ReplayBufferState* state) {
    KillFeedSampler_Shutdown(autoClip->sampler);
    autoClip->sampler = NULL;
    state->killFeedSampler = NULL;
}

static void BufferThread_UpdateAutoClipSampler(ReplayBufferState* state,
                                               CaptureState* capture,
                                               BufferAutoClipState* autoClip) {
    if (g_config.autoClipEnabled) {
        ULONGLONG nowMs = GetTickCount64();
        BOOL justEnabled = !autoClip->lastAutoClipEnabled;
        autoClip->lastAutoClipEnabled = TRUE;
        if (justEnabled || nowMs - autoClip->lastForegroundPollMs >= 500) {
            autoClip->lastForegroundPollMs = nowMs;
            BOOL fgChanged = GameProfile_ForegroundChanged(&autoClip->lastForegroundHwnd);
            if (fgChanged || justEnabled) {
                GameProfile* matched = GameProfile_GetForegroundMatch();
                if (matched != autoClip->currentProfile) {
                    if (autoClip->sampler) {
                        KillFeedSampler_Shutdown(autoClip->sampler);
                        autoClip->sampler = NULL;
                        state->killFeedSampler = NULL;
                        ReplayLog("Auto-clip sampler shut down (was bound to '%s')\n",
                                  autoClip->currentProfile ? autoClip->currentProfile->id : "<none>");
                    }
                    autoClip->currentProfile = matched;
                    if (matched && matched->hasDetection && matched->userEnabled) {
                        autoClip->sampler = KillFeedSampler_Init(matched, capture,
                                                                 state->autoClipWnd);
                        if (autoClip->sampler) {
                            state->killFeedSampler = autoClip->sampler;
                            ReplayLog("Auto-clip sampler initialized for '%s' (foreground match, re-attach OK)\n",
                                      matched->id);

                            HWND fgWnd = GetForegroundWindow();
                            if (fgWnd) {
                                RECT wr;
                                if (GetWindowRect(fgWnd, &wr) && !IsRectEmpty(&wr)) {
                                    POINT center = { (wr.left + wr.right) / 2,
                                                      (wr.top + wr.bottom) / 2 };
                                    if (!PtInRect(&capture->outputDesc.DesktopCoordinates, center)) {
                                        ReplayLog("WARNING: '%s' is on monitor at (%ld,%ld) but replay buffer "
                                                  "is capturing %ls -- detection AND saved clips "
                                                  "will be WRONG. Update Settings > Video > Replay monitor.\n",
                                                  matched->id, center.x, center.y,
                                                  capture->outputDesc.DeviceName);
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
        autoClip->lastAutoClipEnabled = FALSE;
        if (autoClip->sampler) {
            KillFeedSampler_Shutdown(autoClip->sampler);
            autoClip->sampler = NULL;
            state->killFeedSampler = NULL;
            autoClip->currentProfile = NULL;
        }
    }
}

static void BufferThread_FeedAutoClipSampler(CaptureState* capture,
                                             BufferAutoClipState* autoClip,
                                             ID3D11Texture2D* bgraTexture) {
    if (autoClip->sampler &&
        Capture_GetMsSinceLastFreshFrame(capture) <= CAPTURE_STALENESS_THRESHOLD_MS) {
        KillFeedSampler_FeedFrame(autoClip->sampler, capture, bgraTexture);
    }
}

/* Every accepted save request ends here, with the job that wrote the clip or
 * NULL when nothing was saved. The UI clears its in-flight flag only on the
 * posted message, so a request that skips it blocks all later saves. */
static void BufferThread_CompleteSave(ReplayBufferState* state, const SaveJob* job) {
    BOOL saveOk = job && job->ok;
    ReplaySaveResult* result = NULL;
    if (saveOk) {
        result = (ReplaySaveResult*)malloc(sizeof(*result));
        if (result) {
            result->clipMs = job->clipMs;
            memcpy(result->path, job->path, sizeof(result->path));
        }
    }
    InterlockedExchange(&state->saveSuccess, saveOk);

    /* Snapshot notification target before signaling/clearing so a fast
     * second SaveAsync cannot race the read against its own write.
     * SaveAsync gates new requests on savePending until we clear it below. */
    HWND notifyWnd = state->notifyWindow;
    UINT notifyMsg = state->notifyMessage;
    state->notifyWindow = NULL;
    state->notifyMessage = 0;

    SetEvent(state->hSaveCompleteEvent);

    if (notifyWnd && notifyMsg &&
        PostMessage(notifyWnd, notifyMsg, (WPARAM)saveOk, (LPARAM)result)) {
        ReplayLog("Posted save completion to hwnd=%p msg=%u success=%d\n",
                  (void*)notifyWnd, notifyMsg, saveOk);
    } else {
        free(result);
    }

    InterlockedExchange(&state->savePending, 0);
}

/* Returns the job now being written, or NULL after completing the request as failed */
static SaveJob* BufferThread_StartSave(ReplayBufferState* state, ReplayVideoState* video,
                                       ReplayAudioState* audio) {
    SaveJob* job = SaveJob_Create(state, video, audio);
    if (job) {
        job->worker = CreateThread(NULL, 0, SaveJob_WorkerProc, job, 0, NULL);
        if (job->worker) return job;
        ReplayLog("  CreateThread(save worker) failed (GetLastError=%lu)\n", GetLastError());
        SaveJob_ReleaseSamples(job);
        free(job);
    }
    BufferThread_CompleteSave(state, NULL);
    return NULL;
}

/* Call once the job's worker has exited, which is after its file was closed */
static void BufferThread_FinishSave(ReplayBufferState* state, SaveJob* job) {
    LWSR_ASSERT(WaitForSingleObject(job->worker, 0) == WAIT_OBJECT_0);
    BufferThread_CompleteSave(state, job);
    SAFE_CLOSE_HANDLE(job->worker);
    free(job);
}

static BOOL BufferThread_HandleAccessLost(ReplayBufferState* state,
                                          CaptureState* capture,
                                          HANDLE* waitHandles,
                                          int* captureNullCount) {
    ReplayLog("DXGI access lost detected - reinitializing duplication...\n");

    DWORD stabilizeWait = WaitForMultipleObjects(2, waitHandles, FALSE, 500);
    if (stabilizeWait == WAIT_OBJECT_0) {
        ReplayLog("Stop event during reinit wait\n");
        return TRUE;
    }
    if (stabilizeWait == WAIT_OBJECT_0 + 1) {
        ReplayLog("Save requested during reinit - rejecting (access lost)\n");
        BufferThread_CompleteSave(state, NULL);
    }

    if (Capture_ReinitDuplication(capture)) {
        ReplayBuffer_SetRecordedRect(state, capture->captureRect);
        ReplayLog("Duplication reinitialized successfully\n");
        *captureNullCount = 0;
    } else {
        ReplayLog("WARNING: Failed to reinit duplication, will retry...\n");
        WaitForMultipleObjects(2, waitHandles, FALSE, 1000);
    }

    return FALSE;
}

static BufferThreadFrameResult BufferThread_CaptureConvertSubmitFrame(
    ReplayBufferState* state,
    CaptureState* capture,
    ReplayVideoState* video,
    GPUConverter* gpuConverter,
    BufferAutoClipState* autoClip,
    BufferFrameTimingState* frameTiming,
    HANDLE* waitHandles,
    LARGE_INTEGER perfFreq,
    UINT64 newFrameTimestamp,
    LONGLONG currentSlot,
    int* frameCount,
    int* captureNullCount,
    int* convertNullCount,
    int* encodeFailCount,
    double* totalCaptureMs,
    double* totalConvertMs,
    double* totalSubmitMs,
    int* timingCount) {
    LARGE_INTEGER t1, t2, t3, t4;

    if (!gpuConverter->initialized || !video->encoder) {
        return BUFFER_THREAD_FRAME_CONTINUE;
    }

    QueryPerformanceCounter(&t1);
    ID3D11Texture2D* bgraTexture = Capture_GetFrameTexture(capture, NULL);
    QueryPerformanceCounter(&t2);

    if (bgraTexture) {
        BufferThread_UpdateAutoClipSampler(state, capture, autoClip);
        BufferThread_FeedAutoClipSampler(capture, autoClip, bgraTexture);

        ID3D11Texture2D* nv12Texture = GPUConverter_Convert(gpuConverter, bgraTexture);
        QueryPerformanceCounter(&t3);

        if (nv12Texture) {
            int submitResult = NVENCEncoder_SubmitTexture(video->encoder, nv12Texture, newFrameTimestamp);
            QueryPerformanceCounter(&t4);

            if (submitResult == 1) {
                (*frameCount)++;
                *encodeFailCount = 0;
                frameTiming->haveLastFrame = TRUE;
                if (frameTiming->timingMode == FRAME_TIMING_CFR) {
                    frameTiming->lastSubmittedSlot = currentSlot;
                }

                LONG newCount = InterlockedIncrement(&state->framesCaptured);
                BufferThread_SignalReadyIfNeeded(state, newCount);

                *totalCaptureMs += (double)(t2.QuadPart - t1.QuadPart) * 1000.0 / perfFreq.QuadPart;
                *totalConvertMs += (double)(t3.QuadPart - t2.QuadPart) * 1000.0 / perfFreq.QuadPart;
                *totalSubmitMs += (double)(t4.QuadPart - t3.QuadPart) * 1000.0 / perfFreq.QuadPart;
                (*timingCount)++;
            } else if (++(*encodeFailCount) >= ENCODE_FAIL_LIMIT) {
                ReplayLog("NVENC failed %d consecutive submits - stopping replay buffer\n", *encodeFailCount);
                BufferThread_Fail(state, REPLAY_FAIL_ENCODER);
                return BUFFER_THREAD_FRAME_BREAK;
            }
        } else {
            (*convertNullCount)++;
        }
    } else {
        (*captureNullCount)++;

        if (capture->accessLost) {
            if (BufferThread_HandleAccessLost(state, capture, waitHandles, captureNullCount)) {
                return BUFFER_THREAD_FRAME_BREAK;
            }
        }
    }

    return BUFFER_THREAD_FRAME_CONTINUE;
}

static void BufferThread_LogFrameStatus(ReplayVideoState* video,
                                        BufferFrameTimingState* frameTiming,
                                        LARGE_INTEGER captureStartTime,
                                        LARGE_INTEGER perfFreq,
                                        int fps,
                                        int attemptCount,
                                        int frameCount,
                                        int captureNullCount,
                                        int convertNullCount,
                                        int encodeFailCount,
                                        double totalCaptureMs,
                                        double totalConvertMs,
                                        double totalSubmitMs,
                                        int timingCount,
                                        int* lastLogFrame) {
    if (attemptCount == 60 && frameCount == 0) {
        ReplayLog("WARNING: First 60 capture attempts all failed! Check capture source.\n");
        ReplayLog("  capture=%d, convert=%d, consecutive encode=%d\n",
                  captureNullCount, convertNullCount, encodeFailCount);
    }

    if (attemptCount % (fps * 10) == 0 && attemptCount > 0) {
        if (timingCount > 0) {
            ReplayLog("Pipeline timing (avg): capture=%.2fms, convert=%.2fms, submit=%.2fms, total=%.2fms\n",
                      totalCaptureMs / timingCount, totalConvertMs / timingCount,
                      totalSubmitMs / timingCount,
                      (totalCaptureMs + totalConvertMs + totalSubmitMs) / timingCount);
        }
        if (captureNullCount + convertNullCount + encodeFailCount > 0) {
            ReplayLog("Frame stats: attempts=%d, success=%d, failures: capture=%d, convert=%d, consecutive encode=%d\n",
                      attemptCount, frameCount, captureNullCount, convertNullCount, encodeFailCount);
        }
    }

    if (frameCount - *lastLogFrame >= fps * 5) {
        LARGE_INTEGER nowTime = {0};
        QueryPerformanceCounter(&nowTime);
        double logElapsedSec = (double)(nowTime.QuadPart - captureStartTime.QuadPart) / perfFreq.QuadPart;
        double actualFPS = frameCount / logElapsedSec;
        double attemptFPS = attemptCount / logElapsedSec;

        int currentQP = NVENCEncoder_GetQP(video->encoder);

        UINT32 lastFrameSize = 0, minFrameSize = 0, maxFrameSize = 0, avgFrameSize = 0;
        NVENCEncoder_GetFrameSizeStats(video->encoder, &lastFrameSize, &minFrameSize, &maxFrameSize, &avgFrameSize);

        double duration = FrameBuffer_GetDuration(&video->frameBuffer);
        int bufCount = FrameBuffer_GetCount(&video->frameBuffer);
        size_t memMB = FrameBuffer_GetMemoryUsage(&video->frameBuffer) / (1024 * 1024);
        size_t memKB = FrameBuffer_GetMemoryUsage(&video->frameBuffer) / 1024;
        int avgKBPerFrame = bufCount > 0 ? (int)(memKB / bufCount) : 0;
        ReplayLog("Status: %d/%d frames in %.1fs (encode=%.1f fps, attempt=%.1f fps, target=%d fps, dups=%d), buffer=%.1fs (%d samples, %zu MB, %d KB/frame, QP=%d)\n",
                  frameCount, attemptCount, logElapsedSec, actualFPS, attemptFPS, fps, frameTiming->dupFramesEmitted, duration, bufCount, memMB, avgKBPerFrame, currentQP);

        LeakTracker_LogStatus();
        ReplayLog("  Frame sizes: last=%u, min=%u, max=%u, avg=%u bytes\n",
                  lastFrameSize, minFrameSize, maxFrameSize, avgFrameSize);

        if (captureNullCount + convertNullCount + encodeFailCount > 0) {
            ReplayLog("  Failures: capture=%d, convert=%d, consecutive encode=%d\n",
                      captureNullCount, convertNullCount, encodeFailCount);
        }

        *lastLogFrame = frameCount;
    }
}

static void BufferThread_CleanupRun(ReplayBufferState* state,
                                    SaveJob* save,
                                    BufferAutoClipState* autoClip,
                                    ReplayAudioState* audio,
                                    BOOL audioActive,
                                    ReplayVideoState* video,
                                    GPUConverter* gpuConverter,
                                    BOOL timerPeriodActive,
                                    BOOL coInitialized) {
    ReplayLog("Shutting down (state=%d)...\n", InterlockedCompareExchange(&state->state, 0, 0));

    if (timerPeriodActive) {
        timeEndPeriod(1);
    }

    BufferThread_ShutdownAutoClipState(autoClip, state);
    if (audioActive) {
        ShutdownAudioPipeline(audio);
    }
    ShutdownVideoPipeline(video, gpuConverter);

    /* After the teardown: if Stop gives up on this thread, it drops the encoder
     * pointer, so a save still writing must not keep NVENC open. */
    if (save) {
        ReplayLog("Waiting for the save in flight to finish\n");
        WaitForSingleObject(save->worker, INFINITE);
        BufferThread_FinishSave(state, save);
    }

    BufferThread_UninitCOM(coInitialized);
    ReplayLog("BufferThread exit\n");
}

static BufferThreadEventResult BufferThread_HandleLoopEvents(ReplayBufferState* state,
                                                             ReplayVideoState* video,
                                                             ReplayAudioState* audio,
                                                             SaveJob** save,
                                                             HANDLE* waitHandles,
                                                             LARGE_INTEGER captureStartTime,
                                                             LARGE_INTEGER perfFreq,
                                                             int frameCount,
                                                             int fps) {
    HANDLE handles[3] = { waitHandles[0], waitHandles[1], *save ? (*save)->worker : NULL };
    DWORD waitResult = WaitForMultipleObjects(*save ? 3 : 2, handles, FALSE, 1);

    if (waitResult == WAIT_OBJECT_0) {
        ReplayLog("Stop event received\n");
        return BUFFER_THREAD_EVENT_STOP;
    }

    if (waitResult == WAIT_OBJECT_0 + 1) {
        double duration = FrameBuffer_GetDuration(&video->frameBuffer);
        int count = FrameBuffer_GetCount(&video->frameBuffer);

        LARGE_INTEGER nowTime = {0};
        QueryPerformanceCounter(&nowTime);
        double realElapsedSec = (double)(nowTime.QuadPart - captureStartTime.QuadPart) / perfFreq.QuadPart;
        double actualFPS = (realElapsedSec > 0) ? frameCount / realElapsedSec : 0;

        int audioSampleSnapshot = 0;
        EnterCriticalSection(&audio->mixed.lock);
        audioSampleSnapshot = audio->mixed.sampleCount;
        LeaveCriticalSection(&audio->mixed.lock);

        ReplayLog("SAVE REQUEST: %d video samples (%.2fs), %d audio samples, after %.2fs real time\n",
                  count, duration, audioSampleSnapshot, realElapsedSec);
        ReplayLog("  Actual capture rate: %.2f fps (target: %d fps)\n", actualFPS, fps);
        ReplayLog("  Output path: %s\n", state->savePath);

        LARGE_INTEGER handoffStart, handoffEnd;
        QueryPerformanceCounter(&handoffStart);
        *save = BufferThread_StartSave(state, video, audio);
        QueryPerformanceCounter(&handoffEnd);
        ReplayLog("  Save request took %.2f ms of the buffer thread\n",
                  (double)(handoffEnd.QuadPart - handoffStart.QuadPart) * 1000.0 / perfFreq.QuadPart);
    } else if (waitResult == WAIT_OBJECT_0 + 2) {
        BufferThread_FinishSave(state, *save);
        *save = NULL;
    }

    return BUFFER_THREAD_EVENT_NONE;
}

static void BufferThread_PollAndFeedAudio(ReplayAudioState* audio, BOOL audioActive) {
    if (!audioActive || !audio->capture || !audio->mixed.encoder) return;

    BYTE audioPcmBuf[8192];
    LONGLONG audioTs = 0;
    int audioBytes = AudioCapture_Read(audio->capture, audioPcmBuf, sizeof(audioPcmBuf), &audioTs);
    if (audioBytes > 0) {
        AACEncoder_Feed(audio->mixed.encoder, audioPcmBuf, audioBytes, audioTs);
    }

    for (int si = 0; si < audio->perSourceCount; si++) {
        if (!audio->perSource[si].encoder) continue;
        BYTE srcPcmBuf[8192];
        LONGLONG srcTs = 0;
        int srcBytes = AudioCapture_ReadSource(audio->capture, si, srcPcmBuf, sizeof(srcPcmBuf), &srcTs);
        if (srcBytes > 0) {
            AACEncoder_Feed(audio->perSource[si].encoder, srcPcmBuf, srcBytes, srcTs);
        }
    }
}

static DWORD WINAPI BufferThreadProc(LPVOID param) {
    ReplayBufferState* state = (ReplayBufferState*)param;
    if (!state) return 1;

    BOOL coInitialized = FALSE;
    if (!BufferThread_InitCOM(state, &coInitialized)) {
        return 1;
    }

    ReplayBuffer_ClearRecordedRect(state);
    BufferThread_ResetPerRunState();

    ReplayLog("BufferThread started (ShadowPlay RAM mode)\n");

    ReplayLog("Config: replayEnabled=%d, duration=%d, captureSource=%d, monitorIndex=%d\n",
              g_config.replayEnabled, g_config.replayDuration,
              g_config.replayCaptureSource, g_config.replayMonitorIndex);

    ReplayLog("Config: replayFPS=%d, replayAspectRatio=%d, quality=%d\n",
              g_config.replayFPS, g_config.replayAspectRatio, g_config.quality);

    CaptureState* capture = &g_capture;
    RECT rect = {0};
    int width = 0;
    int height = 0;
    int fps = 0;
    if (!BufferThread_SetupCaptureRegion(state, capture, &rect, &width, &height, &fps)) {
        BufferThread_UninitCOM(coInitialized);
        return 1;
    }
    
    /* Initialize video encoding pipeline */
    GPUConverter gpuConverter = {0};
    ReplayVideoState* video = &g_internal.video;
    
    if (!BufferThread_StartVideoPipeline(state, capture, video, &gpuConverter, width, height, fps)) {
        BufferThread_UninitCOM(coInitialized);
        return 1;
    }
    
    /* Shared wall-clock anchor: audio and video MUST share this QPC value or
     * every save will be misaligned at the front edge (audio appears early /
     * video appears delayed). See AlignAudioToVideoWindow. Captured here \u2014
     * before audio init \u2014 so AudioCapture_StartAt receives the same t0 the
     * capture loop will use for video PTS. */
    LARGE_INTEGER perfFreq, lastFrameTime, captureStartTime;
    BufferThread_InitTimingAnchor(&perfFreq, &captureStartTime, &lastFrameTime);

    /* Initialize audio capture if enabled */
    ReplayAudioState* audio = &g_internal.audio;
    AACEncoderError audioErr = AAC_OK;
    BOOL audioActive = InitAudioPipeline(state, audio, captureStartTime, &audioErr);
    
    /* Kill feed sampler lifecycle — bound to whichever GameProfile matches
     * the current foreground window. Created/destroyed inside the capture
     * loop based on GetForegroundWindow polling (cheap; only does real
     * lookup work when HWND actually changes). */
    BufferAutoClipState autoClip;
    BufferThread_InitAutoClipState(&autoClip, state);
    
    BufferThread_ReportAudioInitFailureIfNeeded(state, audioActive, audioErr);
    
    BufferFrameTimingState frameTiming;
    BufferThread_InitFrameTiming(&frameTiming, fps, captureStartTime);
    ReplayLog("Frame interval: %.4f ms (target fps=%d, timing=%s)\n",
              frameTiming.frameIntervalMs, fps,
              frameTiming.timingMode == FRAME_TIMING_VFR ? "vfr" : "cfr");

    // Request high-resolution timer (1ms precision)
    BOOL timerPeriodActive = FALSE;
    timeBeginPeriod(1);
    timerPeriodActive = TRUE;
    
    int frameCount = 0;
    int lastLogFrame = 0;

    // Diagnostic counters (reset each run)
    int attemptCount = 0;
    int captureNullCount = 0;
    int convertNullCount = 0;
    int encodeFailCount = 0;  // Consecutive; reset on each successful submit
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
    SaveJob* save = NULL;
    
    while (InterlockedCompareExchange(&state->state, 0, 0) == REPLAY_STATE_CAPTURING) {
        BufferThread_RunLoopHeartbeats(capture, frameCount, attemptCount,
                                       &lastStaleCheckTick,
                                       &lastStaleCheckFrames,
                                       &lastStaleCheckAttempts,
                                       STALE_CHECK_INTERVAL_MS,
                                       &lastCaptureStatsTick,
                                       CAPTURE_STATS_INTERVAL_MS);

        BufferThreadEventResult eventResult = BufferThread_HandleLoopEvents(state, video, audio, &save,
                                                                            waitHandles,
                                                                            captureStartTime,
                                                                            perfFreq,
                                                                            frameCount,
                                                                            fps);
        if (eventResult == BUFFER_THREAD_EVENT_STOP) {
            break;
        }
        
        /* === AUDIO CAPTURE === */
        BufferThread_PollAndFeedAudio(audio, audioActive);
        
        /* === FRAME CAPTURE (GPU PATH) === */
        LONGLONG currentSlot = -1;
        UINT64 newFrameTimestamp = 0;
        if (BufferThread_PrepareFrameTiming(&frameTiming, fps, perfFreq, captureStartTime,
                                            &currentSlot, &newFrameTimestamp)) {
            attemptCount++;

            BufferThread_EmitCfrDuplicates(state, video, &gpuConverter, &frameTiming,
                                           currentSlot, &frameCount);

            /* In CFR mode, skip if this slot was already filled by a dup or
             * the loop is firing faster than the slot rate. */
            if (frameTiming.timingMode == FRAME_TIMING_CFR &&
                currentSlot <= frameTiming.lastSubmittedSlot) {
                continue;
            }

            BufferThreadFrameResult frameResult = BufferThread_CaptureConvertSubmitFrame(
                state, capture, video, &gpuConverter, &autoClip, &frameTiming,
                waitHandles, perfFreq, newFrameTimestamp, currentSlot,
                &frameCount, &captureNullCount, &convertNullCount, &encodeFailCount,
                &totalCaptureMs, &totalConvertMs, &totalSubmitMs, &timingCount);
            if (frameResult == BUFFER_THREAD_FRAME_BREAK) {
                break;
            }
            
            BufferThread_LogFrameStatus(video, &frameTiming, captureStartTime, perfFreq,
                                        fps, attemptCount, frameCount,
                                        captureNullCount, convertNullCount, encodeFailCount,
                                        totalCaptureMs, totalConvertMs, totalSubmitMs,
                                        timingCount, &lastLogFrame);
        }
        /* No Sleep() needed - WaitForMultipleObjects provides timing */
    }
    
    /* A request accepted just before the stop still gets its clip */
    if (!save && WaitForSingleObject(state->hSaveRequestEvent, 0) == WAIT_OBJECT_0) {
        ReplayLog("Save requested as the loop stopped, saving before shutdown\n");
        save = BufferThread_StartSave(state, video, audio);
    }
    
    BufferThread_CleanupRun(state, save, &autoClip, audio, audioActive, video, &gpuConverter,
                            timerPeriodActive, coInitialized);
    return 0;
}
