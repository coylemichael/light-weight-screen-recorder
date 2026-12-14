/*
 * frame_buffer.c - Circular Frame Buffer for Replay
 * 
 * USED BY: replay_buffer.c ONLY
 * 
 * Thread-safe circular buffer storing encoded HEVC frames.
 * Maintains a rolling window of the last N seconds for instant replay saves.
 * Recording uses StreamingMuxer instead (no buffering needed).
 *
 * ERROR HANDLING PATTERN:
 * - Early return for simple validation/precondition checks
 * - No HRESULT usage - pure memory buffer operations
 * - Allocation failures logged and return FALSE
 * - Thread-safe access via CRITICAL_SECTION
 * - Returns BOOL to propagate errors; callers must check
 */

#include "frame_buffer.h"
#include "logger.h"
#include "constants.h"
#include "leak_tracker.h"
#include "mem_utils.h"

// Alias for logging
#define BufLog Logger_Log

// Drop one reference; the last one frees the bytes
static void ReleasePayload(FramePayload* payload) {
    if (payload && InterlockedDecrement(&payload->refs) == 0) {
        LEAK_TRACK_FRAME_BUFFER_FREE();
        free(payload->data);
        free(payload);
    }
}

// Drop the ring's reference to a frame and clear its slot
static void ReleaseFrame(BufferedFrame* frame) {
    LWSR_ASSERT(frame != NULL);
    ReleasePayload(frame->payload);
    ZeroMemory(frame, sizeof(*frame));
}

// Evict oldest frames until buffer duration is under maxDuration
// Uses real timestamps: newest_timestamp - oldest_timestamp
static void EvictOldFrames(FrameBuffer* buf, LONGLONG newTimestamp) {
    if (buf->count == 0) return;
    
    int evicted = 0;
    
    // Keep evicting while (newest - oldest) > maxDuration
    while (buf->count > 0) {
        BufferedFrame* oldest = &buf->frames[buf->tail];
        
        // Calculate current buffer span using real timestamps
        LONGLONG bufferSpan = newTimestamp - oldest->timestamp;
        
        if (bufferSpan <= buf->maxDuration) {
            break;  // Within limit, stop evicting
        }
        
        // Evict oldest frame
        ReleaseFrame(oldest);
        buf->tail = (buf->tail + 1) % buf->capacity;
        buf->count--;
        evicted++;
    }
    
    // Also check capacity limit
    while (buf->count >= buf->capacity) {
        BufferedFrame* oldest = &buf->frames[buf->tail];
        ReleaseFrame(oldest);
        buf->tail = (buf->tail + 1) % buf->capacity;
        buf->count--;
        evicted++;
    }
    
    // Log throttle ticks every call; emission still gated by evicted>0 so most bursts stay silent.
    buf->evictionCallCounter++;
    if (evicted > 0 && (buf->evictionCallCounter % EVICT_LOG_INTERVAL) == 0 && buf->count > 0) {
        double span = (double)(newTimestamp - buf->frames[buf->tail].timestamp) / 10000000.0;
        BufLog("Eviction: removed %d frames, count now %d, span=%.2fs\n", 
               evicted, buf->count, span);
    }
}

/*
 * MULTI-RESOURCE FUNCTION: FrameBuffer_Init
 * Resources: 3 - frames array (calloc), critical section, initialized flag
 * Pattern: goto-cleanup with SAFE_FREE
 * Init: ZeroMemory ensures NULL initialization
 */
BOOL FrameBuffer_Init(FrameBuffer* buf, int durationSeconds, int fps,
                      int width, int height, QualityPreset quality) {
    // Preconditions
    LWSR_ASSERT(buf != NULL);
    LWSR_ASSERT(durationSeconds > 0);
    LWSR_ASSERT(fps > 0);
    LWSR_ASSERT(width > 0);
    LWSR_ASSERT(height > 0);
    
    BOOL csInitialized = FALSE;

    if (!buf) return FALSE;
    if (durationSeconds <= 0 || fps <= 0 || width <= 0 || height <= 0) return FALSE;
    
    ZeroMemory(buf, sizeof(FrameBuffer));
    
    // Calculate capacity: frames for 1.5x duration (headroom)
    // Use size_t to prevent overflow during calculation
    size_t rawCapacity = (size_t)durationSeconds * (size_t)fps;
    rawCapacity = (size_t)(rawCapacity * BUFFER_CAPACITY_HEADROOM);
    
    int capacity;
    if (rawCapacity < MIN_BUFFER_CAPACITY) {
        capacity = MIN_BUFFER_CAPACITY;
    } else if (rawCapacity > MAX_BUFFER_CAPACITY) {
        capacity = MAX_BUFFER_CAPACITY;
    } else {
        capacity = (int)rawCapacity;
    }
    
    // Verify allocation won't overflow
    size_t allocSize = (size_t)capacity * sizeof(BufferedFrame);
    if (allocSize / sizeof(BufferedFrame) != (size_t)capacity) {
        BufLog("FrameBuffer_Init: allocation size overflow\n");
        goto cleanup;
    }
    
    buf->frames = (BufferedFrame*)calloc(capacity, sizeof(BufferedFrame));
    if (!buf->frames) {
        BufLog("Failed to allocate %d frames\n", capacity);
        goto cleanup;
    }
    
    buf->capacity = capacity;
    buf->count = 0;
    buf->head = 0;
    buf->tail = 0;
    buf->maxDuration = (LONGLONG)durationSeconds * MF_UNITS_PER_SECOND;
    buf->width = width;
    buf->height = height;
    buf->fps = fps;
    buf->quality = quality;
    
    InitializeCriticalSection(&buf->lock);
    csInitialized = TRUE;
    buf->initialized = TRUE;
    
    BufLog("FrameBuffer_Init: capacity=%d, maxDuration=%llds\n", 
           capacity, buf->maxDuration / 10000000LL);
    
    return TRUE;
    
cleanup:
    SAFE_FREE(buf->frames);
    if (csInitialized) DeleteCriticalSection(&buf->lock);
    return FALSE;
}

void FrameBuffer_Shutdown(FrameBuffer* buf) {
    if (!buf) return;
    
    if (buf->initialized) {
        EnterCriticalSection(&buf->lock);
        
        // Free all frames
        for (int i = 0; i < buf->capacity; i++) {
            ReleaseFrame(&buf->frames[i]);
        }
        
        SAFE_FREE(buf->frames);
        
        LeaveCriticalSection(&buf->lock);
        DeleteCriticalSection(&buf->lock);
    }
    
    buf->initialized = FALSE;
    
    // Log cleanup is handled by replay_buffer.c
}

BOOL FrameBuffer_Add(FrameBuffer* buf, EncodedFrame* frame) {
    // Preconditions
    LWSR_ASSERT(buf != NULL);
    LWSR_ASSERT(frame != NULL);
    
    // `initialized` read is unsynchronized; relies on external lifecycle ordering
    // in replay_buffer.c (Init completes before Add; Shutdown follows producer stop).
    if (!buf || !buf->initialized || !frame || !frame->data) return FALSE;
    
    // Invariant checks
    LWSR_ASSERT(buf->count >= 0);
    LWSR_ASSERT(buf->count <= buf->capacity);
    LWSR_ASSERT(buf->head >= 0 && buf->head < buf->capacity);
    LWSR_ASSERT(buf->tail >= 0 && buf->tail < buf->capacity);
    // Eviction math assumes monotonic non-decreasing frame->timestamp (caller contract).
    LWSR_ASSERT(buf->count == 0 ||
                frame->timestamp >= buf->frames[(buf->head - 1 + buf->capacity) % buf->capacity].timestamp);
    
    // Wrap NVENC's allocation instead of copying it: ownership moves to the payload
    FramePayload* payload = (FramePayload*)malloc(sizeof(FramePayload));
    LEAK_TRACK_NVENC_FRAME_FREE();
    if (!payload) {
        BufLog("FrameBuffer_Add: payload allocation failed, frame dropped\n");
        free(frame->data);
        frame->data = NULL;
        frame->size = 0;
        return FALSE;
    }
    LEAK_TRACK_FRAME_BUFFER_ALLOC();
    payload->refs = 1;
    payload->size = frame->size;
    payload->data = frame->data;
    frame->data = NULL;
    frame->size = 0;
    
    EnterCriticalSection(&buf->lock);
    
    // Evict old frames based on timestamp (keeps last maxDuration seconds)
    EvictOldFrames(buf, frame->timestamp);
    
    BufferedFrame* slot = &buf->frames[buf->head];
    
    // Release anything left in the slot (shouldn't happen after eviction)
    ReleaseFrame(slot);
    
    slot->payload = payload;
    slot->timestamp = frame->timestamp;
    slot->duration = frame->duration;
    slot->isKeyframe = frame->isKeyframe;
    
    buf->head = (buf->head + 1) % buf->capacity;
    buf->count++;
    
    LeaveCriticalSection(&buf->lock);
    
    return TRUE;
}

double FrameBuffer_GetDuration(FrameBuffer* buf) {
    // Precondition
    LWSR_ASSERT(buf != NULL);
    
    // See FrameBuffer_Add: `initialized` is externally serialized, not lock-guarded.
    if (!buf || !buf->initialized || buf->count == 0) return 0.0;
    
    EnterCriticalSection(&buf->lock);
    
    // Calculate duration from timestamps: newest - oldest
    int newestIdx = (buf->head - 1 + buf->capacity) % buf->capacity;
    BufferedFrame* newest = &buf->frames[newestIdx];
    BufferedFrame* oldest = &buf->frames[buf->tail];
    
    double duration = (double)(newest->timestamp - oldest->timestamp) / 10000000.0;
    
    LeaveCriticalSection(&buf->lock);
    
    return duration;
}

int FrameBuffer_GetCount(FrameBuffer* buf) {
    // Precondition
    LWSR_ASSERT(buf != NULL);
    
    // See FrameBuffer_Add: `initialized` is externally serialized, not lock-guarded.
    if (!buf || !buf->initialized) return 0;
    
    EnterCriticalSection(&buf->lock);
    int count = buf->count;
    LeaveCriticalSection(&buf->lock);
    
    return count;
}

size_t FrameBuffer_GetMemoryUsage(FrameBuffer* buf) {
    // Precondition
    LWSR_ASSERT(buf != NULL);
    
    // See FrameBuffer_Add: `initialized` is externally serialized, not lock-guarded.
    if (!buf || !buf->initialized) return 0;
    
    EnterCriticalSection(&buf->lock);
    
    size_t total = 0;
    int idx = buf->tail;
    for (int i = 0; i < buf->count; i++) {
        total += buf->frames[idx].payload->size;
        idx = (idx + 1) % buf->capacity;
    }
    
    LeaveCriticalSection(&buf->lock);
    
    return total;
}

// Reference frames for external muxing; release with FrameBuffer_ReleaseFrames.
// Takes a reference per frame instead of copying its bytes, so the producer is
// held for pointer work only and eviction cannot free what the caller holds.
// CRITICAL: Always starts from the first keyframe to ensure valid HEVC decoding
BOOL FrameBuffer_GetFramesForMuxing(FrameBuffer* buf, BufferedFrame** outFrames, int* outCount,
                                    LONGLONG* outOriginTimestamp) {
    // Preconditions
    LWSR_ASSERT(buf != NULL);
    LWSR_ASSERT(outFrames != NULL);
    LWSR_ASSERT(outCount != NULL);
    
    // See FrameBuffer_Add: `initialized` is externally serialized, not lock-guarded.
    if (!buf || !buf->initialized || !outFrames || !outCount) return FALSE;
    
    *outFrames = NULL;
    *outCount = 0;
    if (outOriginTimestamp) *outOriginTimestamp = 0;
    
    EnterCriticalSection(&buf->lock);
    
    int count = buf->count;
    if (count == 0) {
        LeaveCriticalSection(&buf->lock);
        return FALSE;
    }
    
    // CRITICAL FIX: Find the first keyframe (IDR) to start the clip
    // Without this, clips extracted after long encoding sessions have invalid
    // POC (Picture Order Count) references and decode with severe artifacts.
    // The decoder expects the clip to start with an IDR that resets POC.
    int startOffset = 0;
    for (int i = 0; i < count; i++) {
        BufferedFrame* src = &buf->frames[(buf->tail + i) % buf->capacity];
        if (src->isKeyframe) {
            startOffset = i;
            BufLog("GetFramesForMuxing: Starting at keyframe offset %d (skipped %d frames)\n", 
                   startOffset, startOffset);
            break;
        }
    }
    
    // Calculate actual frame count after skipping to keyframe
    int actualCount = count - startOffset;
    if (actualCount <= 0) {
        LeaveCriticalSection(&buf->lock);
        BufLog("GetFramesForMuxing: No keyframe found in buffer!\n");
        return FALSE;
    }
    
    // Allocate output array with overflow check (actualCount > 0 guaranteed above).
    size_t allocSize = (size_t)actualCount * sizeof(BufferedFrame);
    if (allocSize / (size_t)actualCount != sizeof(BufferedFrame)) {
        LeaveCriticalSection(&buf->lock);
        return FALSE;  // Overflow
    }
    BufferedFrame* frames = (BufferedFrame*)malloc(allocSize);
    if (!frames) {
        LeaveCriticalSection(&buf->lock);
        return FALSE;
    }
    
    // Normalize to the keyframe we're starting at
    LONGLONG firstTimestamp = buf->frames[(buf->tail + startOffset) % buf->capacity].timestamp;
    if (outOriginTimestamp) *outOriginTimestamp = firstTimestamp;
    
    for (int i = 0; i < actualCount; i++) {
        BufferedFrame* src = &buf->frames[(buf->tail + startOffset + i) % buf->capacity];
        LWSR_ASSERT(src->payload != NULL);
        InterlockedIncrement(&src->payload->refs);
        frames[i] = *src;
        frames[i].timestamp -= firstTimestamp;
    }
    
    LeaveCriticalSection(&buf->lock);
    
    *outFrames = frames;
    *outCount = actualCount;
    return TRUE;
}

void FrameBuffer_ReleaseFrames(BufferedFrame* frames, int count) {
    if (!frames) return;
    for (int i = 0; i < count; i++) {
        ReleasePayload(frames[i].payload);
    }
    free(frames);
}

// Written once at startup before any consumer touches seqHeader/seqHeaderSize.
// Lock is taken here for symmetry only; readers (replay_buffer.c HandleSaveRequest)
// access these fields lock-free, which is safe under the write-once contract.
void FrameBuffer_SetSequenceHeader(FrameBuffer* buf, const BYTE* header, DWORD size) {
    // Preconditions
    LWSR_ASSERT(buf != NULL);
    LWSR_ASSERT(header != NULL);
    LWSR_ASSERT(size > 0);
    LWSR_ASSERT(size <= sizeof(buf->seqHeader));
    
    if (!buf || !header || size == 0 || size > sizeof(buf->seqHeader)) return;
    
    EnterCriticalSection(&buf->lock);
    memcpy(buf->seqHeader, header, size);
    buf->seqHeaderSize = size;
    LeaveCriticalSection(&buf->lock);
    BufLog("SetSequenceHeader: %u bytes\n", size);
}
