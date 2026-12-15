/*
 * Utility Functions
 * Shared calculations and helpers used across modules
 */

#ifndef UTIL_H
#define UTIL_H

#include <windows.h>
#include "config.h"

// Encoder quality floor (QP) for a preset
int Util_QualityPresetQP(QualityPreset quality);

// Most video bits per second a preset may use at this size and frame rate
UINT32 Util_VideoBitrateCeiling(int width, int height, int fps, QualityPreset quality);

// Calculate aspect ratio crop rectangle centered on source bounds
// Returns the cropped RECT; ratioW/ratioH define the target aspect (e.g., 16, 9)
RECT Util_CalculateAspectRect(RECT sourceBounds, int ratioW, int ratioH);

// Get aspect ratio dimensions from config index
// Index: 0=Native, 1=16:9, 2=9:16, 3=1:1, 4=4:5, 5=16:10, 6=4:3, 7=21:9, 8=32:9
void Util_GetAspectRatioDimensions(int aspectIndex, int* ratioW, int* ratioH);

// Generate timestamped output filename for recordings
// Format: "<basePath>\Recording_YYYY-MM-DD_HH-MM-SS.<ext>"
void Util_GenerateRecordingFilename(char* buffer, size_t size, 
                                     const char* basePath, OutputFormat format);

/* MFCreateSinkWriterFromURL picks MPEG-4 from a .mp4 extension. */
#define UTIL_CLIP_PARTIAL_SUFFIX ".lwsr-partial.mp4"
#define UTIL_CLIP_RECORDING_SUFFIX ".lwsr-recording.mp4"

// Build the in-progress name for finalPath. suffix must itself end in .mp4.
// Returns FALSE if the name does not fit; out is then empty.
BOOL Util_ClipInProgressPath(const char* finalPath, const char* suffix,
                             char* out, size_t outSize);

// TRUE when path ends with suffix, compared case-insensitively.
BOOL Util_ClipHasSuffix(const char* path, const char* suffix);

// Rename an in-progress clip onto preferredFinal, or the next free name in
// that folder. Never replaces an existing file. Writes the name used.
// Retries for a few seconds while another process holds the file open.
BOOL Util_ClipPublish(const char* inProgressPath, const char* preferredFinal,
                      char* usedFinal, size_t usedSize);

// Delete one in-progress clip. A missing file is success. A path without this
// app's marker is left alone and the call fails.
BOOL Util_ClipDiscardPartial(const char* inProgressPath);

// ============================================================================
// String Conversion Utilities
// ============================================================================

// Convert wide string to UTF-8
// Returns number of bytes written (excluding null terminator) on success,
// or 0 on empty input OR API failure. Callers should treat 0 as "not available".
int Util_WideToUtf8(const WCHAR* wide, char* utf8, int maxLen);

// Convert UTF-8 string to wide string
// Returns number of characters written (excluding null terminator) on success,
// or 0 on empty input OR API failure. Callers should treat 0 as "not available".
int Util_Utf8ToWide(const char* utf8, WCHAR* wide, int maxLen);

// ============================================================================
// Timing Utilities
// ============================================================================

// Convert a QPC tick delta to 100ns units (the MFT / DXGI / NVENC time base).
// The naive `(end - start) * 10000000LL / freq` overflows LONGLONG at ~25.6h
// on a 10MHz QPC and is the source of the "long sessions silently die" class
// of bug — always use this helper instead of inlining the math.
LONGLONG Util_QpcDeltaToHns(LARGE_INTEGER end, LARGE_INTEGER start, LARGE_INTEGER freq);

// Top-left corner for a window of this size placed by an anchor: centred under
// it, above it when it does not fit below, and kept inside work left to right.
POINT Util_PlaceByAnchor(RECT anchor, int width, int height, RECT work, int gap);

// Create a folder and every missing parent. TRUE when the folder exists after.
BOOL Util_CreateDirectoryTree(const char* path);

// Facts about one top-level window, gathered for clip naming.
#define CLIP_WIN_VISIBLE    0x01u
#define CLIP_WIN_FOREGROUND 0x02u
#define CLIP_WIN_TOOL       0x04u
#define CLIP_WIN_NOACTIVATE 0x08u
#define CLIP_WIN_CLOAKED    0x10u
#define CLIP_WIN_SHELL      0x20u
#define CLIP_WIN_UNTITLED   0x40u
#define CLIP_WIN_CLICKTHRU  0x80u

typedef struct {
    RECT frame;          // visible frame (DWMWA_EXTENDED_FRAME_BOUNDS)
    DWORD processId;
    unsigned flags;      // CLIP_WIN_*
} ClipWindow;

// zOrder runs top to bottom. Returns the index of the window whose process
// names a clip of the crop, or -1 when none may.
int Util_PickClipWindow(const ClipWindow* zOrder, int count, RECT crop, DWORD ownProcessId);

// The executable name of process pid without its extension, as Windows
// spells it. FALSE for our own process or one we cannot query.
BOOL Util_ProcessBaseName(DWORD pid, char* outBuf, int outSize);

#endif // UTIL_H
