/*
 * overlay.c - Recording indicator overlay window + hotkey handling
 *
 * ERROR HANDLING PATTERN:
 * - Early return for simple validation/precondition checks
 * - HRESULT checks use FAILED()/SUCCEEDED() macros exclusively
 * - UI errors show MessageBox to user when appropriate
 * - Returns BOOL to propagate errors; callers must check
 */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <math.h>
#include <mmsystem.h>  /* For PlaySound */
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#include "action_toolbar.h"
#include "border.h"
#include "capture.h"
#include "gdiplus_api.h"

/* DWM window corner preference (Windows 11+) */
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

#include "overlay.h"
#include "util.h"
#include "recording.h"
#include "config.h"
#include "replay_buffer.h"
#include "logger.h"
#include "crash_handler.h"
#include "constants.h"
#include "ui_draw.h"
#include "tray_icon.h"
#include "layered_window.h"
#include "settings_dialog.h"
#include "markers.h"
#include "debug_console.h"
#include "kill_feed_sampler.h"
#include "game_profile.h"
#include "notice.h"
#include "clip_request.h"


#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")

// Hotkey ID for replay save (must match main.c)
/* HOTKEY_REPLAY_SAVE, HOTKEY_MARKER defined in constants.h */
// Hotkey ID for marker (must match main.c)


/* Custom window messages are centralized in constants.h. */

// External globals from main.c
extern AppConfig g_config;
extern CaptureState g_capture;
extern ReplayBufferState g_replayBuffer;
extern volatile LONG g_isRecording;  // Thread-safe: use InterlockedExchange
extern volatile LONG g_isSelecting;  // Thread-safe: use InterlockedExchange
extern HWND g_overlayWnd;
extern HWND g_controlWnd;

// Control IDs - overlay specific
/* ID_MODE_AREA, ID_MODE_WINDOW, ID_MODE_MONITOR, ID_BTN_SETTINGS in overlay.h */
#define ID_BTN_CLOSE       1005
#define ID_BTN_MINIMIZE    1020
#define ID_BTN_CLIPS       1021

#define ID_BTN_RECORD      1015
#define ID_RECORDING_PANEL 1019  // Inline timer + stop button
#define ID_TIMER_RECORD    2001
#define ID_TIMER_LIMIT     2002
#define ID_TIMER_DISPLAY   2003
#define ID_TIMER_HOVER     2004  // Timer to update hover state on icon buttons
#define ID_TIMER_REPLAY_CHECK 2005  // Timer to check replay buffer health
#define ID_TIMER_CLIP_DUE  2006  // The pending clip's after time ended, or its retry
#define CLIP_RETRY_MS      500   // Retry while another clip is being written

// System tray menu IDs (WM_TRAYICON is defined in tray_icon.h)
#define ID_TRAY_SHOW       6001
#define ID_TRAY_EXIT       6002
#define ID_TRAY_OPEN_CLIPS 6003

// Selection states
typedef enum {
    SEL_NONE = 0,
    SEL_DRAWING,      // Currently drawing selection
    SEL_COMPLETE,     // Selection complete, showing handles
    SEL_MOVING,       // Moving the entire selection
    SEL_RESIZING      // Resizing via handle
} SelectionState;

// Resize handle positions
typedef enum {
    HANDLE_NONE = 0,
    HANDLE_TL, HANDLE_T, HANDLE_TR,
    HANDLE_L,           HANDLE_R,
    HANDLE_BL, HANDLE_B, HANDLE_BR
} HandlePosition;

/* ============================================================================
 * OVERLAY UI STATE
 * ============================================================================
 * Consolidated state structs for the overlay window UI.
 * Thread Access: [Main thread only unless otherwise noted]
 */

/*
 * SelectionUIState - Mouse-driven selection rectangle state
 */
typedef struct SelectionUIState {
    SelectionState state;           /* Current selection state machine */
    HandlePosition activeHandle;    /* Which resize handle is active */
    BOOL isDragging;
    POINT dragStart;
    POINT dragEnd;
    POINT moveStart;                /* For moving selection */
    RECT selectedRect;
    RECT originalRect;              /* Original rect before resize/move */
} SelectionUIState;

/*
 * RecordingUIContext - UI-specific recording state (mode button tracking)
 * The actual recording lifecycle is managed by RecordingState (recording.h)
 */
typedef struct RecordingUIContext {
    CaptureMode recordingMode;      /* Which mode started recording (for UI) */
} RecordingUIContext;

/*
 * OverlayWindowState - Window handles for overlay UI
 */
typedef struct OverlayWindowState {
    HINSTANCE hInstance;
    HWND settingsWnd;
    HWND crosshairWnd;
    HWND recordingPanel;            /* Inline timer + stop in control bar */
} OverlayWindowState;

/*
 * InteractionState - UI interaction tracking
 */
typedef struct InteractionState {
    HWND lastHoveredIconBtn;
    HWND lastHoveredCaptureBtn;
} InteractionState;

/* Static instances of consolidated state */
static SelectionUIState g_selection = {0};
static RecordingUIContext g_recordingUI = {0};  /* UI state only */
static RecordingState g_recording = {0};        /* Lifecycle (from recording.h) */
static OverlayWindowState g_windows = {0};
static InteractionState g_interaction = {0};

/* Current capture mode selection (simple enough to leave as scalar) */
static CaptureMode g_currentMode = MODE_NONE;
static UINT g_taskbarCreatedMsg = 0;

/* Use SELECTION_HANDLE_SIZE from constants.h instead of local define */
#define HANDLE_SIZE SELECTION_HANDLE_SIZE

/* Internal overlay state functions */
static void Overlay_SetMode(CaptureMode mode);
static void Overlay_StartRecording(void);  /* Wrapper that calls Recording_Start + updates UI */
static void Overlay_StopRecording(void);   /* Wrapper that calls Recording_Stop + updates UI */
static void Overlay_SetRecordingState(BOOL isRecording);

/* Window procedures */
static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static LRESULT CALLBACK CrosshairWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

/* Helper functions */
static HandlePosition HitTestHandle(POINT pt);
static void UpdateTimerDisplay(void);
static void ShowActionToolbar(BOOL show);

// Action toolbar callbacks
static void ActionToolbar_OnMinimize(void);
static void ActionToolbar_OnRecord(void);
static void ActionToolbar_OnClose(void);
static void ActionToolbar_OnSettings(void);

/**
 * Check for audio encoder errors after ReplayBuffer_Start and notify user.
 * Currently unused; kept removed per code review.
 */

// Draw dotted selection rectangle on a DC
static void DrawSelectionBorder(HDC hdc, RECT* rect) {
    // White dotted line
    HPEN whitePen = CreatePen(PS_DOT, 1, RGB(255, 255, 255));
    HPEN oldPen = (HPEN)SelectObject(hdc, whitePen);
    HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
    
    Rectangle(hdc, rect->left, rect->top, rect->right, rect->bottom);
    
    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);
    DeleteObject(whitePen);
}

// Update layered window with dark overlay and clear selection hole
static void UpdateOverlayBitmap(void) {
    if (!g_overlayWnd) return;
    
    RECT wndRect;
    GetWindowRect(g_overlayWnd, &wndRect);
    int width = wndRect.right - wndRect.left;
    int height = wndRect.bottom - wndRect.top;
    
    // Create layered bitmap
    LayeredBitmap lb = {0};
    if (!LayeredBitmap_Create(&lb, width, height)) return;
    
    // Fill entire overlay with semi-transparent dark (BGRA 0,0,0,alpha)
    // Use 32-bit fill — single pass instead of per-byte writes
    DWORD overlayPixel = 100u << 24;  // alpha=100, RGB=0
    DWORD* pixels32 = (DWORD*)lb.pixels;
    size_t pixelCount = (size_t)width * (size_t)height;
    for (size_t i = 0; i < pixelCount; i++) {
        pixels32[i] = overlayPixel;
    }
    
    // If we have a selection (drawing or complete), punch a clear hole
    BOOL hasSelection = !IsRectEmpty(&g_selection.selectedRect) && 
                        (g_selection.state == SEL_DRAWING || g_selection.state == SEL_COMPLETE || 
                         g_selection.state == SEL_MOVING || g_selection.state == SEL_RESIZING);
    
    if (hasSelection) {
        // Convert screen coords to window coords
        int selLeft = g_selection.selectedRect.left - wndRect.left;
        int selTop = g_selection.selectedRect.top - wndRect.top;
        int selRight = g_selection.selectedRect.right - wndRect.left;
        int selBottom = g_selection.selectedRect.bottom - wndRect.top;
        
        // Clamp to window bounds
        if (selLeft < 0) selLeft = 0;
        if (selTop < 0) selTop = 0;
        if (selRight > width) selRight = width;
        if (selBottom > height) selBottom = height;
        
        // Clear the selection area (fully transparent)
        for (int y = selTop; y < selBottom; y++) {
            for (int x = selLeft; x < selRight; x++) {
                BYTE* pixel = lb.pixels + (y * width + x) * 4;
                pixel[0] = 0;
                pixel[1] = 0;
                pixel[2] = 0;
                pixel[3] = 0; // Fully transparent
            }
        }
        
        // Draw white dotted border around selection
        RECT borderRect = { selLeft, selTop, selRight, selBottom };
        DrawSelectionBorder(lb.memDC, &borderRect);
        
        // Draw resize handles when selection is complete
        if (g_selection.state == SEL_COMPLETE || g_selection.state == SEL_MOVING || g_selection.state == SEL_RESIZING) {
            HBRUSH whiteBrush = CreateSolidBrush(RGB(255, 255, 255));
            HBRUSH oldBrush = (HBRUSH)SelectObject(lb.memDC, whiteBrush);
            HPEN whitePen = CreatePen(PS_SOLID, 1, RGB(200, 200, 200));
            HPEN oldPen = (HPEN)SelectObject(lb.memDC, whitePen);
            
            int cx = (selLeft + selRight) / 2;
            int cy = (selTop + selBottom) / 2;
            int hs = HANDLE_SIZE / 2;
            
            // Corner handles
            Ellipse(lb.memDC, selLeft - hs, selTop - hs, selLeft + hs, selTop + hs);           // TL
            Ellipse(lb.memDC, selRight - hs, selTop - hs, selRight + hs, selTop + hs);         // TR
            Ellipse(lb.memDC, selLeft - hs, selBottom - hs, selLeft + hs, selBottom + hs);     // BL
            Ellipse(lb.memDC, selRight - hs, selBottom - hs, selRight + hs, selBottom + hs);   // BR
            
            // Edge handles
            Ellipse(lb.memDC, cx - hs, selTop - hs, cx + hs, selTop + hs);                     // T
            Ellipse(lb.memDC, cx - hs, selBottom - hs, cx + hs, selBottom + hs);               // B
            Ellipse(lb.memDC, selLeft - hs, cy - hs, selLeft + hs, cy + hs);                   // L
            Ellipse(lb.memDC, selRight - hs, cy - hs, selRight + hs, cy + hs);                 // R
            
            SelectObject(lb.memDC, oldBrush);
            SelectObject(lb.memDC, oldPen);
            DeleteObject(whiteBrush);
            DeleteObject(whitePen);
        }
    }
    
    // Apply to layered window and cleanup
    LayeredBitmap_Apply(&lb, g_overlayWnd, wndRect.left, wndRect.top);
    LayeredBitmap_Destroy(&lb);
}

// Hit test for resize handles - returns which handle is under the point
static HandlePosition HitTestHandle(POINT pt) {
    if (IsRectEmpty(&g_selection.selectedRect)) return HANDLE_NONE;
    
    int hs = HANDLE_SIZE;
    int cx = (g_selection.selectedRect.left + g_selection.selectedRect.right) / 2;
    int cy = (g_selection.selectedRect.top + g_selection.selectedRect.bottom) / 2;
    
    // Check corner handles first (higher priority)
    RECT handleRect;
    
    // Top-left
    SetRect(&handleRect, g_selection.selectedRect.left - hs, g_selection.selectedRect.top - hs, 
            g_selection.selectedRect.left + hs, g_selection.selectedRect.top + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_TL;
    
    // Top-right
    SetRect(&handleRect, g_selection.selectedRect.right - hs, g_selection.selectedRect.top - hs,
            g_selection.selectedRect.right + hs, g_selection.selectedRect.top + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_TR;
    
    // Bottom-left
    SetRect(&handleRect, g_selection.selectedRect.left - hs, g_selection.selectedRect.bottom - hs,
            g_selection.selectedRect.left + hs, g_selection.selectedRect.bottom + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_BL;
    
    // Bottom-right
    SetRect(&handleRect, g_selection.selectedRect.right - hs, g_selection.selectedRect.bottom - hs,
            g_selection.selectedRect.right + hs, g_selection.selectedRect.bottom + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_BR;
    
    // Edge handles
    // Top
    SetRect(&handleRect, cx - hs, g_selection.selectedRect.top - hs, cx + hs, g_selection.selectedRect.top + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_T;
    
    // Bottom
    SetRect(&handleRect, cx - hs, g_selection.selectedRect.bottom - hs, cx + hs, g_selection.selectedRect.bottom + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_B;
    
    // Left
    SetRect(&handleRect, g_selection.selectedRect.left - hs, cy - hs, g_selection.selectedRect.left + hs, cy + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_L;
    
    // Right
    SetRect(&handleRect, g_selection.selectedRect.right - hs, cy - hs, g_selection.selectedRect.right + hs, cy + hs);
    if (PtInRect(&handleRect, pt)) return HANDLE_R;
    
    return HANDLE_NONE;
}

// Check if point is inside the selection (for moving)
static BOOL PtInSelection(POINT pt) {
    return PtInRect(&g_selection.selectedRect, pt);
}

// Check if point is on the selection border (for moving with border hover)
static BOOL PtOnSelectionBorder(POINT pt) {
    if (IsRectEmpty(&g_selection.selectedRect)) return FALSE;
    
    int borderWidth = 8; // Width of the border hit zone
    
    // Create outer and inner rects
    RECT outer = g_selection.selectedRect;
    InflateRect(&outer, borderWidth, borderWidth);
    
    RECT inner = g_selection.selectedRect;
    InflateRect(&inner, -borderWidth, -borderWidth);
    
    // Point must be in outer but not in inner
    return PtInRect(&outer, pt) && !PtInRect(&inner, pt);
}

// Get cursor for current handle
static HCURSOR GetHandleCursor(HandlePosition handle) {
    switch (handle) {
        case HANDLE_TL: case HANDLE_BR: return LoadCursor(NULL, IDC_SIZENWSE);
        case HANDLE_TR: case HANDLE_BL: return LoadCursor(NULL, IDC_SIZENESW);
        case HANDLE_T: case HANDLE_B: return LoadCursor(NULL, IDC_SIZENS);
        case HANDLE_L: case HANDLE_R: return LoadCursor(NULL, IDC_SIZEWE);
        default: return LoadCursor(NULL, IDC_ARROW);
    }
}

// Show/hide the action toolbar (uses new action_toolbar module)
static void ShowActionToolbar(BOOL show) {
    if (show && !IsRectEmpty(&g_selection.selectedRect)) {
        int cx = (g_selection.selectedRect.left + g_selection.selectedRect.right) / 2;
        int posY = g_selection.selectedRect.bottom + 10;
        
        // Check if it would go off screen
        RECT screenRect;
        Capture_GetAllMonitorsBounds(&screenRect);
        if (posY + 40 > screenRect.bottom - 20) {
            posY = g_selection.selectedRect.top - 40 - 10;
        }
        
        ActionToolbar_Show(cx, posY);
    } else {
        ActionToolbar_Hide();
    }
}

// ============================================================================
// Action Toolbar Callbacks
// ============================================================================

static void ActionToolbar_OnMinimize(void) {
    // Hide toolbar and selection, minimize to tray
    ActionToolbar_Hide();
    ShowWindow(g_overlayWnd, SW_HIDE);
    g_selection.state = SEL_NONE;
    SetRectEmpty(&g_selection.selectedRect);
    InterlockedExchange(&g_isSelecting, FALSE);
    TrayIcon_Minimize(g_controlWnd, g_overlayWnd, g_windows.settingsWnd);
}

static void ActionToolbar_OnRecord(void) {
    Overlay_StartRecording();
}

static void DismissCaptureSelection(void) {
    ActionToolbar_Hide();
    if (g_overlayWnd) ShowWindow(g_overlayWnd, SW_HIDE);
    g_selection.state = SEL_NONE;
    SetRectEmpty(&g_selection.selectedRect);
    InterlockedExchange(&g_isSelecting, FALSE);
    g_currentMode = MODE_NONE;
    if (g_controlWnd) {
        ShowWindow(g_controlWnd, SW_SHOW);
        InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_AREA), NULL, TRUE);
        InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_WINDOW), NULL, TRUE);
        InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_MONITOR), NULL, TRUE);
    }
    Logger_Log("cancelled capture selection\n");
}

static void HandleOverlayCancel(void) {
    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
        Overlay_StopRecording();
        return;
    }
    if (g_selection.state == SEL_DRAWING ||
        g_selection.state == SEL_MOVING ||
        g_selection.state == SEL_RESIZING) {
        ReleaseCapture();
        g_selection.state = SEL_NONE;
        SetRectEmpty(&g_selection.selectedRect);
        UpdateOverlayBitmap();
        ShowActionToolbar(FALSE);
        return;
    }
    if (g_selection.state == SEL_COMPLETE) {
        g_selection.state = SEL_NONE;
        SetRectEmpty(&g_selection.selectedRect);
        UpdateOverlayBitmap();
        ShowActionToolbar(FALSE);
        return;
    }
    DismissCaptureSelection();
}

static void ActionToolbar_OnClose(void) {
    DismissCaptureSelection();
}

#define SETTINGS_BAR_GAP 5

static RECT s_barDragStart;

static POINT DefaultBarPos(void) {
    MONITORINFO mi = { sizeof(mi) };
    POINT at;
    GetMonitorInfo(MonitorFromPoint((POINT){0,0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    at.x = (mi.rcMonitor.left + mi.rcMonitor.right) / 2 - CONTROL_PANEL_WIDTH / 2;
    at.y = mi.rcMonitor.top + 80;
    return at;
}

static BOOL BarPosIsReachable(int x, int y) {
    POINT centre = { x + CONTROL_PANEL_WIDTH / 2, y + CONTROL_PANEL_HEIGHT / 2 };
    return MonitorFromPoint(centre, MONITOR_DEFAULTTONULL) != NULL;
}

/* The saved position stays in the config when its monitor is missing, so the
 * bar returns there once the monitor is back. */
static POINT StartupBarPos(void) {
    if (g_config.barPlaced && BarPosIsReachable(g_config.barX, g_config.barY)) {
        return (POINT){ g_config.barX, g_config.barY };
    }
    return DefaultBarPos();
}

void Overlay_PlaceSettings(HWND settings) {
    RECT bar, dlg;
    MONITORINFO mi = { sizeof(mi) };
    POINT at;
    if (!settings || !g_controlWnd) return;
    if (!GetWindowRect(g_controlWnd, &bar) || !GetWindowRect(settings, &dlg)) return;
    if (!GetMonitorInfo(MonitorFromRect(&bar, MONITOR_DEFAULTTONEAREST), &mi)) return;
    at = Util_PlaceByAnchor(bar, dlg.right - dlg.left, dlg.bottom - dlg.top, mi.rcWork, SETTINGS_BAR_GAP);
    if (at.x != dlg.left || at.y != dlg.top) {
        SetWindowPos(settings, NULL, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

static void OpenSettingsByBar(void) {
    RECT bar;
    GetWindowRect(g_controlWnd, &bar);
    g_windows.settingsWnd = SettingsDialog_ShowAt(g_windows.hInstance,
                                                  (bar.left + bar.right - SETTINGS_WIDTH) / 2,
                                                  bar.bottom + SETTINGS_BAR_GAP);
    Overlay_PlaceSettings(g_windows.settingsWnd);
}

/* The buttons cover most of the bar, so the click is taken before a button
 * sees it and handed to the system as a caption drag. */
BOOL Overlay_BeginBarDrag(const MSG* msg) {
    if (msg->message != WM_LBUTTONDOWN || !(msg->wParam & MK_CONTROL)) return FALSE;
    if (!g_controlWnd || (msg->hwnd != g_controlWnd && !IsChild(g_controlWnd, msg->hwnd))) return FALSE;
    SendMessage(g_controlWnd, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(msg->pt.x, msg->pt.y));
    return TRUE;
}

void Overlay_ResetBarPosition(void) {
    POINT at = DefaultBarPos();
    g_config.barPlaced = FALSE;
    Config_Save(&g_config);
    SetWindowPos(g_controlWnd, NULL, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    Logger_Log("Control bar reset to %ld,%ld\n", at.x, at.y);
}

static void ActionToolbar_OnSettings(void) {
    // Hide toolbar and selection, show settings
    ActionToolbar_Hide();
    ShowWindow(g_overlayWnd, SW_HIDE);
    g_selection.state = SEL_NONE;
    SetRectEmpty(&g_selection.selectedRect);
    InterlockedExchange(&g_isSelecting, FALSE);
    
    // Open settings window centered on control panel
    SettingsDialog_Close();  // Close if already open
    
    ShowWindow(g_controlWnd, SW_SHOW);
    
    OpenSettingsByBar();
}

// Timer text for display
static char g_timerText[64] = "00:00";

// Replay save context for sidecar writing
static ULONGLONG g_replaySaveRequestMs = 0;

// The clip a save-key press or an auto-clip is waiting to write. UI thread only.
static ClipRequest g_clip;

// Debounce flag: gates both save keys and auto-clip save paths
// against concurrent ReplayBuffer_SaveAsync calls that deadlock the BUFFER thread.
// Set before SaveAsync, cleared on WM_REPLAY_SAVE_COMPLETE / WM_AUTOCLIP_SAVE_COMPLETE.
static volatile LONG g_replaySaveInFlight = 0;

static BOOL ProcessBaseNameFromPid(DWORD pid, char* outBuf, int outSize)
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

static BOOL IsShellWindowClass(const char* cls)
{
    static const char* const SHELL_CLASSES[] = {
        "Progman", "WorkerW", "Shell_TrayWnd", "Shell_SecondaryTrayWnd"
    };
    int i;
    for (i = 0; i < (int)(sizeof(SHELL_CLASSES) / sizeof(SHELL_CLASSES[0])); i++) {
        if (strcmp(cls, SHELL_CLASSES[i]) == 0) return TRUE;
    }
    return FALSE;
}

static void FillClipWindow(HWND hwnd, HWND foreground, ClipWindow* win)
{
    char cls[64];
    DWORD cloaked = 0;
    LONG_PTR ex = GetWindowLongPtr(hwnd, GWL_EXSTYLE);

    ZeroMemory(win, sizeof(*win));
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                     &win->frame, sizeof(win->frame)))) {
        GetWindowRect(hwnd, &win->frame);
    }
    GetWindowThreadProcessId(hwnd, &win->processId);
    if (hwnd == foreground) win->flags |= CLIP_WIN_FOREGROUND;
    if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) win->flags |= CLIP_WIN_VISIBLE;
    if (ex & WS_EX_TOOLWINDOW) win->flags |= CLIP_WIN_TOOL;
    if (ex & WS_EX_NOACTIVATE) win->flags |= CLIP_WIN_NOACTIVATE;
    if (ex & WS_EX_TRANSPARENT) win->flags |= CLIP_WIN_CLICKTHRU;
    if (GetWindowTextLengthW(hwnd) == 0) win->flags |= CLIP_WIN_UNTITLED;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked) {
        win->flags |= CLIP_WIN_CLOAKED;
    }
    if (GetClassNameA(hwnd, cls, sizeof(cls)) > 0 && IsShellWindowClass(cls)) {
        win->flags |= CLIP_WIN_SHELL;
    }
}

typedef struct {
    ClipWindow* wins;
    int count;
    int cap;
    HWND foreground;
    BOOL truncated;
} ClipWindowList;

static BOOL CALLBACK CollectClipWindows(HWND hwnd, LPARAM lp)
{
    ClipWindowList* list = (ClipWindowList*)lp;
    if (list->count == list->cap) {
        int cap = list->cap ? list->cap * 2 : 512;
        ClipWindow* grown = (ClipWindow*)realloc(list->wins, (size_t)cap * sizeof(ClipWindow));
        if (!grown) {
            list->truncated = TRUE;
            return FALSE;
        }
        list->wins = grown;
        list->cap = cap;
    }
    FillClipWindow(hwnd, list->foreground, &list->wins[list->count]);
    list->count++;
    return TRUE;
}

/* The profile for a save-key press: the game in the capture area, Default
 * when none matches. outBuf gets the clip's file name tag and process the
 * picked process name, both empty when nothing was picked. */
static GameProfile* ResolveClipGameName(char* outBuf, int outSize, char* process, int processSize)
{
    RECT capture;
    ClipWindowList list = {0};
    char fgBase[64] = {0};
    char topBase[64] = {0};
    char chosenBase[64] = {0};
    int bufMonIdx = g_replayBuffer.monitorIndex;
    int fgIndex = -1;
    int top;
    int chosen;
    int i;

    LWSR_ASSERT(outBuf != NULL && outSize > 0 && process != NULL && processSize > 0);
    outBuf[0] = '\0';
    process[0] = '\0';

    if (!ReplayBuffer_CopyRecordedRect(&g_replayBuffer, &capture)) {
        Logger_Log("Manual clip resolve: buffer_monitor=%d capture=none chosen='<none>'\n", bufMonIdx);
        return GameProfile_Default();
    }

    list.foreground = GetForegroundWindow();
    EnumWindows(CollectClipWindows, (LPARAM)&list);
    if (list.truncated) {
        Logger_Log("Manual clip resolve: window list truncated at %d\n", list.count);
    }

    chosen = Util_PickClipWindow(list.wins, list.count, capture, GetCurrentProcessId());
    for (i = 0; i < list.count; i++) {
        if (list.wins[i].flags & CLIP_WIN_FOREGROUND) {
            fgIndex = i;
            list.wins[i].flags &= ~CLIP_WIN_FOREGROUND;
        }
    }
    top = Util_PickClipWindow(list.wins, list.count, capture, GetCurrentProcessId());

    if (fgIndex >= 0) ProcessBaseNameFromPid(list.wins[fgIndex].processId, fgBase, sizeof(fgBase));
    if (top >= 0) ProcessBaseNameFromPid(list.wins[top].processId, topBase, sizeof(topBase));
    if (chosen >= 0) ProcessBaseNameFromPid(list.wins[chosen].processId, chosenBase, sizeof(chosenBase));
    free(list.wins);

    Logger_Log("Manual clip resolve: buffer_monitor=%d capture=%ld,%ld,%ld,%ld foreground='%s' top='%s' chosen='%s' source=%s\n",
               bufMonIdx,
               capture.left, capture.top, capture.right, capture.bottom,
               fgBase[0] ? fgBase : "<none>",
               topBase[0] ? topBase : "<none>",
               chosenBase[0] ? chosenBase : "<none>",
               chosen < 0 ? "none" : (chosen == fgIndex ? "foreground" : "visible-window"));

    GameProfile* profile = chosenBase[0] ? GameProfile_FindByExe(chosenBase) : NULL;
    if (chosenBase[0]) {
        /* A detection profile names the folder, as in 1.5.0; any other keeps
         * the process name, so existing folders keep filling. */
        BOOL named = profile && profile->hasDetection;
        strncpy(outBuf, named ? profile->displayName : chosenBase, outSize - 1);
        outBuf[outSize - 1] = '\0';
        strncpy(process, chosenBase, processSize - 1);
        process[processSize - 1] = '\0';
        Logger_Log("Manual clip tag: '%s'%s\n", outBuf, named ? " (profile match)" : "");
    }
    return profile ? profile : GameProfile_Default();
}

/*
 * Build a save path with game subfolder: savePath\GameName\prefix_GameName_timestamp.mp4
 * Falls back to savePath\prefix_timestamp.mp4 if no game name.
 */
static void BuildGameSavePath(char* outPath, int outSize, const char* prefix,
                              const char* gameName)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    
    if (gameName && gameName[0] != '\0') {
        char folder[MAX_PATH];
        snprintf(folder, sizeof(folder), "%s\\%s", g_config.savePath, gameName);
        snprintf(outPath, outSize, "%s\\%s_%04d%02d%02d_%02d%02d%02d.mp4",
            folder, gameName,
            (int)st.wYear, (int)st.wMonth, (int)st.wDay,
            (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
    } else {
        snprintf(outPath, outSize, "%s\\%s_%04d%02d%02d_%02d%02d%02d.mp4",
            g_config.savePath, prefix,
            (int)st.wYear, (int)st.wMonth, (int)st.wDay,
            (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
    }
}

static void RefuseSaveKey(const char* text) {
    MessageBeep(MB_ICONWARNING);
    Notice_Show(NOTICE_FAILURE, text);
}

static void NoticeAutoClipDropped(const char* reason) {
    char line[192];
    LWSR_ASSERT(reason != NULL);
    if (!reason) return;
    snprintf(line, sizeof(line), "%s %s", NOTICE_TEXT_AUTOCLIP_DROPPED, reason);
    Notice_Show(NOTICE_FAILURE, line);
}

static void ShowSaveRefusal(ReplaySaveStatus result, BOOL autoClip) {
    const char* text = Notice_SaveResultText(result);
    LWSR_ASSERT(text != NULL);
    if (!text) return;
    if (autoClip) NoticeAutoClipDropped(text);
    else RefuseSaveKey(text);
}

static void ShowClipSavedNotice(const char* fmt, const ReplaySaveResult* saved) {
    const char* name = "clip";
    char line[192];
    int secs = 0;
    if (saved) {
        const char* slash = strrchr(saved->path, '\\');
        name = (slash && slash[1]) ? slash + 1 : saved->path;
        secs = (int)((saved->clipMs + 500) / 1000);
    }
    snprintf(line, sizeof(line), fmt, secs, name);
    Notice_Show(NOTICE_SUCCESS, line);
}

static BOOL SaveFolderExists(void) {
    DWORD attr;
    if (!g_config.savePath[0]) return FALSE;
    attr = GetFileAttributesA(g_config.savePath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* The short-clip key: maxSeconds now, independent of any pending clip. */
static void StartManualSave(HWND hwnd, const char* source, int maxSeconds) {
    ReplaySaveStatus result;
    char gameName[64];
    char process[64];
    char filename[MAX_PATH];

    Logger_Log("%s matched, isBuffering=%d, bufferReady=%d\n",
               source, g_replayBuffer.isBuffering, g_replayBuffer.bufferReady);
    if (InterlockedCompareExchange(&g_replaySaveInFlight, 1, 0) != 0) {
        Logger_Log("Save key ignored: replay save already in flight (source=%s)\n", source);
        ShowSaveRefusal(REPLAY_SAVE_ALREADY_WRITING, FALSE);
        return;
    }

    ResolveClipGameName(gameName, sizeof(gameName), process, sizeof(process));
    BuildGameSavePath(filename, sizeof(filename), "Replay", gameName);
    if (!SaveFolderExists()) {
        Logger_Log("Save folder is missing: %s\n", g_config.savePath);
        InterlockedExchange(&g_replaySaveInFlight, 0);
        RefuseSaveKey(NOTICE_TEXT_FOLDER);
        return;
    }

    g_replaySaveRequestMs = GetTickCount64();
    Logger_Log("Generated filename: %s (max %d s, 0 = whole buffer)\n", filename, maxSeconds);

    result = ReplayBuffer_SaveAsync(&g_replayBuffer, filename, maxSeconds, hwnd, WM_REPLAY_SAVE_COMPLETE);
    if (result != REPLAY_SAVE_STARTED) {
        Logger_Log("Failed to start async save (source=%s) result=%d\n", source, (int)result);
        InterlockedExchange(&g_replaySaveInFlight, 0);
        ShowSaveRefusal(result, FALSE);
        return;
    }
    Logger_Log("Async save started (source=%s)\n", source);
    Notice_Show(NOTICE_SUCCESS, NOTICE_TEXT_SAVING);
}

/* A rising chirp that is none of the Windows sounds the app plays, so a
 * press that waits is heard at the press. Built once; PlaySound reads the
 * static buffer asynchronously. */
static void PlayWaitTone(void) {
    enum { RATE = 22050, SAMPLES = RATE * 70 / 1000, DATA = SAMPLES * 2 };
    static BYTE wav[44 + DATA];
    static BOOL built = FALSE;
    if (!built) {
        const DWORD header[] = {
            0x46464952, 36 + DATA, 0x45564157, 0x20746D66, 16,
            0x00010001, RATE, RATE * 2, 0x00100002, 0x61746164, DATA
        };
        double phase = 0.0;
        memcpy(wav, header, sizeof(header));
        for (int i = 0; i < SAMPLES; i++) {
            double t = (double)i / SAMPLES;
            short v = (short)(9000.0 * sin(3.14159265358979 * t) * sin(phase));
            phase += 2.0 * 3.14159265358979 * (880.0 + 660.0 * t) / RATE;
            memcpy(&wav[44 + 2 * i], &v, sizeof(v));
        }
        built = TRUE;
    }
    PlaySoundA((LPCSTR)wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

/* "<game>: <what> in N s", or "<What> in N s" when game is NULL. */
static void ShowWaitNotice(const char* game, const char* what, ULONGLONG msLeft) {
    char line[160];
    int secs = (int)((msLeft + 999) / 1000);
    if (game) {
        snprintf(line, sizeof(line), "%s: %s in %d s", game, what, secs);
    } else {
        snprintf(line, sizeof(line), "%c%s in %d s", (char)toupper((unsigned char)what[0]), what + 1, secs);
    }
    Notice_Show(NOTICE_SUCCESS, line);
}

/* Write the pending clip now. bufferStopping: the buffer is about to stop,
 * so there is no later chance. Otherwise a save refused because another clip
 * is being written retries until the first trigger leaves the buffer. */
static void WriteDueClip(HWND hwnd, BOOL bufferStopping) {
    ReplaySaveStatus result = REPLAY_SAVE_ALREADY_WRITING;
    char filename[MAX_PATH];
    ULONGLONG now;
    int seconds;
    BOOL manual;

    KillTimer(hwnd, ID_TIMER_CLIP_DUE);
    if (g_clip.state != CLIP_PENDING) return;
    now = GetTickCount64();
    manual = g_clip.manual;
    seconds = ClipRequest_Seconds(&g_clip, g_replayBuffer.durationSeconds, now);

    if (!SaveFolderExists()) {
        Logger_Log("Clip: save folder is missing: %s\n", g_config.savePath);
        ClipRequest_Clear(&g_clip);
        if (manual) RefuseSaveKey(NOTICE_TEXT_FOLDER);
        else NoticeAutoClipDropped(NOTICE_TEXT_FOLDER);
        return;
    }
    if (InterlockedCompareExchange(&g_replaySaveInFlight, 1, 0) == 0) {
        BuildGameSavePath(filename, sizeof(filename), manual ? "Replay" : "AutoClip", g_clip.name);
        g_replaySaveRequestMs = now;
        result = ReplayBuffer_SaveAsync(&g_replayBuffer, filename, seconds, hwnd,
                                        manual ? WM_REPLAY_SAVE_COMPLETE : WM_AUTOCLIP_SAVE_COMPLETE);
        if (result != REPLAY_SAVE_STARTED) InterlockedExchange(&g_replaySaveInFlight, 0);
    }

    if (result == REPLAY_SAVE_STARTED) {
        Logger_Log("Clip save started (%s, %d s%s): %s\n", manual ? "save key" : "auto-clip",
                   seconds, bufferStopping ? ", buffer stopping" : "", filename);
        ClipRequest_Clear(&g_clip);
        if (!manual) {
            DebugConsole_Print("SAVING: %s\n", filename);
            Border_FlashColor(0, 255, 100);
        }
        Notice_Show(NOTICE_SUCCESS, manual ? NOTICE_TEXT_SAVING : NOTICE_TEXT_AUTOCLIP_SAVING);
        return;
    }
    if (result == REPLAY_SAVE_ALREADY_WRITING && !bufferStopping &&
        !ClipRequest_Expired(&g_clip, g_replayBuffer.durationSeconds, now)) {
        Logger_Log("Clip: another clip is being written, retry in %d ms\n", CLIP_RETRY_MS);
        SetTimer(hwnd, ID_TIMER_CLIP_DUE, CLIP_RETRY_MS, NULL);
        return;
    }

    Logger_Log("Clip not saved: result=%d%s\n", (int)result, bufferStopping ? " (buffer stopping)" : "");
    ClipRequest_Clear(&g_clip);
    if (bufferStopping || result == REPLAY_SAVE_ALREADY_WRITING) {
        PlaySound(TEXT("SystemHand"), NULL, SND_ALIAS | SND_ASYNC);
        Notice_Show(NOTICE_FAILURE, bufferStopping ? NOTICE_TEXT_CLIP_STOPPED : NOTICE_TEXT_CLIP_TOO_LONG);
    } else {
        ShowSaveRefusal(result, !manual);
    }
}

void Overlay_FlushPendingClip(void) {
    if (g_clip.state != CLIP_PENDING) return;
    Logger_Log("Clip: the replay buffer is stopping, writing the pending clip now\n");
    WriteDueClip(g_controlWnd, TRUE);
}

/* One trigger of the profile clip: a save-key press or an auto-clip. game
 * names the profile in the notice; NULL for Default. */
static void TriggerClip(HWND hwnd, ClipTrigger kind, const char* profileId, const char* game,
                        int beforeSec, int afterSec, const char* fileTag, const char* process) {
    ULONGLONG now = GetTickCount64();
    BOOL wasManual = g_clip.state == CLIP_PENDING && g_clip.manual;
    ClipJoin join = ClipRequest_OnTrigger(&g_clip, kind, beforeSec, afterSec, fileTag, now);
    ULONGLONG msLeft = ClipRequest_MsLeft(&g_clip, now);

    Logger_Log("Clip trigger: kind=%s profile=%s before=%d after=%d process='%s' %s, due in %llu ms\n",
               kind == CLIP_TRIGGER_SAVE_KEY ? "save-key" : "auto-clip", profileId,
               beforeSec, afterSec, process, join == CLIP_STARTED ? "started" : "joined", msLeft);
    if (msLeft == 0) {
        WriteDueClip(hwnd, FALSE);
        return;
    }
    SetTimer(hwnd, ID_TIMER_CLIP_DUE, (UINT)msLeft, NULL);

    if (kind == CLIP_TRIGGER_AUTO_CLIP) {
        DebugConsole_Print("  Saving in %llu ms\n", msLeft);
        if (join == CLIP_STARTED) ShowWaitNotice(NOTICE_WAIT_AUTOCLIP_GAME, NOTICE_WAIT_SAVING, msLeft);
        return;
    }
    PlayWaitTone();
    ShowWaitNotice(game, join == CLIP_STARTED ? NOTICE_WAIT_SAVING
                         : (wasManual ? NOTICE_WAIT_EXTENDED : NOTICE_WAIT_JOINED), msLeft);
}

static void OnSaveKey(HWND hwnd) {
    ReplaySaveStatus ready = ReplayBuffer_SaveReadiness(&g_replayBuffer);
    char fileTag[64];
    char process[64];
    GameProfile* profile;

    Logger_Log("HOTKEY_REPLAY_SAVE matched, isBuffering=%d, bufferReady=%d\n",
               g_replayBuffer.isBuffering, g_replayBuffer.bufferReady);
    if (ready != REPLAY_SAVE_STARTED) {
        ShowSaveRefusal(ready, FALSE);
        return;
    }
    if (!SaveFolderExists()) {
        Logger_Log("Save folder is missing: %s\n", g_config.savePath);
        RefuseSaveKey(NOTICE_TEXT_FOLDER);
        return;
    }
    profile = ResolveClipGameName(fileTag, sizeof(fileTag), process, sizeof(process));
    TriggerClip(hwnd, CLIP_TRIGGER_SAVE_KEY, profile->id,
                profile == GameProfile_Default() ? NULL : profile->displayName,
                profile->clipBeforeSec, profile->clipAfterSec, fileTag, process);
}

// Update timer display text
static void UpdateTimerDisplay(void) {
    // Thread-safe check - use Recording_IsActive instead of raw flag
    if (!g_windows.recordingPanel || !Recording_IsActive(&g_recording)) return;
    
    // Use Recording_GetElapsedMs for timer display
    ULONGLONG elapsed = Recording_GetElapsedMs(&g_recording);
    int secs = (int)((elapsed / 1000) % 60);
    int mins = (int)((elapsed / 60000) % 60);
    int hours = (int)(elapsed / 3600000);
    
    char timeBuf[32];
    if (hours > 0) {
        snprintf(timeBuf, sizeof(timeBuf), "%d:%02d:%02d", hours, mins, secs);
    } else {
        snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d", mins, secs);
    }
    
    /* Append marker count if any */
    int markerCount = Markers_GetCount(&g_recording.markers);
    if (markerCount > 0) {
        snprintf(g_timerText, sizeof(g_timerText), "%s  M:%d", timeBuf, markerCount);
    } else {
        strncpy(g_timerText, timeBuf, sizeof(g_timerText) - 1);
        g_timerText[sizeof(g_timerText) - 1] = '\0';
    }
    
    // Trigger repaint of recording panel
    InvalidateRect(g_windows.recordingPanel, NULL, FALSE);
}

BOOL Overlay_Create(HINSTANCE hInstance) {
    if (!hInstance) return FALSE;
    
    g_taskbarCreatedMsg = RegisterWindowMessageA("TaskbarCreated");
    g_windows.hInstance = hInstance;
    Recording_Init(&g_recording);
    
    // GDI+ is now initialized globally via g_gdip in main.c
    
    // Initialize common controls (including trackbar)
    INITCOMMONCONTROLSEX icex = { sizeof(icex), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&icex);
    
    // Register overlay window class
    WNDCLASSEXA wcOverlay = {0};
    wcOverlay.cbSize = sizeof(wcOverlay);
    wcOverlay.style = CS_HREDRAW | CS_VREDRAW;
    wcOverlay.lpfnWndProc = OverlayWndProc;
    wcOverlay.hInstance = hInstance;
    wcOverlay.hCursor = LoadCursor(NULL, IDC_CROSS);
    wcOverlay.hbrBackground = NULL; // Transparent
    wcOverlay.lpszClassName = "LWSROverlay";
    RegisterClassExA(&wcOverlay);
    
    // Register control panel class
    WNDCLASSEXA wcControl = {0};
    wcControl.cbSize = sizeof(wcControl);
    wcControl.style = CS_HREDRAW | CS_VREDRAW;
    wcControl.lpfnWndProc = ControlWndProc;
    wcControl.hInstance = hInstance;
    wcControl.hCursor = LoadCursor(NULL, IDC_ARROW);
    wcControl.hbrBackground = (HBRUSH)(COLOR_3DFACE + 1);
    wcControl.lpszClassName = "LWSRControl";
    RegisterClassExA(&wcControl);
    
    // Register settings window class (from settings_dialog module)
    SettingsDialog_Register(hInstance);
    SettingsDialog_SetExternalHandle(&g_windows.settingsWnd);
    
    // Register crosshair window class
    WNDCLASSEXA wcCross = {0};
    wcCross.cbSize = sizeof(wcCross);
    wcCross.style = CS_HREDRAW | CS_VREDRAW;
    wcCross.lpfnWndProc = CrosshairWndProc;
    wcCross.hInstance = hInstance;
    wcCross.hCursor = LoadCursor(NULL, IDC_CROSS);
    wcCross.hbrBackground = NULL;
    wcCross.lpszClassName = "LWSRCrosshair";
    RegisterClassExA(&wcCross);
    
    // Initialize new action toolbar module
    ActionToolbar_Init(hInstance);
    ActionToolbar_SetCallbacks(ActionToolbar_OnMinimize, ActionToolbar_OnRecord, 
                               ActionToolbar_OnClose, ActionToolbar_OnSettings);
    
    // Initialize border module
    Border_Init(hInstance);
    
    // Get virtual screen bounds (all monitors)
    int vsX = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vsY = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vsW = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vsH = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    
    // Create overlay window (fullscreen, layered for per-pixel alpha)
    g_overlayWnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        "LWSROverlay",
        NULL,
        WS_POPUP,
        vsX, vsY, vsW, vsH,
        NULL, NULL, hInstance, NULL
    );
    
    if (!g_overlayWnd) {
        return FALSE;
    }
    
    // Initial overlay bitmap will be set by UpdateOverlayBitmap when mode is selected
    
    // Create control panel (top center) - Windows 11 Snipping Tool style
    POINT panel = StartupBarPos();
    
    g_controlWnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        "LWSRControl",
        NULL,
        WS_POPUP | WS_VISIBLE,
        panel.x, panel.y,
        CONTROL_PANEL_WIDTH, CONTROL_PANEL_HEIGHT,
        NULL, NULL, hInstance, NULL
    );
    
    if (!g_controlWnd) {
        DestroyWindow(g_overlayWnd);
        g_overlayWnd = NULL;
        return FALSE;
    }
    
    // Apply smooth rounded corners using DWM (Windows 11+)
    ApplyRoundedCorners(g_controlWnd);
    
    // Create crosshair indicator window
    g_windows.crosshairWnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW,
        "LWSRCrosshair",
        NULL,
        WS_POPUP,
        -9999, -9999, CROSSHAIR_SIZE, CROSSHAIR_SIZE,  // Start off-screen
        NULL, NULL, hInstance, NULL
    );
    
    if (!g_windows.crosshairWnd) {
        DestroyWindow(g_controlWnd);
        g_controlWnd = NULL;
        DestroyWindow(g_overlayWnd);
        g_overlayWnd = NULL;
        return FALSE;
    }
    
    SetLayeredWindowAttributes(g_windows.crosshairWnd, RGB(0, 0, 0), 200, LWA_ALPHA);
    
    // Action toolbar is now managed by action_toolbar module
    
    // Don't show overlay or crosshair initially - only when mode is selected
    InterlockedExchange(&g_isSelecting, FALSE);
    g_selection.state = SEL_NONE;
    
    // Only show the control panel at startup
    UpdateWindow(g_controlWnd);
    
    // Add system tray icon (always visible)
    TrayIcon_Add(g_controlWnd);
    
    return TRUE;
}

void Overlay_Destroy(void) {
    Overlay_FlushPendingClip();
    // Remove tray icon
    TrayIcon_Remove();
    // Thread-safe check
    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
        Overlay_StopRecording();
    }
    Recording_Shutdown(&g_recording);
    
    // GDI+ is now shut down globally via g_gdip in main.c
    
    if (g_windows.crosshairWnd) {
        DestroyWindow(g_windows.crosshairWnd);
        g_windows.crosshairWnd = NULL;
    }
    
    if (g_windows.settingsWnd) {
        // Stop the buffer first so the settings close cannot schedule a replay reload
        ReplayBuffer_Stop(&g_replayBuffer);
        SettingsDialog_Close();
    }
    
    // Shutdown action toolbar module
    ActionToolbar_Shutdown();
    
    if (g_windows.recordingPanel) {
        DestroyWindow(g_windows.recordingPanel);
        g_windows.recordingPanel = NULL;
    }
    
    // Shutdown border module
    Border_Shutdown();
    Notice_Shutdown();
    
    if (g_controlWnd) {
        DestroyWindow(g_controlWnd);
        g_controlWnd = NULL;
    }
    
    if (g_overlayWnd) {
        DestroyWindow(g_overlayWnd);
        g_overlayWnd = NULL;
    }
}

static void Overlay_SetMode(CaptureMode mode) {
    g_currentMode = mode;
    InterlockedExchange(&g_isSelecting, TRUE);
    g_selection.state = SEL_NONE;
    SetRectEmpty(&g_selection.selectedRect);
    ShowActionToolbar(FALSE);
    
    // Update overlay based on mode
    if (mode == MODE_AREA || mode == MODE_WINDOW || mode == MODE_MONITOR) {
        // Show overlay with dark tint
        UpdateOverlayBitmap();
        ShowWindow(g_overlayWnd, SW_SHOW);
        
        // Make sure control panel stays on top of overlay
        SetWindowPos(g_overlayWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(g_controlWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetForegroundWindow(g_overlayWnd);
    } else if (mode == MODE_NONE) {
        // Hide overlay
        ShowWindow(g_overlayWnd, SW_HIDE);
    }
    
    InvalidateRect(g_overlayWnd, NULL, TRUE);
}

/*
 * Overlay_StartRecording - Start recording with UI updates
 * Delegates actual recording lifecycle to recording.c
 */
static void Overlay_StartRecording(void) {
    // Check if already recording
    if (Recording_IsActive(&g_recording)) return;
    if (IsRectEmpty(&g_selection.selectedRect)) return;
    
    // The buffer thread owns g_capture and NVENC while it runs
    if (g_replayBuffer.isBuffering) {
        MessageBoxW(g_controlWnd,
            L"Cannot start recording while replay buffer is running.\n\n"
            L"Please disable the replay buffer in Settings > Video\n"
            L"before starting a manual recording.",
            L"Recording Unavailable",
            MB_OK | MB_ICONINFORMATION);
        return;
    }
    
    // Set capture region
    if (!Capture_SetRegion(&g_capture, g_selection.selectedRect)) {
        MessageBoxA(NULL, "Failed to set capture region", "Error", MB_OK | MB_ICONERROR);
        return;
    }
    
    // Validate dimensions
    if (g_capture.captureWidth < 16 || g_capture.captureHeight < 16) {
        MessageBoxA(NULL, "Capture area too small", "Error", MB_OK | MB_ICONERROR);
        return;
    }
    
    // Generate output filename
    char outputPath[MAX_PATH];
    Util_GenerateRecordingFilename(outputPath, MAX_PATH, 
                             g_config.savePath, g_config.outputFormat);
    
    // Clear markers for new recording session
    Markers_Init(&g_recording.markers);
    
    // Start recording via recording.c
    if (!Recording_Start(&g_recording, &g_capture, &g_config, outputPath)) {
        char errMsg[512];
        snprintf(errMsg, sizeof(errMsg), 
            "Failed to start recording.\nPath: %s\nSize: %dx%d",
            outputPath, g_capture.captureWidth, g_capture.captureHeight);
        MessageBoxA(NULL, errMsg, "Error", MB_OK | MB_ICONERROR);
        return;
    }
    
    // --- UI updates (overlay-specific) ---
    
    // Hide selection UI (but keep control bar visible)
    ShowWindow(g_overlayWnd, SW_HIDE);
    ShowWindow(g_windows.crosshairWnd, SW_HIDE);
    ActionToolbar_Hide();
    
    // Update global recording flag for other modules
    InterlockedExchange(&g_isRecording, TRUE);
    InterlockedExchange(&g_isSelecting, FALSE);
    
    // Remember which mode started recording (for UI button state)
    g_recordingUI.recordingMode = g_currentMode;
    strncpy(g_timerText, "00:00", sizeof(g_timerText) - 1);
    g_timerText[sizeof(g_timerText) - 1] = '\0';
    
    // Show recording border if enabled
    if (g_config.showRecordingBorder) {
        Border_Show(g_selection.selectedRect);
    }
    
    // Update control panel to show inline timer/stop
    Overlay_SetRecordingState(TRUE);
    
    // Start time limit timer if configured
    if (g_config.maxRecordingSeconds > 0) {
        SetTimer(g_controlWnd, ID_TIMER_LIMIT, 
                 g_config.maxRecordingSeconds * 1000, NULL);
    }
}

/*
 * Overlay_StopRecording - Stop recording with UI updates
 * Delegates actual recording lifecycle to recording.c
 */
static void Overlay_StopRecording(void) {
    // Check if not recording
    if (!Recording_IsActive(&g_recording)) return;
    
    // Stop recording via recording.c (blocks until finalized)
    Recording_Stop(&g_recording);
    
    // Write marker sidecar file if any markers were placed
    if (Markers_GetCount(&g_recording.markers) > 0) {
        ULONGLONG endMs = GetTickCount64();
        Markers_WriteSidecar(&g_recording.markers, g_recording.outputPath,
                             g_recording.startTime, endMs);
    }
    
    // --- UI updates (overlay-specific) ---
    
    // Update global recording flag
    InterlockedExchange(&g_isRecording, FALSE);
    
    // Hide recording border
    Border_Hide();
    
    // Stop timers
    KillTimer(g_controlWnd, ID_TIMER_DISPLAY);
    KillTimer(g_controlWnd, ID_TIMER_LIMIT);
    
    // Restore control bar to normal state
    Overlay_SetRecordingState(FALSE);
    
    // Save config with last capture rect
    g_config.lastCaptureRect = g_selection.selectedRect;
    g_config.lastMode = g_currentMode;
    Config_Save(&g_config);
    
    // Show control bar
    ShowWindow(g_controlWnd, SW_SHOW);
}

static void Overlay_SetRecordingState(BOOL isRecording) {
    if (isRecording) {
        // Get button positions based on recording mode (stored in UI context)
        HWND modeBtn = NULL;
        RECT btnRect = {0};
        
        switch (g_recordingUI.recordingMode) {
            case MODE_AREA:
                modeBtn = GetDlgItem(g_controlWnd, ID_MODE_AREA);
                break;
            case MODE_WINDOW:
                modeBtn = GetDlgItem(g_controlWnd, ID_MODE_WINDOW);
                break;
            case MODE_MONITOR:
                modeBtn = GetDlgItem(g_controlWnd, ID_MODE_MONITOR);
                break;
            default:
                modeBtn = GetDlgItem(g_controlWnd, ID_MODE_AREA);
                break;
        }
        
        if (modeBtn) {
            GetWindowRect(modeBtn, &btnRect);
            MapWindowPoints(HWND_DESKTOP, g_controlWnd, (LPPOINT)&btnRect, 2);
        }
        
        // Hide the active mode button
        if (modeBtn) ShowWindow(modeBtn, SW_HIDE);
        
        // Disable (gray out) other mode buttons
        HWND btnArea = GetDlgItem(g_controlWnd, ID_MODE_AREA);
        HWND btnWindow = GetDlgItem(g_controlWnd, ID_MODE_WINDOW);
        HWND btnMonitor = GetDlgItem(g_controlWnd, ID_MODE_MONITOR);
        
        if (btnArea != modeBtn) EnableWindow(btnArea, FALSE);
        if (btnWindow != modeBtn) EnableWindow(btnWindow, FALSE);
        if (btnMonitor != modeBtn) EnableWindow(btnMonitor, FALSE);
        
        // Invalidate disabled buttons to show grayed state
        InvalidateRect(btnArea, NULL, TRUE);
        InvalidateRect(btnWindow, NULL, TRUE);
        InvalidateRect(btnMonitor, NULL, TRUE);
        
        // Create recording panel in place of the mode button
        if (!g_windows.recordingPanel) {
            g_windows.recordingPanel = CreateWindowW(L"BUTTON", L"",
                WS_CHILD | BS_OWNERDRAW,
                btnRect.left, btnRect.top, 
                btnRect.right - btnRect.left, btnRect.bottom - btnRect.top,
                g_controlWnd, (HMENU)ID_RECORDING_PANEL, g_windows.hInstance, NULL);
        } else {
            SetWindowPos(g_windows.recordingPanel, NULL,
                btnRect.left, btnRect.top, 
                btnRect.right - btnRect.left, btnRect.bottom - btnRect.top,
                SWP_NOZORDER);
        }
        ShowWindow(g_windows.recordingPanel, SW_SHOW);
        
        // Start timer for display updates
        SetTimer(g_controlWnd, ID_TIMER_DISPLAY, 1000, NULL);
        
        // Keep control bar visible but ensure it's on top
        ShowWindow(g_controlWnd, SW_SHOW);
        SetWindowPos(g_controlWnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else {
        // Stop timer
        KillTimer(g_controlWnd, ID_TIMER_DISPLAY);
        
        // Hide recording panel
        if (g_windows.recordingPanel) {
            ShowWindow(g_windows.recordingPanel, SW_HIDE);
        }
        
        // Re-enable and show all mode buttons
        HWND btnArea = GetDlgItem(g_controlWnd, ID_MODE_AREA);
        HWND btnWindow = GetDlgItem(g_controlWnd, ID_MODE_WINDOW);
        HWND btnMonitor = GetDlgItem(g_controlWnd, ID_MODE_MONITOR);
        
        EnableWindow(btnArea, TRUE);
        EnableWindow(btnWindow, TRUE);
        EnableWindow(btnMonitor, TRUE);
        
        ShowWindow(btnArea, SW_SHOW);
        ShowWindow(btnWindow, SW_SHOW);
        ShowWindow(btnMonitor, SW_SHOW);
        
        InvalidateRect(btnArea, NULL, TRUE);
        InvalidateRect(btnWindow, NULL, TRUE);
        InvalidateRect(btnMonitor, NULL, TRUE);
        
        g_recordingUI.recordingMode = MODE_NONE;
    }
}

// Overlay window procedure - handles selection
static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_STOP_RECORDING_SIGNAL:
            if (Recording_IsActive(&g_recording)) {
                Overlay_StopRecording();
            }
            return 0;
        
        case WM_SETCURSOR: {
            // Cursor depends on state and what's under the mouse
            POINT pt;
            GetCursorPos(&pt);
            
            if (g_selection.state == SEL_COMPLETE) {
                HandlePosition handle = HitTestHandle(pt);
                if (handle != HANDLE_NONE) {
                    SetCursor(GetHandleCursor(handle));
                    return TRUE;
                }
                // Show move cursor on border OR inside selection
                if (PtOnSelectionBorder(pt) || PtInSelection(pt)) {
                    SetCursor(LoadCursor(NULL, IDC_SIZEALL));
                    return TRUE;
                }
            }
            
            // Default cursor based on mode
            if (g_currentMode == MODE_AREA) {
                SetCursor(LoadCursor(NULL, IDC_CROSS));
            } else if (g_currentMode == MODE_WINDOW || g_currentMode == MODE_MONITOR) {
                SetCursor(LoadCursor(NULL, IDC_HAND));
            } else {
                SetCursor(LoadCursor(NULL, IDC_ARROW));
            }
            return TRUE;
        }
            
        case WM_LBUTTONDOWN: {
            // Convert client coordinates to screen coordinates
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            
            if (g_currentMode == MODE_AREA) {
                if (g_selection.state == SEL_COMPLETE) {
                    // Check if clicking on a handle
                    HandlePosition handle = HitTestHandle(pt);
                    if (handle != HANDLE_NONE) {
                        g_selection.state = SEL_RESIZING;
                        g_selection.activeHandle = handle;
                        g_selection.originalRect = g_selection.selectedRect;
                        g_selection.moveStart = pt;
                        SetCapture(hwnd);
                        ShowActionToolbar(FALSE);
                        return 0;
                    }
                    
                    // Check if clicking inside selection OR on border (move)
                    if (PtOnSelectionBorder(pt) || PtInSelection(pt)) {
                        g_selection.state = SEL_MOVING;
                        g_selection.originalRect = g_selection.selectedRect;
                        g_selection.moveStart = pt;
                        SetCapture(hwnd);
                        ShowActionToolbar(FALSE);
                        return 0;
                    }
                    
                    // Clicking outside - start new selection
                    g_selection.state = SEL_NONE;
                    SetRectEmpty(&g_selection.selectedRect);
                    ShowActionToolbar(FALSE);
                }
                
                // Start drawing new selection
                g_selection.state = SEL_DRAWING;
                g_selection.dragStart = pt;
                g_selection.dragEnd = pt;
                SetCapture(hwnd);
            }
            return 0;
        }
            
        case WM_MOUSEMOVE: {
            // Convert client coordinates to screen coordinates
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            
            if (g_selection.state == SEL_DRAWING) {
                g_selection.dragEnd = pt;
                
                // Update selection rect
                g_selection.selectedRect.left = min(g_selection.dragStart.x, g_selection.dragEnd.x);
                g_selection.selectedRect.top = min(g_selection.dragStart.y, g_selection.dragEnd.y);
                g_selection.selectedRect.right = max(g_selection.dragStart.x, g_selection.dragEnd.x);
                g_selection.selectedRect.bottom = max(g_selection.dragStart.y, g_selection.dragEnd.y);
                
                UpdateOverlayBitmap();
            } else if (g_selection.state == SEL_MOVING) {
                int dx = pt.x - g_selection.moveStart.x;
                int dy = pt.y - g_selection.moveStart.y;
                
                g_selection.selectedRect.left = g_selection.originalRect.left + dx;
                g_selection.selectedRect.top = g_selection.originalRect.top + dy;
                g_selection.selectedRect.right = g_selection.originalRect.right + dx;
                g_selection.selectedRect.bottom = g_selection.originalRect.bottom + dy;
                
                UpdateOverlayBitmap();
            } else if (g_selection.state == SEL_RESIZING) {
                int dx = pt.x - g_selection.moveStart.x;
                int dy = pt.y - g_selection.moveStart.y;
                
                g_selection.selectedRect = g_selection.originalRect;
                
                // Apply resize based on active handle
                switch (g_selection.activeHandle) {
                    case HANDLE_TL:
                        g_selection.selectedRect.left += dx;
                        g_selection.selectedRect.top += dy;
                        break;
                    case HANDLE_T:
                        g_selection.selectedRect.top += dy;
                        break;
                    case HANDLE_TR:
                        g_selection.selectedRect.right += dx;
                        g_selection.selectedRect.top += dy;
                        break;
                    case HANDLE_L:
                        g_selection.selectedRect.left += dx;
                        break;
                    case HANDLE_R:
                        g_selection.selectedRect.right += dx;
                        break;
                    case HANDLE_BL:
                        g_selection.selectedRect.left += dx;
                        g_selection.selectedRect.bottom += dy;
                        break;
                    case HANDLE_B:
                        g_selection.selectedRect.bottom += dy;
                        break;
                    case HANDLE_BR:
                        g_selection.selectedRect.right += dx;
                        g_selection.selectedRect.bottom += dy;
                        break;
                    default:
                        break;
                }
                
                // Normalize rect (ensure left < right, top < bottom)
                if (g_selection.selectedRect.left > g_selection.selectedRect.right) {
                    int tmp = g_selection.selectedRect.left;
                    g_selection.selectedRect.left = g_selection.selectedRect.right;
                    g_selection.selectedRect.right = tmp;
                }
                if (g_selection.selectedRect.top > g_selection.selectedRect.bottom) {
                    int tmp = g_selection.selectedRect.top;
                    g_selection.selectedRect.top = g_selection.selectedRect.bottom;
                    g_selection.selectedRect.bottom = tmp;
                }
                
                UpdateOverlayBitmap();
            } else if (InterlockedCompareExchange(&g_isSelecting, 0, 0) && g_selection.state == SEL_NONE) {
                // Just moving mouse over overlay, cursor handles itself
            }
            return 0;
        }
            
        case WM_LBUTTONUP: {
            // Convert client coordinates to screen coordinates
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);
            
            if (g_selection.state == SEL_DRAWING) {
                ReleaseCapture();
                
                int width = g_selection.selectedRect.right - g_selection.selectedRect.left;
                int height = g_selection.selectedRect.bottom - g_selection.selectedRect.top;
                
                if (width >= 10 && height >= 10) {
                    // Selection complete - show handles and action toolbar
                    g_selection.state = SEL_COMPLETE;
                    UpdateOverlayBitmap();
                    ShowActionToolbar(TRUE);
                } else {
                    // Too small - reset
                    g_selection.state = SEL_NONE;
                    SetRectEmpty(&g_selection.selectedRect);
                    UpdateOverlayBitmap();
                }
            } else if (g_selection.state == SEL_MOVING || g_selection.state == SEL_RESIZING) {
                ReleaseCapture();
                g_selection.state = SEL_COMPLETE;
                g_selection.activeHandle = HANDLE_NONE;
                UpdateOverlayBitmap();
                ShowActionToolbar(TRUE);
            } else if (InterlockedCompareExchange(&g_isSelecting, 0, 0) && g_currentMode != MODE_AREA) {
                // Window/Monitor click mode
                if (g_currentMode == MODE_WINDOW) {
                    HWND targetWnd = WindowFromPoint(pt);
                    if (targetWnd) {
                        HWND topLevel = GetAncestor(targetWnd, GA_ROOT);
                        if (topLevel) {
                            Capture_GetWindowRect(topLevel, &g_selection.selectedRect);
                            g_selection.state = SEL_COMPLETE;
                            UpdateOverlayBitmap();
                            ShowActionToolbar(TRUE);
                        }
                    }
                } else if (g_currentMode == MODE_MONITOR) {
                    RECT monRect;
                    if (Capture_GetMonitorFromPoint(pt, &monRect)) {
                        g_selection.selectedRect = monRect;
                        g_selection.state = SEL_COMPLETE;
                        UpdateOverlayBitmap();
                        ShowActionToolbar(TRUE);
                    }
                }
            }
            return 0;
        }
            
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        
        case WM_KEYDOWN:
            // Check for configurable cancel key
            if (wParam == (WPARAM)g_config.cancelKey) {
                HandleOverlayCancel();
            } else if (wParam == VK_RETURN && g_selection.state == SEL_COMPLETE) {
                // Enter key starts recording
                Overlay_StartRecording();
            }
            return 0;
            
        case WM_CLOSE:
            HandleOverlayCancel();
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// Track which mode button is hovered/selected
static HFONT g_uiFont = NULL;
static HFONT g_iconFont = NULL;       /* Segoe MDL2 Assets, size 14 (settings) */
static HFONT g_iconFontSmall = NULL;  /* Segoe MDL2 Assets, size 12 (min/close) */
static HBRUSH g_ctlBgBrush = NULL;    /* Cached background brush for WM_CTLCOLOR* */

/* ============================================================================
 * CONTROL PANEL WM_DRAWITEM HELPERS
 * ============================================================================
 * These functions extract the owner-draw button painting logic from the
 * large WM_DRAWITEM handler for better readability and maintainability.
 */

static void ShowAudioInitError(HWND hwnd, AACEncoderError audioErr) {
    if (audioErr == AAC_OK) return;

    const char* errMsg = (audioErr == AAC_ERR_ENCODER_NOT_FOUND)
        ? "AAC audio encoder not available.\n\n"
          "Windows Media Foundation AAC encoder is required for audio recording.\n"
          "Audio will be disabled for this session."
        : "Audio encoder initialization failed.\n\n"
          "Audio will be disabled for this session.";

    Logger_Log("Audio encoder error at startup: %d\n", (int)audioErr);
    MessageBoxA(hwnd, errMsg, "Audio Error", MB_OK | MB_ICONWARNING);
}

static void ShowReplayBufferError(HWND hwnd, ReplayFailure why) {
    const char* msg = "The replay buffer failed to start.\n\n"
                      "The save hotkey will not work.";
    if (why == REPLAY_FAIL_MONITOR) {
        msg = "The replay buffer could not capture the selected monitor.\n\n"
              "The save hotkey will not work until that monitor is connected or you choose another in Settings.";
    } else if (why == REPLAY_FAIL_ENCODER) {
        msg = "The replay buffer could not start the NVIDIA encoder.\n\n"
              "The save hotkey will not work. An NVIDIA GPU with NVENC is required.";
    }

    Logger_Log("Replay buffer failed: reason=%d\n", (int)why);
    MessageBoxA(hwnd, msg, "Replay Buffer Error", MB_OK | MB_ICONWARNING);
}

/**
 * Draw a mode button (Capture Area, Capture Window, etc.) with selection state.
 * When settings dialog is open, shows tab labels (Video, Replay, Audio) instead.
 */
static void DrawModeButton(LPDRAWITEMSTRUCT dis, BOOL isSelected, BOOL isHovered) {
    BOOL settingsOpen = SettingsDialog_IsVisible();
    UINT ctlId = dis->CtlID;
    
    /* Determine selection state based on mode */
    BOOL buttonSelected;
    if (settingsOpen) {
        /* When settings is open, highlight based on current tab */
        SettingsTab currentTab = SettingsDialog_GetCurrentTab();
        buttonSelected = 
            (ctlId == ID_MODE_AREA && currentTab == SETTINGS_TAB_GENERAL) ||
            (ctlId == ID_MODE_WINDOW && currentTab == SETTINGS_TAB_AUDIO) ||
            (ctlId == ID_MODE_MONITOR && currentTab == SETTINGS_TAB_VIDEO);
    } else {
        buttonSelected = isSelected;
    }
    
    COLORREF bgColor, borderColor;
    if (buttonSelected) {
        bgColor = RGB(0, 95, 184);     /* Windows blue for selected */
        borderColor = RGB(0, 120, 215);
    } else if (isHovered || (dis->itemState & ODS_SELECTED)) {
        bgColor = RGB(55, 55, 55);     /* Hover color */
        borderColor = RGB(80, 80, 80);
    } else {
        bgColor = RGB(32, 32, 32);     /* Normal background */
        borderColor = RGB(80, 80, 80);
    }
    
    DrawRoundedRectAA(dis->hDC, &dis->rcItem, 6, bgColor, borderColor);
    
    /* Draw text */
    SelectObject(dis->hDC, g_uiFont);
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, RGB(255, 255, 255));
    
    LPCWSTR text;
    if (settingsOpen) {
        /* Show tab labels when settings is open */
        switch (ctlId) {
            case ID_MODE_AREA:    text = L"General"; break;
            case ID_MODE_WINDOW:  text = L"Audio";   break;
            case ID_MODE_MONITOR: text = L"Video";   break;
            default:              text = L"";        break;
        }
    } else {
        /* Show capture mode labels normally */
        switch (ctlId) {
            case ID_MODE_AREA:    text = L"Capture Area";    break;
            case ID_MODE_WINDOW:  text = L"Capture Window";  break;
            case ID_MODE_MONITOR: text = L"Capture Monitor"; break;
            default:              text = L"";                break;
        }
    }
    
    RECT textRect = dis->rcItem;
    DrawTextW(dis->hDC, text, -1, &textRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

/**
 * Draw the record button (red circle when idle, white square when recording).
 * Grayed out when replay buffer is running (can't record simultaneously).
 */
static void DrawRecordButton(LPDRAWITEMSTRUCT dis, BOOL isRecording, BOOL isDisabled) {
    int cx = (dis->rcItem.left + dis->rcItem.right) / 2;
    int cy = (dis->rcItem.top + dis->rcItem.bottom) / 2;
    
    if (isRecording) {
        /* White square (stop icon) */
        HBRUSH iconBrush = CreateSolidBrush(RGB(255, 255, 255));
        RECT stopRect = { cx - 4, cy - 4, cx + 4, cy + 4 };
        FillRect(dis->hDC, &stopRect, iconBrush);
        DeleteObject(iconBrush);
    } else if (isDisabled) {
        /* Grayed out circle when replay buffer is running */
        DrawCircleAA(dis->hDC, cx, cy, 6, RGB(80, 80, 80));
    } else {
        /* Red filled circle (record icon) */
        DrawCircleAA(dis->hDC, cx, cy, 6, RGB(220, 50, 50));
    }
}

/**
 * Draw an icon button using Segoe MDL2 Assets font.
 * @param dis     Draw item struct
 * @param icon    Unicode character for the icon (e.g., L"\uE713" for gear)
 * @param size    Font size
 */
static void DrawMDL2IconButton(LPDRAWITEMSTRUCT dis, LPCWSTR icon, int size) {
    HFONT mdl2Font = (size >= 14) ? g_iconFont : g_iconFontSmall;
    HFONT oldFont = mdl2Font ? (HFONT)SelectObject(dis->hDC, mdl2Font) : NULL;
    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, RGB(150, 150, 150));
    DrawTextW(dis->hDC, icon, -1, &dis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (oldFont) SelectObject(dis->hDC, oldFont);
}

/**
 * Draw the recording panel with timer and stop button.
 * Contains red dot + elapsed time on left, stop button on right.
 */
static void DrawRecordingPanel(LPDRAWITEMSTRUCT dis, const char* timerText) {
    RECT rect = dis->rcItem;
    int width = rect.right - rect.left;
    int centerX = width / 2;
    
    /* Check hover state */
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(dis->hwndItem, &pt);
    BOOL isHover = PtInRect(&rect, pt);
    
    /* Background - slightly lighter on hover */
    COLORREF btnBgColor = isHover ? RGB(48, 48, 48) : RGB(32, 32, 32);
    HBRUSH bgBrush = CreateSolidBrush(btnBgColor);
    FillRect(dis->hDC, &rect, bgBrush);
    DeleteObject(bgBrush);
    
    /* Draw rounded border */
    HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(80, 80, 80));
    HPEN oldPen = (HPEN)SelectObject(dis->hDC, borderPen);
    HBRUSH oldBrush = (HBRUSH)SelectObject(dis->hDC, GetStockObject(NULL_BRUSH));
    RoundRect(dis->hDC, rect.left, rect.top, rect.right, rect.bottom, 6, 6);
    SelectObject(dis->hDC, oldPen);
    SelectObject(dis->hDC, oldBrush);
    DeleteObject(borderPen);
    
    /* Measure timer text width */
    SelectObject(dis->hDC, g_uiFont);
    SIZE timerSize;
    GetTextExtentPoint32A(dis->hDC, timerText, (int)strlen(timerText), &timerSize);
    int dotSize = 8;
    int dotGap = 6;
    int leftContentWidth = dotSize + dotGap + timerSize.cx;
    int leftStartX = rect.left + (centerX - leftContentWidth) / 2;
    
    /* Draw anti-aliased red recording dot using GDI+ */
    if (g_gdip.CreateFromHDC && g_gdip.SetSmoothingMode && g_gdip.CreateSolidFill && 
        g_gdip.FillEllipse && g_gdip.BrushDelete && g_gdip.DeleteGraphics) {
        GpGraphics* graphics = NULL;
        g_gdip.CreateFromHDC(dis->hDC, &graphics);
        if (graphics) {
            g_gdip.SetSmoothingMode(graphics, 4);
            GpBrush* redBrush = NULL;
            g_gdip.CreateSolidFill(0xFFEA4335, &redBrush);
            if (redBrush) {
                int dotY = (rect.top + rect.bottom - dotSize) / 2;
                g_gdip.FillEllipse(graphics, redBrush, (float)leftStartX, (float)dotY, 
                                   (float)dotSize, (float)dotSize);
                g_gdip.BrushDelete(redBrush);
            }
            g_gdip.DeleteGraphics(graphics);
        }
    }
    
    /* Draw timer text */
    SetBkMode(dis->hDC, TRANSPARENT);
    COLORREF textColor = isHover ? RGB(230, 230, 230) : RGB(200, 200, 200);
    SetTextColor(dis->hDC, textColor);
    
    RECT timerRect = rect;
    timerRect.left = leftStartX + dotSize + dotGap;
    timerRect.right = rect.left + centerX;
    DrawTextA(dis->hDC, timerText, -1, &timerRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    
    /* Draw vertical divider at center */
    HPEN dividerPen = CreatePen(PS_SOLID, 1, RGB(80, 80, 80));
    HPEN oldDividerPen = (HPEN)SelectObject(dis->hDC, dividerPen);
    MoveToEx(dis->hDC, rect.left + centerX, rect.top + 6, NULL);
    LineTo(dis->hDC, rect.left + centerX, rect.bottom - 6);
    SelectObject(dis->hDC, oldDividerPen);
    DeleteObject(dividerPen);
    
    /* Right half: red stop square + "Stop" (centered) */
    SIZE stopSize;
    GetTextExtentPoint32A(dis->hDC, "Stop", 4, &stopSize);
    int stopSquareSize = 8;
    int stopGap = 6;
    int rightContentWidth = stopSquareSize + stopGap + stopSize.cx;
    int rightStartX = rect.left + centerX + (centerX - rightContentWidth) / 2;
    
    /* Draw red stop square */
    int stopSquareY = (rect.top + rect.bottom - stopSquareSize) / 2;
    HBRUSH stopBrush = CreateSolidBrush(RGB(234, 67, 53));
    RECT stopSquareRect = { rightStartX, stopSquareY, rightStartX + stopSquareSize, stopSquareY + stopSquareSize };
    FillRect(dis->hDC, &stopSquareRect, stopBrush);
    DeleteObject(stopBrush);
    
    /* Draw "Stop" text */
    RECT stopTextRect = rect;
    stopTextRect.left = rightStartX + stopSquareSize + stopGap;
    stopTextRect.right = rect.right - 4;
    DrawTextA(dis->hDC, "Stop", -1, &stopTextRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

static void OpenClipsFolder(HWND hwnd) {
    char message[MAX_PATH + 64];
    INT_PTR launched;
    if (!Util_CreateDirectoryTree(g_config.savePath)) {
        Logger_Log("Open clips folder: could not create '%s' err=%lu\n",
                   g_config.savePath, GetLastError());
        snprintf(message, sizeof(message), "Could not create the clips folder:\n%s", g_config.savePath);
        MessageBoxA(hwnd, message, "Open clips folder", MB_OK | MB_ICONWARNING);
        return;
    }
    launched = (INT_PTR)ShellExecuteA(hwnd, "open", g_config.savePath, NULL, NULL, SW_SHOWNORMAL);
    if (launched <= 32) {
        Logger_Log("Open clips folder: ShellExecuteA('%s') failed code=%ld\n",
                   g_config.savePath, (long)launched);
        snprintf(message, sizeof(message), "Could not open the clips folder:\n%s", g_config.savePath);
        MessageBoxA(hwnd, message, "Open clips folder", MB_OK | MB_ICONWARNING);
    }
}

// Control panel window procedure
static LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_taskbarCreatedMsg != 0 && msg == g_taskbarCreatedMsg) {
        if (TrayIcon_Add(hwnd)) {
            Logger_Log("TaskbarCreated: tray icon added again\n");
        } else {
            Logger_Log("TaskbarCreated: tray icon add failed err=%lu\n", GetLastError());
        }
        return 0;
    }

    switch (msg) {
        case WM_CREATE: {
            // Create UI fonts
            g_uiFont = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            g_iconFont = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
            g_iconFontSmall = CreateFontW(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe MDL2 Assets");
            
            // Create mode buttons (owner-drawn for Snipping Tool style)
            // Layout: [Capture Area][Capture Window][Capture Monitor] ... [Clips Settings - O X]
            int btnX = CONTROL_PANEL_PADDING;
            int btnWidth = CAPTURE_BTN_WIDTH;
            int btnHeight = CAPTURE_BTN_HEIGHT;
            int btnGap = CAPTURE_BTN_GAP;
            
            CreateWindowW(L"BUTTON", L"Capture Area",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                btnX, 7, btnWidth, btnHeight, hwnd, (HMENU)ID_MODE_AREA, g_windows.hInstance, NULL);
            btnX += btnWidth + btnGap;
            
            CreateWindowW(L"BUTTON", L"Capture Window",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                btnX, 7, btnWidth, btnHeight, hwnd, (HMENU)ID_MODE_WINDOW, g_windows.hInstance, NULL);
            btnX += btnWidth + btnGap;
            
            CreateWindowW(L"BUTTON", L"Capture Monitor",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                btnX, 7, btnWidth, btnHeight, hwnd, (HMENU)ID_MODE_MONITOR, g_windows.hInstance, NULL);
            
            // Small icon buttons on right side (square, vertically centered)
            int iconBtnSize = ICON_BTN_SIZE;
            int iconBtnY = (CONTROL_PANEL_HEIGHT - iconBtnSize) / 2;
            int rightX = CONTROL_PANEL_WIDTH - CONTROL_PANEL_PADDING - iconBtnSize;  // Start from right edge
            
            // Close button (X) - rightmost
            CreateWindowW(L"BUTTON", L"\u2715",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                rightX, iconBtnY, iconBtnSize, iconBtnSize, hwnd, (HMENU)ID_BTN_CLOSE, g_windows.hInstance, NULL);
            rightX -= iconBtnSize + 4;
            
            // Record button (filled circle)
            CreateWindowW(L"BUTTON", L"",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                rightX, iconBtnY, iconBtnSize, iconBtnSize, hwnd, (HMENU)ID_BTN_RECORD, g_windows.hInstance, NULL);
            rightX -= iconBtnSize + 4;
            
            // Minimize button (-)
            CreateWindowW(L"BUTTON", L"-",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                rightX, iconBtnY, iconBtnSize, iconBtnSize, hwnd, (HMENU)ID_BTN_MINIMIZE, g_windows.hInstance, NULL);
            rightX -= iconBtnSize + 4;
            
            // Settings button (gear icon) - left of minimize
            CreateWindowW(L"BUTTON", L"",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                rightX, iconBtnY, iconBtnSize, iconBtnSize, hwnd, (HMENU)ID_BTN_SETTINGS, g_windows.hInstance, NULL);
            rightX -= iconBtnSize + 4;
            
            // Clips folder button - left of settings
            CreateWindowW(L"BUTTON", L"",
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                rightX, iconBtnY, iconBtnSize, iconBtnSize, hwnd, (HMENU)ID_BTN_CLIPS, g_windows.hInstance, NULL);
            
            // No mode selected by default
            g_currentMode = MODE_NONE;
            
            // Start hover timer for icon button updates
            SetTimer(hwnd, ID_TIMER_HOVER, 50, NULL);
            
            // Start replay buffer health check timer (every 2 seconds)
            SetTimer(hwnd, ID_TIMER_REPLAY_CHECK, 2000, NULL);
            
            return 0;
        }

        case WM_ENTERSIZEMOVE:
            GetWindowRect(hwnd, &s_barDragStart);
            return 0;

        case WM_EXITSIZEMOVE: {
            RECT now;
            GetWindowRect(hwnd, &now);
            if (!BarPosIsReachable(now.left, now.top)) {
                SetWindowPos(hwnd, NULL, s_barDragStart.left, s_barDragStart.top, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else if (now.left != s_barDragStart.left || now.top != s_barDragStart.top) {
                g_config.barPlaced = TRUE;
                g_config.barX = now.left;
                g_config.barY = now.top;
                Config_Save(&g_config);
                Logger_Log("Control bar moved to %ld,%ld\n", now.left, now.top);
            }
            return 0;
        }

        case WM_WINDOWPOSCHANGED:
            if (!(((const WINDOWPOS*)lParam)->flags & SWP_NOMOVE)) {
                Overlay_PlaceSettings(SettingsDialog_GetHandle());
            }
            break;

        case WM_DEFERRED_INIT: {
            /* Heavy startup deferred from WinMain so the message loop is
             * already running before NVENC/WASAPI warm up. Without this, the
             * 1-3s blocking init in ReplayBuffer_Start triggers the Windows
             * "not responding" spinner on the just-created control panel.
             * This handler runs exactly once (WinMain posts it just before
             * the message loop, and nothing else sends WM_DEFERRED_INIT). */
            Logger_Log("WM_DEFERRED_INIT: starting deferred initialization\n");

            if (g_config.replayEnabled) {
                Logger_Log("Starting replay buffer (enabled in config)\n");
                if (!ReplayBuffer_Start(&g_replayBuffer, &g_config)) {
                    Logger_Log("ReplayBuffer_Start failed during deferred init; replay hotkey not registered\n");
                }
                /* There is a brief gap between window-show and this call
                 * where F5 is unbound; acceptable tradeoff for not blocking
                 * the UI thread on NVENC warmup. */
                SendMessage(hwnd, WM_SYNC_REPLAY_HOTKEY, 0, 0);
            }

            Logger_Log("WM_DEFERRED_INIT: complete\n");
            return 0;
        }

        case WM_SYNC_REPLAY_HOTKEY: {
            /* Only owner of the save keys. They are held while replay is
             * enabled and buffering and released otherwise, including a
             * rebind. Returns FALSE when the key with id wParam failed. */
            const struct { int id; int key; const char* name; } keys[] = {
                { HOTKEY_REPLAY_SAVE,       g_config.replaySaveKey,      "HOTKEY_REPLAY_SAVE" },
                { HOTKEY_REPLAY_SHORT_SAVE, g_config.replayShortSaveKey, "HOTKEY_REPLAY_SHORT_SAVE" },
            };
            BOOL held = TRUE;
            for (int i = 0; i < (int)ARRAYSIZE(keys); i++) {
                UnregisterHotKey(hwnd, keys[i].id);
            }
            if (!g_config.replayEnabled || !g_replayBuffer.isBuffering) return TRUE;
            for (int i = 0; i < (int)ARRAYSIZE(keys); i++) {
                if (keys[i].key == 0) continue;
                BOOL ok = RegisterHotKey(hwnd, keys[i].id, 0, keys[i].key);
                Logger_Log("RegisterHotKey(%s, key=0x%02X): %s\n",
                           keys[i].name, keys[i].key, ok ? "SUCCESS" : "FAILED");
                if (!ok) {
                    Logger_Log("  GetLastError: %lu\n", GetLastError());
                    if ((WPARAM)keys[i].id == wParam) held = FALSE;
                }
            }
            return held;
        }

        case WM_AUDIO_INIT_COMPLETE: {
            ShowAudioInitError(hwnd, (AACEncoderError)wParam);
            return 0;
        }

        case WM_REPLAY_BUFFER_FAILED: {
            // A settings reload may have restarted the buffer since this was posted
            if (InterlockedCompareExchange(&g_replayBuffer.state, 0, 0) != REPLAY_STATE_ERROR) {
                return 0;
            }
            Overlay_FlushPendingClip();
            ShowReplayBufferError(hwnd, (ReplayFailure)wParam);
            return 0;
        }
        
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case ID_TRAY_SHOW:
                    TrayIcon_Restore(g_controlWnd, g_overlayWnd, g_windows.settingsWnd);
                    break;
                case ID_BTN_CLIPS:
                case ID_TRAY_OPEN_CLIPS:
                    OpenClipsFolder(hwnd);
                    break;
                case ID_TRAY_EXIT:
                    TrayIcon_Remove();
                    PostQuitMessage(0);
                    break;
                case ID_MODE_AREA:
                    /* If settings open, toggle General tab; else switch capture mode */
                    if (SettingsDialog_IsVisible()) {
                        /* Double-click deselects: if already on General, do nothing (it's default) */
                        if (SettingsDialog_GetCurrentTab() != SETTINGS_TAB_GENERAL) {
                            SettingsDialog_SwitchTab(SETTINGS_TAB_GENERAL);
                        }
                    } else {
                        Overlay_SetMode(MODE_AREA);
                    }
                    // Invalidate all mode buttons
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_AREA), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_WINDOW), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_MONITOR), NULL, TRUE);
                    break;
                case ID_MODE_WINDOW:
                    /* If settings open, toggle Audio tab; else switch capture mode */
                    if (SettingsDialog_IsVisible()) {
                        /* Double-click deselects: if already on Audio, go back to General */
                        if (SettingsDialog_GetCurrentTab() == SETTINGS_TAB_AUDIO) {
                            SettingsDialog_SwitchTab(SETTINGS_TAB_GENERAL);
                        } else {
                            SettingsDialog_SwitchTab(SETTINGS_TAB_AUDIO);
                        }
                    } else {
                        Overlay_SetMode(MODE_WINDOW);
                    }
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_AREA), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_WINDOW), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_MONITOR), NULL, TRUE);
                    break;
                case ID_MODE_MONITOR:
                    /* If settings open, toggle Video tab; else switch capture mode */
                    if (SettingsDialog_IsVisible()) {
                        /* Double-click deselects: if already on Video, go back to General */
                        if (SettingsDialog_GetCurrentTab() == SETTINGS_TAB_VIDEO) {
                            SettingsDialog_SwitchTab(SETTINGS_TAB_GENERAL);
                        } else {
                            SettingsDialog_SwitchTab(SETTINGS_TAB_VIDEO);
                        }
                    } else {
                        Overlay_SetMode(MODE_MONITOR);
                    }
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_AREA), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_WINDOW), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_MONITOR), NULL, TRUE);
                    break;
                case ID_BTN_SETTINGS:
                    // Toggle settings window
                    if (g_windows.settingsWnd) {
                        // Close settings if already open
                        SettingsDialog_Close();
                    } else {
                        OpenSettingsByBar();
                    }
                    
                    // Refresh all buttons to show new labels/state
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_AREA), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_WINDOW), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_MODE_MONITOR), NULL, TRUE);
                    InvalidateRect(GetDlgItem(hwnd, ID_BTN_SETTINGS), NULL, TRUE);
                    break;
                case ID_BTN_RECORD:
                    /* Don't allow starting recording while settings are open */
                    if (SettingsDialog_IsVisible()) {
                        break;
                    }
                    // Toggle recording - thread-safe check
                    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
                        Overlay_StopRecording();
                    } else {
                        // If no selection, use full primary monitor
                        if (IsRectEmpty(&g_selection.selectedRect)) {
                            HMONITOR hMon = MonitorFromPoint((POINT){0,0}, MONITOR_DEFAULTTOPRIMARY);
                            MONITORINFO mi = { sizeof(mi) };
                            GetMonitorInfo(hMon, &mi);
                            g_selection.selectedRect = mi.rcMonitor;
                        }
                        Overlay_StartRecording();
                    }
                    // Redraw button to show state change
                    InvalidateRect(GetDlgItem(hwnd, ID_BTN_RECORD), NULL, TRUE);
                    break;
                case ID_BTN_CLOSE: {
                    // Hide window immediately to avoid visual artifacts
                    ShowWindow(hwnd, SW_HIDE);
                    
                    // Stop recording if in progress - thread-safe check
                    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
                        Overlay_StopRecording();
                    }
                    
                    // Stop replay buffer
                    extern ReplayBufferState g_replayBuffer;
                    Overlay_FlushPendingClip();
                    if (g_replayBuffer.isBuffering) {
                        ReplayBuffer_Stop(&g_replayBuffer);
                    }
                    
                    // After the buffer stop, so the settings close cannot schedule a replay reload
                    SettingsDialog_Close();
                    Config_Save(&g_config);
                    Logger_Flush();
                    
                    // Fast exit - normal return path has slow NVIDIA driver cleanup
                    ExitProcess(0);
                    break;
                }
                case ID_BTN_MINIMIZE:
                    // Minimize to system tray
                    TrayIcon_Minimize(g_controlWnd, g_overlayWnd, g_windows.settingsWnd);
                    break;
                case ID_RECORDING_PANEL:
                    // Click on recording panel stops recording - thread-safe check
                    if (InterlockedCompareExchange(&g_isRecording, 0, 0)) {
                        Overlay_StopRecording();
                    }
                    break;
            }
            return 0;
            
        case WM_TIMER:
            if (wParam == ID_TIMER_LIMIT) {
                // Time limit reached
                Overlay_StopRecording();
            } else if (wParam == ID_TIMER_DISPLAY) {
                // Update timer display
                UpdateTimerDisplay();
            } else if (wParam == ID_TIMER_REPLAY_CHECK) {
                // Modal loops (MessageBox, menus, window drags) bypass WinMain's loop but still dispatch WM_TIMER
                CrashHandler_Heartbeat();
            } else if (wParam == ID_TIMER_CLIP_DUE) {
                WriteDueClip(hwnd, FALSE);
            } else if (wParam == ID_TIMER_HOVER) {
                // Check which icon button is currently hovered (if any)
                POINT pt;
                GetCursorPos(&pt);
                
                HWND iconBtns[] = {
                    GetDlgItem(hwnd, ID_BTN_CLIPS),
                    GetDlgItem(hwnd, ID_BTN_SETTINGS),
                    GetDlgItem(hwnd, ID_BTN_MINIMIZE),
                    GetDlgItem(hwnd, ID_BTN_RECORD),
                    GetDlgItem(hwnd, ID_BTN_CLOSE)
                };
                
                HWND currentHovered = NULL;
                for (int i = 0; i < (int)(sizeof(iconBtns) / sizeof(iconBtns[0])); i++) {
                    if (iconBtns[i]) {
                        RECT rc;
                        GetWindowRect(iconBtns[i], &rc);
                        if (PtInRect(&rc, pt)) {
                            currentHovered = iconBtns[i];
                            break;
                        }
                    }
                }
                
                // Only invalidate if hover state changed
                if (currentHovered != g_interaction.lastHoveredIconBtn) {
                    // Invalidate old hovered button (to remove highlight)
                    if (g_interaction.lastHoveredIconBtn) {
                        InvalidateRect(g_interaction.lastHoveredIconBtn, NULL, FALSE);
                    }
                    // Invalidate new hovered button (to add highlight)
                    if (currentHovered) {
                        InvalidateRect(currentHovered, NULL, FALSE);
                    }
                    g_interaction.lastHoveredIconBtn = currentHovered;
                }
                
                // Also check capture buttons for hover
                HWND captureBtns[] = {
                    GetDlgItem(hwnd, ID_MODE_AREA),
                    GetDlgItem(hwnd, ID_MODE_WINDOW),
                    GetDlgItem(hwnd, ID_MODE_MONITOR)
                };
                
                HWND currentHoveredCapture = NULL;
                for (int i = 0; i < 3; i++) {
                    if (captureBtns[i]) {
                        RECT rc;
                        GetWindowRect(captureBtns[i], &rc);
                        if (PtInRect(&rc, pt)) {
                            currentHoveredCapture = captureBtns[i];
                            break;
                        }
                    }
                }
                
                // Only invalidate if capture button hover state changed
                if (currentHoveredCapture != g_interaction.lastHoveredCaptureBtn) {
                    if (g_interaction.lastHoveredCaptureBtn) {
                        InvalidateRect(g_interaction.lastHoveredCaptureBtn, NULL, FALSE);
                    }
                    if (currentHoveredCapture) {
                        InvalidateRect(currentHoveredCapture, NULL, FALSE);
                    }
                    g_interaction.lastHoveredCaptureBtn = currentHoveredCapture;
                }
            }
            return 0;
            
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            
            // Dark background (Windows 11 dark theme)
            RECT rect;
            GetClientRect(hwnd, &rect);
            HBRUSH bgBrush = CreateSolidBrush(RGB(32, 32, 32));
            FillRect(hdc, &rect, bgBrush);
            DeleteObject(bgBrush);
            
            // Draw subtle border
            HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(60, 60, 60));
            HPEN oldPen = SelectObject(hdc, borderPen);
            HBRUSH oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            RoundRect(hdc, rect.left, rect.top, rect.right, rect.bottom, 8, 8);
            SelectObject(hdc, oldPen);
            SelectObject(hdc, oldBrush);
            DeleteObject(borderPen);
            
            EndPaint(hwnd, &ps);
            return 0;
        }
        
        case WM_DRAWITEM: {
            LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
            UINT ctlId = dis->CtlID;
            BOOL isSelected = FALSE;
            
            // Check if this is a mode button (capture buttons only)
            BOOL isModeButton = (ctlId >= ID_MODE_AREA && ctlId <= ID_MODE_MONITOR);
            
            // Check if this is an icon button (no visible border, transparent bg)
            BOOL isIconButton = (ctlId == ID_BTN_CLIPS || ctlId == ID_BTN_SETTINGS || ctlId == ID_BTN_MINIMIZE || 
                                 ctlId == ID_BTN_RECORD || ctlId == ID_BTN_CLOSE);
            
            // Check actual mouse position for hover (more reliable than ODS_HOTLIGHT)
            BOOL isHovered = FALSE;
            {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(dis->hwndItem, &pt);
                isHovered = PtInRect(&dis->rcItem, pt);
            }
            
            // For settings button, check if settings window is open
            BOOL isSettingsActive = (ctlId == ID_BTN_SETTINGS && g_windows.settingsWnd != NULL && IsWindowVisible(g_windows.settingsWnd));
            
            if (isModeButton) {
                // Check if this mode is selected
                isSelected = (ctlId == ID_MODE_AREA && g_currentMode == MODE_AREA) ||
                            (ctlId == ID_MODE_WINDOW && g_currentMode == MODE_WINDOW) ||
                            (ctlId == ID_MODE_MONITOR && g_currentMode == MODE_MONITOR);
            }
            
            // Background color
            COLORREF bgColor;
            COLORREF borderColor;
            BOOL showHoverBg = FALSE;
            if (isSelected) {
                bgColor = RGB(0, 95, 184); // Windows blue for selected
                borderColor = RGB(0, 120, 215);
            } else if (isIconButton) {
                // Icon buttons: show hover effect or settings active state
                if (isSettingsActive || isHovered) {
                    bgColor = RGB(55, 55, 55);  // Hover/active color
                    borderColor = RGB(55, 55, 55);
                    showHoverBg = TRUE;
                } else {
                    bgColor = RGB(32, 32, 32);  // Normal background
                    borderColor = RGB(32, 32, 32);
                }
            } else if (isHovered || (dis->itemState & ODS_SELECTED)) {
                bgColor = RGB(55, 55, 55); // Hover color
                borderColor = RGB(80, 80, 80);
            } else {
                bgColor = RGB(32, 32, 32); // Normal background
                borderColor = RGB(80, 80, 80);
            }
            
            // For icon buttons with hover, draw rounded rect; otherwise flat fill
            if (isIconButton) {
                if (showHoverBg) {
                    // Draw rounded hover background
                    DrawRoundedRectAA(dis->hDC, &dis->rcItem, 4, bgColor, borderColor);
                } else {
                    // Flat fill to match bar background
                    HBRUSH bgBrush = CreateSolidBrush(bgColor);
                    FillRect(dis->hDC, &dis->rcItem, bgBrush);
                    DeleteObject(bgBrush);
                }
            } else {
                // Draw anti-aliased rounded button background
                DrawRoundedRectAA(dis->hDC, &dis->rcItem, 6, bgColor, borderColor);
            }
            
            // Draw text for mode buttons (no icon, just centered text)
            if (isModeButton) {
                DrawModeButton(dis, isSelected, isHovered);
                return TRUE;
            }
            
            // Record button - grayed out when replay buffer is running
            if (ctlId == ID_BTN_RECORD) {
                BOOL isRecording = InterlockedCompareExchange(&g_isRecording, 0, 0) != 0;
                BOOL isDisabled = g_replayBuffer.isBuffering && !isRecording;
                DrawRecordButton(dis, isRecording, isDisabled);
                return TRUE;
            }
            
            // Minimize button - use Segoe MDL2 Assets icon font
            if (ctlId == ID_BTN_MINIMIZE) {
                DrawMDL2IconButton(dis, L"\uE921", 12);  /* ChromeMinimize */
                return TRUE;
            }
            
            if (ctlId == ID_BTN_CLIPS) {
                DrawMDL2IconButton(dis, L"\uED25", 14);  /* OpenFolderHorizontal */
                return TRUE;
            }
            
            // Settings button - use Segoe MDL2 Assets gear icon
            if (ctlId == ID_BTN_SETTINGS) {
                DrawMDL2IconButton(dis, L"\uE713", 14);  /* Settings gear */
                return TRUE;
            }
            
            // Recording panel (inline timer + stop button)
            if (ctlId == ID_RECORDING_PANEL) {
                DrawRecordingPanel(dis, g_timerText);
                return TRUE;
            }
            
            // Close button - use Segoe MDL2 Assets icon font
            if (ctlId == ID_BTN_CLOSE) {
                DrawMDL2IconButton(dis, L"\uE8BB", 12);  /* ChromeClose */
                return TRUE;
            }
            
            break;
        }
        
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdcCtrl = (HDC)wParam;
            SetBkMode(hdcCtrl, TRANSPARENT);
            SetTextColor(hdcCtrl, RGB(255, 255, 255));
            if (!g_ctlBgBrush) g_ctlBgBrush = CreateSolidBrush(RGB(32, 32, 32));
            return (LRESULT)g_ctlBgBrush;
        }
        
        case WM_HOTKEY: {
            Logger_Log("WM_HOTKEY received: wParam=%llu\n", (unsigned long long)wParam);
            if (wParam == HOTKEY_MARKER) {
                ULONGLONG now = GetTickCount64();
                BOOL added = FALSE;
                
                if (Recording_IsActive(&g_recording)) {
                    added = Markers_Add(&g_recording.markers, now);
                    Logger_Log("Marker hotkey: added to recording, count=%d\n",
                               Markers_GetCount(&g_recording.markers));
                } else if (InterlockedCompareExchange(&g_replayBuffer.state, 0, 0) == REPLAY_STATE_ERROR) {
                    Logger_Log("Marker hotkey: not added, replay buffer has failed\n");
                    Notice_Show(NOTICE_FAILURE, NOTICE_TEXT_MARKER_FAILED);
                } else if (g_replayBuffer.isBuffering) {
                    added = Markers_Add(&g_replayBuffer.markers, now);
                    Logger_Log("Marker hotkey: added to replay buffer, count=%d\n",
                               Markers_GetCount(&g_replayBuffer.markers));
                } else {
                    Logger_Log("Marker hotkey: nothing active, ignoring\n");
                    Notice_Show(NOTICE_FAILURE, NOTICE_TEXT_MARKER_IDLE);
                }
                
                if (added) {
                    Border_Flash();
                    Notice_Show(NOTICE_SUCCESS, NOTICE_TEXT_MARKER);
                    /* Repaint recording panel to update marker count */
                    if (g_windows.recordingPanel) {
                        InvalidateRect(g_windows.recordingPanel, NULL, FALSE);
                    }
                }
                return 0;
            }
            if (wParam == HOTKEY_REPLAY_SAVE) {
                OnSaveKey(hwnd);
            } else if (wParam == HOTKEY_REPLAY_SHORT_SAVE) {
                StartManualSave(hwnd, "HOTKEY_REPLAY_SHORT_SAVE", g_config.replayShortClipSeconds);
            }
            return 0;
        }
        
        case WM_REPLAY_SAVE_COMPLETE: {
            // Async save completed - wParam contains success status
            BOOL success = (BOOL)wParam;
            ReplaySaveResult* result = (ReplaySaveResult*)lParam;
            Logger_Log("WM_REPLAY_SAVE_COMPLETE received: success=%d\n", success);
            InterlockedExchange(&g_replaySaveInFlight, 0);
            
            if (success) {
                // Write marker sidecar file for replay if any markers exist
                if (Markers_GetCount(&g_replayBuffer.markers) > 0 && result) {
                    ULONGLONG clipMs = result->clipMs;
                    ULONGLONG startMs = (g_replaySaveRequestMs > clipMs)
                                        ? (g_replaySaveRequestMs - clipMs) : 0;
                    Markers_WriteSidecar(&g_replayBuffer.markers, result->path,
                                        startMs, g_replaySaveRequestMs);
                }
                
                // Play Windows system notification sound via registry alias
                BOOL played = PlaySound(TEXT("SystemNotification"), NULL, SND_ALIAS | SND_ASYNC);
                if (!played) {
                    // Fallback: try the actual wav file path
                    played = PlaySound(TEXT("C:\\Windows\\Media\\Windows Notify System Generic.wav"), NULL, SND_FILENAME | SND_ASYNC);
                }
                Logger_Log("PlaySound result: %d\n", played);
                ShowClipSavedNotice(NOTICE_SAVED_FMT, result);
            } else {
                PlaySound(TEXT("SystemHand"), NULL, SND_ALIAS | SND_ASYNC);
                Notice_Show(NOTICE_FAILURE, NOTICE_TEXT_SAVE_FAILED);
            }
            free(result);
            return 0;
        }
        
        case WM_AUTOCLIP_SAVE: {
            AutoClipTrigger trigger;
            AutoClipTrigger* posted = (AutoClipTrigger*)lParam;
            ReplaySaveStatus ready;
            if (posted) {
                trigger = *posted;
                free(posted);
            } else {
                const GameProfile* def = GameProfile_Default();
                ZeroMemory(&trigger, sizeof(trigger));
                strncpy(trigger.profileId, def->id, sizeof(trigger.profileId) - 1);
                trigger.beforeSec = def->clipBeforeSec;
                trigger.afterSec = def->clipAfterSec;
            }
            Logger_Log("WM_AUTOCLIP_SAVE received (profile=%s)\n", trigger.profileId);
            DebugConsole_Print("KILL DETECTED -> save triggered\n");

            ready = ReplayBuffer_SaveReadiness(&g_replayBuffer);
            if (ready != REPLAY_SAVE_STARTED) {
                ShowSaveRefusal(ready, TRUE);
                return 0;
            }
            Markers_Add(&g_replayBuffer.markers, GetTickCount64());
            TriggerClip(hwnd, CLIP_TRIGGER_AUTO_CLIP, trigger.profileId, NULL,
                        trigger.beforeSec, trigger.afterSec, trigger.saveLabel, "");
            return 0;
        }
        
        case WM_AUTOCLIP_SAVE_COMPLETE: {
            BOOL success = (BOOL)wParam;
            ReplaySaveResult* result = (ReplaySaveResult*)lParam;
            Logger_Log("WM_AUTOCLIP_SAVE_COMPLETE: success=%d\n", success);
            InterlockedExchange(&g_replaySaveInFlight, 0);
            DebugConsole_Print("SAVE %s\n", success ? "COMPLETE - clip saved!" : "FAILED");
            if (success) {
                /* Write companion .txt and .bmp next to the clip (debug mode only) */
                if (DebugConsole_IsOpen() && result) {
                    KillFeedSampler* kfs = (KillFeedSampler*)g_replayBuffer.killFeedSampler;
                    if (kfs) {
                        KillFeedSampler_WriteTriggerContext(kfs, result->path, TRUE);
                    }
                }
                PlaySound(TEXT("SystemNotification"), NULL, SND_ALIAS | SND_ASYNC);
                ShowClipSavedNotice(NOTICE_AUTOCLIP_SAVED_FMT, result);
            } else {
                PlaySound(TEXT("SystemHand"), NULL, SND_ALIAS | SND_ASYNC);
                Notice_Show(NOTICE_FAILURE, NOTICE_TEXT_AUTOCLIP_FAILED);
            }
            free(result);
            return 0;
        }
        
        case WM_TRAYICON:
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                // Left click or double-click on tray icon - restore window
                TrayIcon_Restore(g_controlWnd, g_overlayWnd, g_windows.settingsWnd);
            } else if (lParam == WM_RBUTTONUP) {
                // Right click - show context menu
                POINT pt;
                GetCursorPos(&pt);
                
                HMENU hMenu = CreatePopupMenu();
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_SHOW, "Show");
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_OPEN_CLIPS, "Open clips folder");
                AppendMenuA(hMenu, MF_SEPARATOR, 0, NULL);
                AppendMenuA(hMenu, MF_STRING, ID_TRAY_EXIT, "Exit");
                
                SetForegroundWindow(hwnd);
                int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, 
                                         pt.x, pt.y, 0, hwnd, NULL);
                DestroyMenu(hMenu);
                
                if (cmd != 0) {
                    PostMessage(hwnd, WM_COMMAND, (WPARAM)cmd, 0);
                }
            }
            return 0;
        
        case WM_DESTROY:
            if (g_uiFont) { DeleteObject(g_uiFont); g_uiFont = NULL; }
            if (g_iconFont) { DeleteObject(g_iconFont); g_iconFont = NULL; }
            if (g_iconFontSmall) { DeleteObject(g_iconFontSmall); g_iconFontSmall = NULL; }
            if (g_ctlBgBrush) { DeleteObject(g_ctlBgBrush); g_ctlBgBrush = NULL; }
            return 0;
    }
    
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// Helper: Calculate aspect ratio dimensions (returns width:height ratio multiplied by 1000)
void GetAspectRatioDimensions(int aspectIndex, int* ratioW, int* ratioH) {
    // 0=Native, 1=16:9, 2=9:16, 3=1:1, 4=4:5, 5=16:10, 6=4:3, 7=21:9, 8=32:9
    switch (aspectIndex) {
        case 1: *ratioW = 16; *ratioH = 9; break;   // 16:9 (YouTube, Standard)
        case 2: *ratioW = 9;  *ratioH = 16; break;  // 9:16 (TikTok, Shorts, Reels)
        case 3: *ratioW = 1;  *ratioH = 1; break;   // 1:1 (Square - Instagram)
        case 4: *ratioW = 4;  *ratioH = 5; break;   // 4:5 (Instagram Portrait)
        case 5: *ratioW = 16; *ratioH = 10; break;  // 16:10
        case 6: *ratioW = 4;  *ratioH = 3; break;   // 4:3
        case 7: *ratioW = 21; *ratioH = 9; break;   // 21:9 (Ultrawide)
        case 8: *ratioW = 32; *ratioH = 9; break;   // 32:9 (Super Ultrawide)
        default: *ratioW = 0; *ratioH = 0; break;   // Native
    }
}

// Helper: Calculate aspect ratio rect centered on monitor bounds
static RECT CalculateAspectRect(RECT monBounds, int aspectW, int aspectH) {
    int monW = monBounds.right - monBounds.left;
    int monH = monBounds.bottom - monBounds.top;
    
    int rectW, rectH;
    
    // Fit to monitor while maintaining aspect ratio
    if (monW * aspectH > monH * aspectW) {
        // Monitor is wider than aspect ratio - fit to height
        rectH = monH;
        rectW = (rectH * aspectW) / aspectH;
    } else {
        // Monitor is taller than aspect ratio - fit to width
        rectW = monW;
        rectH = (rectW * aspectH) / aspectW;
    }
    
    // Center on monitor
    RECT result;
    result.left = monBounds.left + (monW - rectW) / 2;
    result.top = monBounds.top + (monH - rectH) / 2;
    result.right = result.left + rectW;
    result.bottom = result.top + rectH;
    
    return result;
}

// Update preview border based on current replay capture source
void UpdateReplayPreview(void) {
    // Hide any existing overlay first
    AreaSelector_Hide();
    
    // Show appropriate preview based on capture source
    switch (g_config.replayCaptureSource) {
        case MODE_MONITOR: {
            RECT monBounds;
            if (Capture_GetMonitorBoundsByIndex(g_config.replayMonitorIndex, &monBounds)) {
                // Check if aspect ratio is set (not Native)
                if (g_config.replayAspectRatio > 0) {
                    int ratioW, ratioH;
                    GetAspectRatioDimensions(g_config.replayAspectRatio, &ratioW, &ratioH);
                    
                    // Use saved area rect if valid, otherwise calculate default
                    RECT aspectRect = g_config.replayAreaRect;
                    int areaW = aspectRect.right - aspectRect.left;
                    int areaH = aspectRect.bottom - aspectRect.top;
                    
                    // Validate saved area is within monitor and has correct aspect ratio
                    // If not, calculate a new default centered rect
                    BOOL needsRecalc = FALSE;
                    if (areaW <= 0 || areaH <= 0) needsRecalc = TRUE;
                    if (aspectRect.left < monBounds.left || aspectRect.right > monBounds.right) needsRecalc = TRUE;
                    if (aspectRect.top < monBounds.top || aspectRect.bottom > monBounds.bottom) needsRecalc = TRUE;
                    
                    if (needsRecalc) {
                        aspectRect = CalculateAspectRect(monBounds, ratioW, ratioH);
                        g_config.replayAreaRect = aspectRect;
                    }
                    
                    AreaSelector_Show(aspectRect, TRUE);  // Allow moving aspect ratio regions
                } else {
                    // Native - show overlay covering full monitor (locked, no moving)
                    AreaSelector_Show(monBounds, FALSE);
                }
            }
            break;
        }
        default:
            break;
    }
    
    // Ensure settings window and control panel stay on top of the preview overlays
    if (g_windows.settingsWnd) {
        SetWindowPos(g_windows.settingsWnd, HWND_TOPMOST, 0, 0, 0, 0, 
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (g_controlWnd) {
        SetWindowPos(g_controlWnd, HWND_TOPMOST, 0, 0, 0, 0, 
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

// Save area selector position to config
void SaveAreaSelectorPosition(void) {
    if (AreaSelector_IsVisible()) {
        AreaSelector_GetRect(&g_config.replayAreaRect);
    }
}

// REMOVED: SETTINGS WINDOW CREATION HELPERS section - now in settings_dialog.c

// Crosshair indicator window procedure
static LRESULT CALLBACK CrosshairWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            
            RECT rect;
            GetClientRect(hwnd, &rect);
            
            // Dark background
            HBRUSH bgBrush = CreateSolidBrush(RGB(30, 30, 30));
            FillRect(hdc, &rect, bgBrush);
            DeleteObject(bgBrush);
            
            // Draw crosshair
            HPEN bluePen = CreatePen(PS_SOLID, 2, RGB(0, 120, 215));
            HPEN oldPen = (HPEN)SelectObject(hdc, bluePen);
            
            int cx = (rect.right - rect.left) / 2;
            int cy = (rect.bottom - rect.top) / 2;
            
            MoveToEx(hdc, cx, 0, NULL);
            LineTo(hdc, cx, rect.bottom);
            MoveToEx(hdc, 0, cy, NULL);
            LineTo(hdc, rect.right, cy);
            
            SelectObject(hdc, oldPen);
            DeleteObject(bluePen);
            
            // Draw size text
            if (!IsRectEmpty(&g_selection.selectedRect)) {
                char sizeText[64];
                int w = g_selection.selectedRect.right - g_selection.selectedRect.left;
                int h = g_selection.selectedRect.bottom - g_selection.selectedRect.top;
                snprintf(sizeText, sizeof(sizeText), "%d x %d", w, h);
                
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(255, 255, 255));
                
                RECT textRect = rect;
                textRect.top = rect.bottom - 20;
                DrawTextA(hdc, sizeText, -1, &textRect, DT_CENTER | DT_VCENTER);
            }
            
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// Timer display font

