/*
 * Utility Functions Implementation
 * Shared calculations and helpers used across modules
 *
 * ERROR HANDLING PATTERN:
 * - Pure computation functions - no external resources
 * - Input validation via early return with safe defaults
 * - No HRESULT usage - these are pure C helper functions
 */

#include "util.h"
#include "config.h"      // For Config_GetFormatExtension()
#include "constants.h"   // For MAX_BITRATE_BPS
#include <time.h>        // For time(), localtime(), strftime()
#include <stdio.h>       // For snprintf()

/*
 * One row per QualityPreset. qp is the quantiser every preset used under
 * constant QP; it is now the encoder's quality floor. bitsPerPixel sets the
 * bitrate ceiling. Ceilings were chosen by a VMAF sweep on 3360x1440@60 game
 * footage.
 */
static const struct {
    int qp;
    double bitsPerPixel;
} QUALITY_PRESET_TABLE[] = {
    [QUALITY_LOW]      = { 28, 0.25 },
    [QUALITY_MEDIUM]   = { 24, 0.35 },
    [QUALITY_HIGH]     = { 20, 0.50 },
    [QUALITY_LOSSLESS] = { 16, 0.70 },
};

static QualityPreset ValidPreset(QualityPreset quality) {
    return (quality >= QUALITY_LOW && quality <= QUALITY_LOSSLESS) ? quality : QUALITY_MEDIUM;
}

int Util_QualityPresetQP(QualityPreset quality) {
    return QUALITY_PRESET_TABLE[ValidPreset(quality)].qp;
}

UINT32 Util_VideoBitrateCeiling(int width, int height, int fps, QualityPreset quality) {
    LWSR_ASSERT(width > 0);
    LWSR_ASSERT(height > 0);
    LWSR_ASSERT(fps > 0);

    double bps = (double)width * (double)height * (double)fps
               * QUALITY_PRESET_TABLE[ValidPreset(quality)].bitsPerPixel;
    if (bps < MIN_BITRATE_BPS) bps = MIN_BITRATE_BPS;
    if (bps > MAX_BITRATE_BPS) bps = MAX_BITRATE_BPS;
    return (UINT32)bps;
}

// Get aspect ratio dimensions from config index
void Util_GetAspectRatioDimensions(int aspectIndex, int* ratioW, int* ratioH) {
    // Preconditions
    LWSR_ASSERT(ratioW != NULL);
    LWSR_ASSERT(ratioH != NULL);
    
    if (!ratioW || !ratioH) return;
    
    // 0=Native, 1=16:9, 2=9:16, 3=1:1, 4=4:5, 5=16:10, 6=4:3, 7=21:9, 8=32:9
    switch (aspectIndex) {
        case 1: *ratioW = 16; *ratioH = 9;  break;  // 16:9 (YouTube, Standard)
        case 2: *ratioW = 9;  *ratioH = 16; break;  // 9:16 (TikTok, Shorts, Reels)
        case 3: *ratioW = 1;  *ratioH = 1;  break;  // 1:1 (Square - Instagram)
        case 4: *ratioW = 4;  *ratioH = 5;  break;  // 4:5 (Instagram Portrait)
        case 5: *ratioW = 16; *ratioH = 10; break;  // 16:10
        case 6: *ratioW = 4;  *ratioH = 3;  break;  // 4:3
        case 7: *ratioW = 21; *ratioH = 9;  break;  // 21:9 (Ultrawide)
        case 8: *ratioW = 32; *ratioH = 9;  break;  // 32:9 (Super Ultrawide)
        default: *ratioW = 0; *ratioH = 0;  break;  // Native (no change)
    }
}

// Calculate aspect ratio crop rectangle centered on source bounds
RECT Util_CalculateAspectRect(RECT sourceBounds, int ratioW, int ratioH) {
    // Native mode (ratioW/H == 0) means no crop - return source as-is
    if (ratioW <= 0 || ratioH <= 0) return sourceBounds;
    
    int sourceW = sourceBounds.right - sourceBounds.left;
    int sourceH = sourceBounds.bottom - sourceBounds.top;
    
    int rectW, rectH;
    
    // Fit to source while maintaining aspect ratio
    if (sourceW * ratioH > sourceH * ratioW) {
        // Source is wider than aspect ratio - fit to height
        rectH = sourceH;
        rectW = (rectH * ratioW) / ratioH;
    } else {
        // Source is taller than aspect ratio - fit to width
        rectW = sourceW;
        rectH = (rectW * ratioH) / ratioW;
    }
    
    // Ensure dimensions are even (required for H.264)
    rectW = (rectW / 2) * 2;
    rectH = (rectH / 2) * 2;
    
    // Center on source
    RECT result;
    result.left = sourceBounds.left + (sourceW - rectW) / 2;
    result.top = sourceBounds.top + (sourceH - rectH) / 2;
    result.right = result.left + rectW;
    result.bottom = result.top + rectH;
    
    return result;
}

// ============================================================================
// String Conversion Utilities
// ============================================================================

// Convert wide string to UTF-8
int Util_WideToUtf8(const WCHAR* wide, char* utf8, int maxLen) {
    // Preconditions
    LWSR_ASSERT(wide != NULL);
    LWSR_ASSERT(utf8 != NULL);
    LWSR_ASSERT(maxLen > 0);
    
    if (!wide || !utf8 || maxLen <= 0) return 0;
    int result = WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, maxLen, NULL, NULL);
    if (result > 0) result--;  // Exclude null terminator from count
    return result;
}

// Convert UTF-8 string to wide string
int Util_Utf8ToWide(const char* utf8, WCHAR* wide, int maxLen) {
    // Preconditions
    LWSR_ASSERT(utf8 != NULL);
    LWSR_ASSERT(wide != NULL);
    LWSR_ASSERT(maxLen > 0);
    
    if (!utf8 || !wide || maxLen <= 0) return 0;
    int result = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, maxLen);
    if (result > 0) result--;  // Exclude null terminator from count
    return result;
}

// Generate timestamped output filename for recordings
void Util_GenerateRecordingFilename(char* buffer, size_t size, 
                                     const char* basePath, OutputFormat format) {
    // Preconditions
    LWSR_ASSERT(buffer != NULL);
    LWSR_ASSERT(size > 0);
    LWSR_ASSERT(basePath != NULL);
    
    if (!buffer || size == 0 || !basePath) return;
    
    time_t now = time(NULL);
    struct tm tm_buf;
    if (localtime_s(&tm_buf, &now) != 0) {
        buffer[0] = '\0';
        return;
    }
    
    char timestamp[64];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d_%H-%M-%S", &tm_buf);
    
    snprintf(buffer, size, "%s\\Recording_%s%s", 
             basePath, timestamp, Config_GetFormatExtension(format));
}

// ============================================================================
// Timing Utilities
// ============================================================================

LONGLONG Util_QpcDeltaToHns(LARGE_INTEGER end, LARGE_INTEGER start, LARGE_INTEGER freq) {
    // Split the divide so the (delta * 1e7) intermediate never blows up.
    // seconds * 1e7 is fine for ~29,000 years; the remainder fraction is < freq
    // so (remainder * 1e7) tops out at freq * 1e7 — safe for any QPC frequency
    // up to ~922 GHz (real hardware is 10 MHz on modern Windows).
    LONGLONG delta = end.QuadPart - start.QuadPart;
    LONGLONG seconds   = delta / freq.QuadPart;
    LONGLONG remainder = delta - seconds * freq.QuadPart;
    return seconds * 10000000LL + (remainder * 10000000LL) / freq.QuadPart;
}

static BOOL ClipRectsIntersect(const RECT* a, const RECT* b) {
    RECT hit;
    if (!a || !b || IsRectEmpty(a) || IsRectEmpty(b)) return FALSE;
    return IntersectRect(&hit, a, b) && !IsRectEmpty(&hit);
}

static BOOL ClipProcessCanName(const ClipWindow* win) {
    return win && win->processId != 0 && (win->flags & CLIP_WIN_OURS) == 0;
}

ClipPick Util_PickClipProcess(const ClipWindow* foreground,
                              const ClipWindow* zOrder,
                              int zCount,
                              const RECT* capture) {
    ClipPick pick;
    pick.processId = 0;
    pick.source = CLIP_SOURCE_NONE;

    if (capture && !IsRectEmpty(capture)) {
        if (ClipProcessCanName(foreground) &&
            ClipRectsIntersect(&foreground->rect, capture)) {
            pick.processId = foreground->processId;
            pick.source = CLIP_SOURCE_FOREGROUND;
            return pick;
        }

        if (zOrder && zCount > 0) {
            int i;
            for (i = 0; i < zCount; i++) {
                const ClipWindow* win = &zOrder[i];
                if ((win->flags & CLIP_WIN_VISIBLE) == 0) continue;
                if (win->flags & (CLIP_WIN_TOOL | CLIP_WIN_NOACTIVATE | CLIP_WIN_OURS)) continue;
                if (!ClipProcessCanName(win)) continue;
                if (!ClipRectsIntersect(&win->rect, capture)) continue;
                pick.processId = win->processId;
                pick.source = CLIP_SOURCE_VISIBLE;
                return pick;
            }
        }
        return pick;
    }

    if (ClipProcessCanName(foreground) &&
        (foreground->flags & CLIP_WIN_FALLBACK_SKIP) == 0) {
        pick.processId = foreground->processId;
        pick.source = CLIP_SOURCE_FALLBACK;
    }
    return pick;
}
