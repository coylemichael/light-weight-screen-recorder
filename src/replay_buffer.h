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
    HANDLE hSaveRequestEvent;   // Signaled by UI to request save
    HANDLE hSaveCompleteEvent;  // Signaled by buffer thread when save done
    HANDLE hStopEvent;          // Signaled to request shutdown
    
    // Save parameters (protected by hSaveRequestEvent sequencing)
    char savePath[MAX_PATH];
    int saveMaxSeconds;         // Clip length; 0 = the whole buffer
    volatile LONG saveSuccess;  // Result of last save (BOOL stored as LONG for Interlocked ops)
    volatile LONG savePending;  // CAS guard: 1 while a save is queued/in-flight, 0 otherwise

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
    
    // Async save completion notification
    HWND notifyWindow;          // Window to receive WM_REPLAY_SAVE_COMPLETE
    UINT notifyMessage;         // Custom message ID (WM_USER + N)
    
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

/* Why ReplayBuffer_SaveAsync did not start a save, or STARTED when it did. */
typedef enum {
    REPLAY_SAVE_STARTED = 0,
    REPLAY_SAVE_NOT_BUFFERING,
    REPLAY_SAVE_NOT_READY,
    REPLAY_SAVE_ALREADY_WRITING,
    REPLAY_SAVE_STALE,
    REPLAY_SAVE_BUFFER_FAILED
} ReplaySaveStatus;

/* REPLAY_SAVE_STARTED when the buffer can take a save now: it is buffering,
 * capturing and holds enough frames. Otherwise why it cannot. */
ReplaySaveStatus ReplayBuffer_SaveReadiness(ReplayBufferState* state);

/* Returns immediately. Posts notifyMessage when a started save finishes.
 * maxSeconds is the clip length; 0 saves the whole buffer. */
ReplaySaveStatus ReplayBuffer_SaveAsync(ReplayBufferState* state, const char* outputPath, int maxSeconds,
                                        HWND notifyWindow, UINT notifyMessage);

/* lParam of a successful save's completion message, or NULL if it could not be
 * allocated. path names the file that holds the clip. The receiver frees it. */
typedef struct ReplaySaveResult {
    ULONGLONG clipMs;
    char path[MAX_PATH];
} ReplaySaveResult;

int ReplayBuffer_EstimateRAMUsage(int durationSeconds, int width, int height, int fps, QualityPreset quality);

void ReplayBuffer_SetRecordedRect(ReplayBufferState* state, RECT rect);
void ReplayBuffer_ClearRecordedRect(ReplayBufferState* state);
BOOL ReplayBuffer_CopyRecordedRect(ReplayBufferState* state, RECT* out);
#endif
