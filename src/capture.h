/*
 * capture.h - Header for capture.c
 */

#ifndef CAPTURE_H
#define CAPTURE_H

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

typedef struct {
    // D3D11 resources
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    IDXGIOutputDuplication* duplication;
    ID3D11Texture2D* stagingTexture;      // CPU-accessible staging texture
    ID3D11Texture2D* gpuTexture;          // GPU texture for zero-copy path
    IDXGIAdapter* adapter;                // Keep adapter for switching outputs
    
    // Monitor info
    DXGI_OUTPUT_DESC outputDesc;
    int monitorIndex;
    int monitorWidth;
    int monitorHeight;
    int monitorRefreshRate;

    // PnP DeviceID of the monitor chosen by Capture_Init or by a Capture_SetRegion call that
    // switched outputs; reinit rebinds to it. Empty if unresolvable (RDP / virtual display).
    char targetMonitorId[256];

    // Capture region
    RECT captureRect;
    int captureWidth;
    int captureHeight;
    
    // Frame data
    BYTE* frameBuffer;
    size_t frameBufferSize;
    UINT64 lastFrameTime;
    
    // State
    BOOL initialized;
    BOOL accessLost;  // Set when DXGI_ERROR_ACCESS_LOST occurs

    // Tick (GetTickCount64 ms) of the last successful AcquireNextFrame.
    // Stays 0 until the first real frame arrives. Used to detect "buffer
    // would be stale" — e.g. an FSE game has taken the display, the monitor
    // is sleeping, or the session is locked. Save paths reject when this
    // exceeds a small threshold, so users never get a 30s clip of cached
    // pre-FSE pixels (see CAPTURE_STALENESS_MS in capture.c).
    ULONGLONG lastFreshFrameTick;

    // Diagnostic counters — windowed totals reset each time
    // Capture_LogStatsHeartbeat fires (typically every 5s from the buffer
    // thread). These exist to prove what AcquireNextFrame is actually
    // doing in the lead-up to a bad clip, instead of guessing at root
    // cause from final symptoms. Reads are not atomic; the buffer thread
    // is the only writer and the only reader, so no lock needed.
    unsigned int statsAcquireOk;       // S_OK from AcquireNextFrame
    unsigned int statsAcquireTimeout;  // WAIT_TIMEOUT (cached texture returned)
    unsigned int statsAcquireLost;     // ACCESS_LOST / DEVICE_REMOVED / DEVICE_RESET
    unsigned int statsAcquireOther;    // Other FAILED(hr) paths
    unsigned int statsCachedReturned;  // Times we returned the cached gpuTexture (any reason)
    
} CaptureState;

// Initialize the capture system
BOOL Capture_Init(CaptureState* state);

// Set capture region (screen coordinates). Binds the output under the region and
// makes it the reinit target. Owner thread of the CaptureState only.
BOOL Capture_SetRegion(CaptureState* state, RECT region);

// Get a frame (returns pointer to RGB data)
BYTE* Capture_GetFrame(CaptureState* state, UINT64* timestamp);

// Get monitor refresh rate
int Capture_GetRefreshRate(CaptureState* state);

// Shutdown capture system
void Capture_Shutdown(CaptureState* state);

// Get frame as GPU texture (stays on GPU, no CPU copy)
// Returns a BGRA texture that can be used for GPU processing
// Caller must NOT release the texture - it's owned by capture state
ID3D11Texture2D* Capture_GetFrameTexture(CaptureState* state, UINT64* timestamp);

// Helper: Get window rect for window capture mode
BOOL Capture_GetWindowRect(HWND hwnd, RECT* rect);

// Helper: Get monitor rect from point
BOOL Capture_GetMonitorFromPoint(POINT pt, RECT* monitorRect, int* monitorIndex);

// Helper: Get all monitors bounding rect
BOOL Capture_GetAllMonitorsBounds(RECT* bounds);

// Helper: Get monitor bounds by index
BOOL Capture_GetMonitorBoundsByIndex(int monitorIndex, RECT* bounds);

// Returns the EnumDisplayMonitors index of the replay monitor, or -1 if monitorId names a monitor that is not connected.
// If monitorId is empty it is filled from fallbackIndex (it stays empty when that monitor has no PnP ID) and fallbackIndex is returned, or -1 if no monitor has that index.
int Capture_ResolveMonitor(char* monitorId, size_t monitorIdSize, int fallbackIndex);

// Reinitialize desktop duplication (after access lost)
// Returns TRUE if successful, FALSE if needs retry
BOOL Capture_ReinitDuplication(CaptureState* state);

// Log a full enumeration of available monitors (DXGI + GDI ordering, bounds,
// PnP IDs) plus the currently bound output and locked PnP target. Intended
// for one-shot diagnostic dumps at buffer/recording start so wrong-monitor
// bugs surface in the log without needing a sampler attach to fire.
void Capture_LogMonitorTopology(const CaptureState* state);

// Returns milliseconds since the last successful DXGI frame acquisition.
// Returns 0 if no fresh frame has ever arrived. High values indicate the
// buffer is sitting on cached/stale pixels (FSE game, sleeping display,
// locked session). Callers should refuse save/clip on stale state — see
// CAPTURE_STALENESS_THRESHOLD_MS for the recommended threshold.
ULONGLONG Capture_GetMsSinceLastFreshFrame(const CaptureState* state);

// Save paths must reject when GetMsSinceLastFreshFrame exceeds this.
// 3 seconds is well above natural idle-desktop gaps (clock, tray icons,
// cursor redraw all keep frames flowing on a live composited desktop)
// but well below the replay buffer duration, so an FSE stall cannot
// fill the ring with stale content.
#define CAPTURE_STALENESS_THRESHOLD_MS 3000

// Emit one log line summarizing the AcquireNextFrame results in the
// window since the last call, plus the foreground window's process and
// monitor and the topmost window on the buffer's monitor. Resets the
// windowed counters. Intended to be called every ~5 seconds from the
// buffer thread when investigating capture issues — caller should gate
// on whatever toggle makes sense (e.g. debug console open) so production
// logs aren't flooded. Cost: a few microseconds plus one EnumWindows.
void Capture_LogStatsHeartbeat(CaptureState* state);

// Read back a sub-region from a GPU BGRA texture to CPU memory
// Creates/reuses a staging texture sized to the region
// outBuffer must be pre-allocated: regionW * regionH * 4 bytes
// Returns TRUE on success, outStride receives the row pitch
BOOL Capture_ReadbackRegion(CaptureState* state, ID3D11Texture2D* srcTexture,
                            int srcX, int srcY, int regionW, int regionH,
                            BYTE* outBuffer, int* outStride);

#endif // CAPTURE_H
