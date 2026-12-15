/*
 * frame_buffer.h - Circular Frame Buffer for Replay
 * 
 * USED BY: replay_buffer.c ONLY
 * 
 * Thread-safe ring buffer storing last N seconds of encoded HEVC frames.
 * Recording uses StreamingMuxer instead (writes directly to disk).
 */

#ifndef FRAME_BUFFER_H
#define FRAME_BUFFER_H

#include <windows.h>
#include "nvenc_encoder.h"
#include "config.h"
#include "constants.h"

// An encoded frame's bytes. The ring and a save each hold a reference, and the
// last release frees them, so eviction never frees bytes a save is writing.
typedef struct {
    volatile LONG refs;
    DWORD size;
    BYTE* data;             // HEVC NAL unit data
} FramePayload;

// Stored frame in the buffer
typedef struct {
    FramePayload* payload;
    LONGLONG timestamp;     // Presentation time (100-ns units)
    LONGLONG duration;      // Frame duration (100-ns units)
    BOOL isKeyframe;        // TRUE if IDR frame
} BufferedFrame;

// Circular frame buffer
typedef struct {
    BufferedFrame* frames;      // Array of frames
    int capacity;               // Max frames in buffer
    int count;                  // Current frame count
    int head;                   // Next write position
    int tail;                   // Oldest frame position
    
    LONGLONG maxDuration;       // Target max duration (100-ns units)
    
    int width;                  // Video width
    int height;                 // Video height
    int fps;                    // Frame rate
    QualityPreset quality;      // Quality preset
    
    BYTE seqHeader[MAX_SEQ_HEADER_SIZE];  // HEVC VPS/SPS/PPS sequence header
    DWORD seqHeaderSize;        // Sequence header size
    
    CRITICAL_SECTION lock;      // Thread safety
    BOOL initialized;
    
    int evictionCallCounter;    // Log throttle, ticks per EvictOldFrames call (not per eviction)
    
} FrameBuffer;

// Initialize buffer for given duration
BOOL FrameBuffer_Init(FrameBuffer* buf, int durationSeconds, int fps, 
                      int width, int height, QualityPreset quality);

// Shutdown and free all resources
void FrameBuffer_Shutdown(FrameBuffer* buf);

// Add an encoded frame to the buffer.
// Takes ownership of frame->data; caller should not free it.
// PRECONDITION: frame->timestamp must be monotonic non-decreasing across calls.
// Eviction compares the incoming timestamp to the tail timestamp; a backwards
// jump (clock reset, encoder re-init reusing this buffer) breaks span math and
// will stop evicting until the timeline catches up.
BOOL FrameBuffer_Add(FrameBuffer* buf, EncodedFrame* frame);

// Get current buffered duration in seconds
double FrameBuffer_GetDuration(FrameBuffer* buf);

// Get current frame count
int FrameBuffer_GetCount(FrameBuffer* buf);

// Get total memory usage in bytes
size_t FrameBuffer_GetMemoryUsage(FrameBuffer* buf);

// Reference the frames of a clip without copying their bytes. The clip starts at
// the last keyframe at or before (end of the newest frame - maxDuration), or at
// the first keyframe when the ring holds less, so it runs from maxDuration to
// maxDuration plus one GOP. maxDuration 0 (100-ns units) means the whole ring.
// Returns FALSE when the ring holds no keyframe. Timestamps are rebased so the
// first frame is at 0. Release the result with FrameBuffer_ReleaseFrames.
// On success, *originTimestamp (if non-NULL) receives the absolute (t0-relative,
// pre-rebase) timestamp of the first kept frame (the IDR the clip starts at).
// Callers MUST use this value to rebase audio streams to the same origin,
// otherwise A/V will drift by up to one GOP because the buffer skips leading
// non-keyframes while audio retains all its samples.
BOOL FrameBuffer_GetFramesForMuxing(FrameBuffer* buf, LONGLONG maxDuration,
                                    BufferedFrame** frames, int* count,
                                    LONGLONG* originTimestamp);

// Drop the references taken by FrameBuffer_GetFramesForMuxing and free the array.
// Safe on any thread, and after the buffer has shut down.
void FrameBuffer_ReleaseFrames(BufferedFrame* frames, int count);

// Set HEVC sequence header (VPS/SPS/PPS) for muxing
void FrameBuffer_SetSequenceHeader(FrameBuffer* buf, const BYTE* header, DWORD size);

#endif // FRAME_BUFFER_H
