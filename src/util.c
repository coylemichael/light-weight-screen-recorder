/*
 * Utility Functions Implementation
 * Shared calculations and helpers used across modules
 *
 * ERROR HANDLING PATTERN:
 * - Computation helpers return safe defaults and do not touch the disk
 * - Clip publish helpers are the one place a finished file gets its name
 * - Input validation via early return with safe defaults
 * - No HRESULT usage - these are plain C helper functions
 */

#include "util.h"
#include "config.h"      // For Config_GetFormatExtension()
#include "constants.h"   // For MAX_BITRATE_BPS
#include <shlobj.h>       // For SHCreateDirectoryExA()
#include <time.h>        // For time(), localtime(), strftime()
#include <stdio.h>       // For snprintf()
#include <string.h>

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

POINT Util_PlaceByAnchor(RECT anchor, int width, int height, RECT work, int gap) {
    POINT at;
    at.x = (anchor.left + anchor.right - width) / 2;
    if (at.x + width > work.right) at.x = work.right - width;
    if (at.x < work.left) at.x = work.left;
    at.y = anchor.bottom + gap;
    if (at.y + height > work.bottom && anchor.top - gap - height >= work.top) {
        at.y = anchor.top - gap - height;
    }
    return at;
}

BOOL Util_CreateDirectoryTree(const char* path) {
    DWORD attrs;
    if (!path || !path[0]) return FALSE;
    SHCreateDirectoryExA(NULL, path, NULL);
    attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL ClipWindowCanName(const ClipWindow* win, const RECT* crop, DWORD ownProcessId) {
    RECT hit;
    if (win->processId == ownProcessId) return FALSE;
    if (win->flags & CLIP_WIN_SHELL) return FALSE;
    return IntersectRect(&hit, &win->frame, crop);
}

/*
 * The focused window is what the user is playing, whatever its styles, so it
 * wins when it shows in the clip. Otherwise the topmost real window in the
 * crop stands in for it; tool, no-activate, click-through, untitled and
 * cloaked windows are overlays or invisible. The desktop and taskbars are
 * never the game.
 */
int Util_PickClipWindow(const ClipWindow* zOrder, int count, RECT crop, DWORD ownProcessId) {
    int i;
    if (!zOrder || count <= 0 || IsRectEmpty(&crop)) return -1;

    for (i = 0; i < count; i++) {
        if ((zOrder[i].flags & CLIP_WIN_FOREGROUND) &&
            ClipWindowCanName(&zOrder[i], &crop, ownProcessId)) {
            return i;
        }
    }
    for (i = 0; i < count; i++) {
        const ClipWindow* win = &zOrder[i];
        if (!(win->flags & CLIP_WIN_VISIBLE)) continue;
        if (win->flags & (CLIP_WIN_CLOAKED | CLIP_WIN_TOOL | CLIP_WIN_NOACTIVATE |
                          CLIP_WIN_UNTITLED | CLIP_WIN_CLICKTHRU)) continue;
        if (ClipWindowCanName(win, &crop, ownProcessId)) return i;
    }
    return -1;
}

static BOOL NameFits(int written, size_t size) {
    return written > 0 && (size_t)written < size;
}

BOOL Util_ClipHasSuffix(const char* path, const char* suffix) {
    size_t pathLen;
    size_t suffixLen;

    if (!path || !suffix || !suffix[0]) return FALSE;
    pathLen = strlen(path);
    suffixLen = strlen(suffix);
    if (pathLen < suffixLen) return FALSE;
    return _stricmp(path + pathLen - suffixLen, suffix) == 0;
}

static BOOL IsReplayOrRecordingPartial(const char* path) {
    return Util_ClipHasSuffix(path, UTIL_CLIP_PARTIAL_SUFFIX) ||
           Util_ClipHasSuffix(path, UTIL_CLIP_RECORDING_SUFFIX);
}

BOOL Util_ClipInProgressPath(const char* finalPath, const char* suffix,
                             char* out, size_t outSize) {
    const char* slash;
    const char* base;
    const char* dot;
    size_t dirLen;
    size_t stemLen;
    int written;

    LWSR_ASSERT(finalPath != NULL);
    LWSR_ASSERT(suffix != NULL);
    LWSR_ASSERT(out != NULL);
    LWSR_ASSERT(outSize > 0);

    if (out && outSize > 0) out[0] = '\0';
    if (!finalPath || !finalPath[0] || !suffix || !out || outSize == 0) return FALSE;
    if (suffix[0] != '.' || !Util_ClipHasSuffix(suffix, ".mp4")) return FALSE;

    slash = strrchr(finalPath, '\\');
    base = slash ? slash + 1 : finalPath;
    dot = strrchr(base, '.');
    dirLen = slash ? (size_t)(slash - finalPath) : 0;

    if (dot && _stricmp(dot, ".mp4") == 0) {
        stemLen = (size_t)(dot - base);
        written = snprintf(out, outSize, "%.*s%s%.*s%s",
                           (int)dirLen, finalPath,
                           dirLen ? "\\" : "",
                           (int)stemLen, base,
                           suffix);
    } else {
        written = snprintf(out, outSize, "%s%s", finalPath, suffix);
    }
    if (!NameFits(written, outSize)) {
        out[0] = '\0';
        return FALSE;
    }
    return TRUE;
}

static BOOL ClipFreeName(const char* preferred, int index, char* out, size_t outSize) {
    const char* slash;
    const char* base;
    const char* dot;
    const char* ext;
    size_t dirLen;
    size_t stemLen;
    int written;

    if (index == 0) {
        written = snprintf(out, outSize, "%s", preferred);
        return NameFits(written, outSize);
    }

    slash = strrchr(preferred, '\\');
    base = slash ? slash + 1 : preferred;
    dot = strrchr(base, '.');
    dirLen = slash ? (size_t)(slash - preferred) : 0;
    stemLen = dot ? (size_t)(dot - base) : strlen(base);
    ext = dot ? dot : "";
    written = snprintf(out, outSize, "%.*s%s%.*s_%d%s",
                       (int)dirLen, preferred,
                       dirLen ? "\\" : "",
                       (int)stemLen, base,
                       index + 1,
                       ext);
    return NameFits(written, outSize);
}

/* Scanners, indexers and thumbnailers open a new .mp4 for a moment without
 * FILE_SHARE_DELETE, and the rename fails until they let go. */
#define CLIP_PUBLISH_RETRY_MS      3000
#define CLIP_PUBLISH_RETRY_STEP_MS 100

static BOOL IsRenameBlockedByReader(DWORD err) {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED ||
           err == ERROR_LOCK_VIOLATION;
}

BOOL Util_ClipPublish(const char* inProgressPath, const char* preferredFinal,
                      char* usedFinal, size_t usedSize) {
    char candidate[MAX_PATH];
    ULONGLONG deadline;
    int i;

    LWSR_ASSERT(inProgressPath != NULL);
    LWSR_ASSERT(preferredFinal != NULL);
    LWSR_ASSERT(usedFinal != NULL);
    LWSR_ASSERT(usedSize > 0);

    if (usedFinal && usedSize > 0) usedFinal[0] = '\0';
    if (!inProgressPath || !preferredFinal || !preferredFinal[0] ||
        !usedFinal || usedSize == 0) {
        return FALSE;
    }
    if (!IsReplayOrRecordingPartial(inProgressPath)) return FALSE;
    if (IsReplayOrRecordingPartial(preferredFinal)) return FALSE;
    if (GetFileAttributesA(inProgressPath) == INVALID_FILE_ATTRIBUTES) return FALSE;

    deadline = GetTickCount64() + CLIP_PUBLISH_RETRY_MS;
    for (i = 0; i < 100; ) {
        DWORD err;
        if (!ClipFreeName(preferredFinal, i, candidate, sizeof(candidate))) return FALSE;
        if (strlen(candidate) + 1 > usedSize) return FALSE;
        if (MoveFileExA(inProgressPath, candidate, MOVEFILE_WRITE_THROUGH)) {
            memcpy(usedFinal, candidate, strlen(candidate) + 1);
            return TRUE;
        }
        err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) {
            i++;
        } else if (IsRenameBlockedByReader(err) && GetTickCount64() < deadline) {
            Sleep(CLIP_PUBLISH_RETRY_STEP_MS);
        } else {
            SetLastError(err);
            return FALSE;
        }
    }
    return FALSE;
}

BOOL Util_ClipDiscardPartial(const char* inProgressPath) {
    DWORD attrs;

    if (!inProgressPath || !inProgressPath[0]) return FALSE;
    if (!IsReplayOrRecordingPartial(inProgressPath)) return FALSE;

    attrs = GetFileAttributesA(inProgressPath);
    if (attrs == INVALID_FILE_ATTRIBUTES) return TRUE;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) return FALSE;
    return DeleteFileA(inProgressPath) ? TRUE : FALSE;
}

BOOL Util_ProcessBaseName(DWORD pid, char* outBuf, int outSize)
{
    outBuf[0] = '\0';
    if (!pid || pid == GetCurrentProcessId()) return FALSE;
    
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return FALSE;
    
    char exePath[MAX_PATH];
    DWORD pathSize = MAX_PATH;
    BOOL ok = QueryFullProcessImageNameA(hProc, 0, exePath, &pathSize);
    CloseHandle(hProc);
    if (!ok) return FALSE;
    
    char* slash = strrchr(exePath, '\\');
    char* base = slash ? slash + 1 : exePath;
    char* dot = strrchr(base, '.');
    int len = dot ? (int)(dot - base) : (int)strlen(base);
    if (len <= 0 || len >= outSize) return FALSE;
    
    memcpy(outBuf, base, len);
    outBuf[len] = '\0';
    return TRUE;
}
