/*
 * tray_icon.h - System tray icon management
 * 
 * Handles system tray icon, minimize to tray, and restore functionality.
 */

#ifndef TRAY_ICON_H
#define TRAY_ICON_H

#include <windows.h>
#include "constants.h"  /* WM_TRAYICON */

/* Put the tray icon in the notification area. Safe to call again. */
BOOL TrayIcon_Add(HWND controlWnd);

/* Log which icon Add loaded. Call after the logger is initialized. */
void TrayIcon_LogIconSource(void);

/* Remove tray icon (call before shutdown) */
void TrayIcon_Remove(void);

/* Minimize all windows to tray (hides control, overlay, action toolbar, settings) */
void TrayIcon_Minimize(HWND controlWnd, HWND overlayWnd, HWND settingsWnd);

/* Restore windows that were visible before TrayIcon_Minimize. */
void TrayIcon_Restore(HWND controlWnd, HWND overlayWnd, HWND settingsWnd);

/* Check if currently minimized to tray */
BOOL TrayIcon_IsMinimized(void);

#endif // TRAY_ICON_H
