/*
 * replay_buffer.h - Orchestrates capture→encode→buffer→save pipeline (replay mode)
 *
 * USES: nvenc_encoder, gpu_converter, frame_buffer, mp4_muxer (batch)
 *
 * Continuously captures to RAM ring buffer; saves last N seconds on demand.
 * State machine with event-based synchronization for thread safety.
 */

#ifndef REPLAY_BUFFER_H
#define REPLAY_BUFFER_H

#include <windows.h>
#include "config.h"
#include "constants.h"    // For MAX_AUDIO_SAMPLES
#include "markers.h"
#include "aac_encoder.h"  // For AACEncoderError
#include "clip_request.h"

// Minimum frames required before save is allowed (1 second worth)
#define MIN_FRAMES_FOR_SAVE 30

// Replay buffer lifecycle states
typedef enum {
    REPLAY_STATE_UNINITIALIZED,
    REPLAY_STATE_STARTING,      // Thread created, initializing components
    REPLAY_STATE_CAPTURING,     // Actively capturing frames, ready for saves
    REPLAY_STATE_STOPPING,      // Shutdown requested
    REPLAY_STATE_ERROR          // Fatal error occurred
} ReplayStateEnum;

// Why the buffer thread stopped without a Stop request (WM_REPLAY_BUFFER_FAILED wParam)
typedef enum {
    REPLAY_FAIL_MONITOR = 1,
    REPLAY_FAIL_ENCODER,
    REPLAY_FAIL_INTERNAL
} ReplayFailure;

typedef struct {
    BOOL enabled;
    int durationSeconds;
    CaptureMode captureSource;
    int monitorIndex;
    
    // State machine (use InterlockedExchange to modify)
    volatile LONG state;        // ReplayStateEnum
    volatile LONG framesCaptured; // Frames successfully encoded
    
    // Thread management
    HANDLE bufferThread;
    
    // Event-based synchronization (proper cross-thread coordination)
    HANDLE hReadyEvent;         // Signaled when capture loop is running and has frames
    HANDLE hStopEvent;          // Signaled to request shutdown

    // Every clip from its trigger until its file is closed. clipLock guards
    // clips and is a leaf lock: no other lock is taken while it is held.
    CRITICAL_SECTION clipLock;
    ClipQueue clips;

    // Legacy compatibility
    BOOL isBuffering;
    volatile LONG bufferReady;  // BOOL stored as LONG for Interlocked ops

    // Audio state
    BOOL audioEnabled;
    char audioSource1[256];
    char audioSource2[256];
    char audioSource3[256];
    int audioVolume1;
    int audioVolume2;
    int audioVolume3;
    volatile LONG audioError;  // AACEncoderError if audio init failed
    
    // Markers
    MarkerList markers;
    
    // Auto-clip: window to receive kill detector messages (WM_AUTOCLIP_*)
    HWND autoClipWnd;

    // Receives WM_AUDIO_INIT_COMPLETE and WM_REPLAY_BUFFER_FAILED
    HWND uiNotifyWnd;
    
    // Kill feed sampler instance (created by buffer thread)
    void* killFeedSampler;  /* KillFeedSampler* — opaque to avoid header dependency */

    volatile LONG recordedLeft;
    volatile LONG recordedTop;
    volatile LONG recordedRight;
    volatile LONG recordedBottom;
    volatile LONG recordedRectSeq;
} ReplayBufferState;

BOOL ReplayBuffer_Init(ReplayBufferState* state);
void ReplayBuffer_Shutdown(ReplayBufferState* state);
BOOL ReplayBuffer_Start(ReplayBufferState* state, AppConfig* config);
BOOL ReplayBuffer_Stop(ReplayBufferState* state);

/* Returns TRUE while the buffer thread holds NVENC / capture resources
 * (STARTING, CAPTURING, or STOPPING). Used by Recording_Start to enforce
 * the "never start recording while replay buffer is running" rule and
 * avoid the documented deadlock on shared NVENC state. Thread-safe. */
BOOL ReplayBuffer_IsActive(const ReplayBufferState* state);

/* Why ReplayBuffer_Trigger refused a trigger, or ACCEPTED when it took it. */
typedef enum {
    REPLAY_SAVE_ACCEPTED = 0,
    REPLAY_SAVE_NOT_BUFFERING,
    REPLAY_SAVE_NOT_READY,
    REPLAY_SAVE_ALREADY_WRITING,
    REPLAY_SAVE_STALE,
    REPLAY_SAVE_BUFFER_FAILED
} ReplaySaveStatus;

/* One trigger of a clip; returns at once. Readiness and fresh capture are
 * checked here and not again when the clip is due. Once this returns
 * ACCEPTED the buffer thread owns the clip: it takes the snapshot when the
 * clip is due, or when the buffer stops, and posts target->notifyMsg to
 * target->notifyWnd when the file is closed or the write failed. join and
 * msLeft say whether it joined a waiting clip and how long until it is due. */
ReplaySaveStatus ReplayBuffer_Trigger(ReplayBufferState* state, ClipTrigger kind,
                                      int beforeSec, int afterSec, const ClipTarget* target,
                                      ClipJoin* join, ULONGLONG* msLeft);

/* lParam of a successful save's completion message, or NULL if it could not be
 * allocated. path names the file that holds the clip; endMs is the
 * GetTickCount64 of its snapshot, about its last frame. The receiver frees it. */
typedef struct ReplaySaveResult {
    ULONGLONG clipMs;
    ULONGLONG endMs;
    char path[MAX_PATH];
} ReplaySaveResult;

int ReplayBuffer_EstimateRAMUsage(int durationSeconds, int width, int height, int fps, QualityPreset quality);

void ReplayBuffer_SetRecordedRect(ReplayBufferState* state, RECT rect);
void ReplayBuffer_ClearRecordedRect(ReplayBufferState* state);
BOOL ReplayBuffer_CopyRecordedRect(ReplayBufferState* state, RECT* out);
#endif
