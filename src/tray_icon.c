/*
 * tray_icon.c - System tray icon management
 * 
 * Handles system tray icon, minimize to tray, and restore functionality.
 * Extracted from overlay.c for better separation of concerns.
 */

#include <windows.h>
#include <shellapi.h>
#include "tray_icon.h"
#include "action_toolbar.h"
#include "logger.h"

/* Tray icon state */
typedef enum {
    TRAY_ICON_SOURCE_NONE = 0,
    TRAY_ICON_SOURCE_RESOURCE = 1,
    TRAY_ICON_SOURCE_STOCK = 2
} TrayIconSource;

static NOTIFYICONDATAA g_iconData = {0};
static BOOL g_minimizedToTray = FALSE;
static HICON g_trayHIcon = NULL;
static TrayIconSource g_iconSource = TRAY_ICON_SOURCE_NONE;
static BOOL g_overlayWasVisible = FALSE;
static BOOL g_settingsWasVisible = FALSE;

static HICON LoadTrayIconFromResource(void) {
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    return (HICON)LoadImageA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(1),
                             IMAGE_ICON, cx, cy, 0);
}

BOOL TrayIcon_Add(HWND controlWnd) {
    g_iconData.cbSize = sizeof(NOTIFYICONDATAA);
    g_iconData.hWnd = controlWnd;
    g_iconData.uID = 1;
    g_iconData.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_iconData.uCallbackMessage = WM_TRAYICON;
    
    if (!g_trayHIcon) {
        g_trayHIcon = LoadTrayIconFromResource();
        g_iconSource = g_trayHIcon ? TRAY_ICON_SOURCE_RESOURCE : TRAY_ICON_SOURCE_STOCK;
    }
    g_iconData.hIcon = g_trayHIcon ? g_trayHIcon : LoadIcon(NULL, IDI_APPLICATION);
    strncpy(g_iconData.szTip, "LWSR - Screen Recorder", sizeof(g_iconData.szTip) - 1);
    g_iconData.szTip[sizeof(g_iconData.szTip) - 1] = '\0';

    if (Shell_NotifyIconA(NIM_ADD, &g_iconData)) return TRUE;
    /* Already present, or Explorer dropped it. Converge on one icon. */
    Shell_NotifyIconA(NIM_DELETE, &g_iconData);
    if (Shell_NotifyIconA(NIM_ADD, &g_iconData)) return TRUE;
    Logger_Log("TrayIcon_Add: Shell_NotifyIconA(NIM_ADD) failed, GetLastError=%lu\n", GetLastError());
    return FALSE;
}

void TrayIcon_LogIconSource(void) {
    if (g_iconSource == TRAY_ICON_SOURCE_RESOURCE) {
        Logger_Log("TrayIcon_Add: loaded icon from exe resource 1\n");
    } else if (g_iconSource == TRAY_ICON_SOURCE_STOCK) {
        Logger_Log("TrayIcon_Add: resource icon load failed, using IDI_APPLICATION\n");
    }
}

void TrayIcon_Remove(void) {
    if (!Shell_NotifyIconA(NIM_DELETE, &g_iconData)) {
        Logger_Log("TrayIcon_Remove: Shell_NotifyIconA(NIM_DELETE) failed, GetLastError=%lu", GetLastError());
    }
    if (g_trayHIcon) {
        DestroyIcon(g_trayHIcon);
        g_trayHIcon = NULL;
    }
}

void TrayIcon_Minimize(HWND controlWnd, HWND overlayWnd, HWND settingsWnd) {
    if (g_minimizedToTray) return;

    g_overlayWasVisible = overlayWnd && IsWindowVisible(overlayWnd);
    g_settingsWasVisible = settingsWnd && IsWindowVisible(settingsWnd);
    
    /* Hide all windows */
    ShowWindow(controlWnd, SW_HIDE);
    ShowWindow(overlayWnd, SW_HIDE);
    ActionToolbar_Hide();
    if (settingsWnd) ShowWindow(settingsWnd, SW_HIDE);
    
    g_minimizedToTray = TRUE;
}

void TrayIcon_Restore(HWND controlWnd, HWND overlayWnd, HWND settingsWnd) {
    if (!g_minimizedToTray) return;
    
    ShowWindow(controlWnd, SW_SHOW);
    if (g_overlayWasVisible && overlayWnd) {
        ShowWindow(overlayWnd, SW_SHOW);
    }
    if (g_settingsWasVisible && settingsWnd) {
        ShowWindow(settingsWnd, SW_SHOW);
    }
    SetForegroundWindow(controlWnd);
    
    g_overlayWasVisible = FALSE;
    g_settingsWasVisible = FALSE;
    g_minimizedToTray = FALSE;
}

BOOL TrayIcon_IsMinimized(void) {
    return g_minimizedToTray;
}

void TrayIcon_SetMinimized(BOOL minimized) {
    g_minimizedToTray = minimized;
}
