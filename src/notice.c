/*
 * notice.c - One small notice window for save, refusal, auto-clip, and marker
 */

#include "notice.h"

#include "capture.h"
#include "config.h"
#include "constants.h"
#include "logger.h"
#include "ui_draw.h"

#include <string.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#define NOTICE_TIMER_ID     1
#define NOTICE_DURATION_MS  2500
#define NOTICE_MARGIN_X     24
#define NOTICE_MARGIN_Y     72
#define NOTICE_MIN_W        180
#define NOTICE_MAX_W        720
#define NOTICE_HEIGHT       40
#define NOTICE_TEXT_MAX     180

extern AppConfig g_config;
extern CaptureState g_capture;

typedef struct {
    HWND wnd;
    HFONT font;
    HBRUSH bg;
    NoticeKind kind;
    char text[NOTICE_TEXT_MAX];
    BOOL affinityTried;
    BOOL affinityOk;
} NoticeWindow;

#define NOTICE_WINDOW_CLASS "LWSRNotice"

static NoticeWindow g_notice;
static HINSTANCE g_noticeInstance;

static const char* const kSaveResultText[] = {
    NULL,
    "Replay is not running",
    "Replay is not ready yet",
    "A save is already in progress",
    "No new frames are arriving from the screen. The clip was not saved.",
    "Replay has stopped. Open Settings."
};
C_ASSERT((sizeof(kSaveResultText) / sizeof(kSaveResultText[0])) == (REPLAY_SAVE_BUFFER_FAILED + 1));

const char* Notice_SaveResultText(ReplaySaveStatus result) {
    LWSR_ASSERT((int)result >= 0 && (int)result < (int)(sizeof(kSaveResultText) / sizeof(kSaveResultText[0])));
    if ((int)result < 0 || (int)result >= (int)(sizeof(kSaveResultText) / sizeof(kSaveResultText[0]))) {
        return NULL;
    }
    return kSaveResultText[result];
}

static void PaintNotice(HDC hdc);
static LRESULT CALLBACK NoticeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

static BOOL EnsureNoticeWindow(void) {
    WNDCLASSEXA wc;

    if (g_notice.wnd) return TRUE;

    g_noticeInstance = GetModuleHandle(NULL);
    if (!g_noticeInstance) return FALSE;

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = NoticeWndProc;
    wc.hInstance = g_noticeInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = NOTICE_WINDOW_CLASS;
    if (!RegisterClassExA(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return FALSE;
    }

    g_notice.font = CreateFontW(
        -15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_notice.bg = CreateSolidBrush(RGB(32, 32, 32));
    if (!g_notice.font || !g_notice.bg) {
        Notice_Shutdown();
        return FALSE;
    }

    g_notice.wnd = CreateWindowExA(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        NOTICE_WINDOW_CLASS,
        NULL,
        WS_POPUP,
        -32000, -32000, NOTICE_MIN_W, NOTICE_HEIGHT,
        NULL, NULL, g_noticeInstance, NULL);
    if (!g_notice.wnd) {
        Notice_Shutdown();
        return FALSE;
    }
    /* Full opacity. Layered + transparent is what makes the window click-through. */
    SetLayeredWindowAttributes(g_notice.wnd, 0, 255, LWA_ALPHA);
    ApplyRoundedCorners(g_notice.wnd);
    return TRUE;
}

static BOOL ExcludeFromCapture(void) {
    if (!g_notice.wnd) return FALSE;
    if (!g_notice.affinityTried) {
        g_notice.affinityTried = TRUE;
        g_notice.affinityOk = SetWindowDisplayAffinity(g_notice.wnd, WDA_EXCLUDEFROMCAPTURE);
        if (!g_notice.affinityOk) {
            Logger_Log("Notice: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed (%lu)\n",
                       GetLastError());
        }
    }
    return g_notice.affinityOk;
}

static void NoticeRect(int width, int height, int* x, int* y) {
    RECT mon;
    int left;
    int top;

    mon = g_capture.outputDesc.DesktopCoordinates;
    if (IsRectEmpty(&mon) && g_config.replayMonitorIndex >= 0) {
        Capture_GetMonitorBoundsByIndex(g_config.replayMonitorIndex, &mon);
    }
    if (IsRectEmpty(&mon)) {
        HMONITOR hMon = MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfo(hMon, &mi)) {
            mon = mi.rcMonitor;
        }
    }
    left = mon.right - width - NOTICE_MARGIN_X;
    top = mon.bottom - height - NOTICE_MARGIN_Y;
    if (left < mon.left) left = mon.left;
    if (top < mon.top) top = mon.top;
    *x = left;
    *y = top;
}

static int NoticeWidth(const char* text) {
    HDC hdc;
    HFONT old;
    SIZE sz;
    int width;

    width = NOTICE_MIN_W;
    hdc = GetDC(g_notice.wnd);
    if (!hdc) return width;
    old = (HFONT)SelectObject(hdc, g_notice.font);
    sz.cx = 0;
    sz.cy = 0;
    if (GetTextExtentPoint32A(hdc, text, (int)strlen(text), &sz)) {
        width = sz.cx + 28;
    }
    SelectObject(hdc, old);
    ReleaseDC(g_notice.wnd, hdc);
    if (width < NOTICE_MIN_W) width = NOTICE_MIN_W;
    if (width > NOTICE_MAX_W) width = NOTICE_MAX_W;
    return width;
}

void Notice_Show(NoticeKind kind, const char* text) {
    int width;
    int x;
    int y;

    LWSR_ASSERT(kind == NOTICE_SUCCESS || kind == NOTICE_FAILURE);
    if (!text) text = "";
    if (!EnsureNoticeWindow()) {
        Logger_Log("Notice: window create failed (%lu)\n", GetLastError());
        return;
    }
    if (!ExcludeFromCapture()) return;

    g_notice.kind = kind;
    strncpy(g_notice.text, text, NOTICE_TEXT_MAX - 1);
    g_notice.text[NOTICE_TEXT_MAX - 1] = '\0';
    Logger_Log("Notice: %s\n", g_notice.text);

    width = NoticeWidth(g_notice.text);
    NoticeRect(width, NOTICE_HEIGHT, &x, &y);
    KillTimer(g_notice.wnd, NOTICE_TIMER_ID);
    SetWindowPos(g_notice.wnd, HWND_TOPMOST, x, y, width, NOTICE_HEIGHT,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_notice.wnd, NULL, FALSE);
    SetTimer(g_notice.wnd, NOTICE_TIMER_ID, NOTICE_DURATION_MS, NULL);
}

void Notice_Shutdown(void) {
    if (g_notice.wnd) {
        KillTimer(g_notice.wnd, NOTICE_TIMER_ID);
        DestroyWindow(g_notice.wnd);
        g_notice.wnd = NULL;
    }
    if (g_notice.font) {
        DeleteObject(g_notice.font);
        g_notice.font = NULL;
    }
    if (g_notice.bg) {
        DeleteObject(g_notice.bg);
        g_notice.bg = NULL;
    }
    g_notice.affinityTried = FALSE;
    g_notice.affinityOk = FALSE;
    g_notice.text[0] = '\0';
}

static void PaintNotice(HDC hdc) {
    RECT rc;
    RECT bar;
    RECT textRc;
    HBRUSH accentBrush;
    HFONT oldFont;
    COLORREF accent;

    GetClientRect(g_notice.wnd, &rc);
    if (g_notice.bg) {
        FillRect(hdc, &rc, g_notice.bg);
    }
    DrawRoundedRectAA(hdc, &rc, 6, RGB(32, 32, 32), RGB(60, 60, 60));

    accent = (g_notice.kind == NOTICE_SUCCESS)
        ? RGB(80, 180, 90)
        : RGB(BORDER_COLOR_R, BORDER_COLOR_G, BORDER_COLOR_B);
    bar = rc;
    bar.right = bar.left + 4;
    accentBrush = CreateSolidBrush(accent);
    if (accentBrush) {
        FillRect(hdc, &bar, accentBrush);
        DeleteObject(accentBrush);
    }

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));
    oldFont = (HFONT)SelectObject(hdc, g_notice.font);
    textRc = rc;
    textRc.left += 12;
    textRc.right -= 8;
    DrawTextA(hdc, g_notice.text, -1, &textRc,
              DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, oldFont);
}

static LRESULT CALLBACK NoticeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_TIMER:
            if (wParam == NOTICE_TIMER_ID) {
                KillTimer(hwnd, NOTICE_TIMER_ID);
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            PaintNotice(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }

    return DefWindowProc(hwnd, msg, wParam, lParam);
}
