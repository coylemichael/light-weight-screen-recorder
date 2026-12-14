/*
 * settings_dialog.c - Settings window UI and control handling
 *
 * Extracted from overlay.c to reduce complexity.
 * Handles the settings dialog window creation, display, and event handling.
 */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <stdio.h>

#include "settings_dialog.h"
#include "config.h"
#include "capture.h"
#include "audio_device.h"
#include "aac_encoder.h"
#include "replay_buffer.h"
#include "util.h"
#include "logger.h"
#include "constants.h"
#include "mem_utils.h"
#include "overlay.h"
#include "debug_console.h"
#include "game_profile.h"

#pragma comment(lib, "comctl32.lib")

/* ============================================================================
 * EXTERNAL GLOBALS
 * ============================================================================ */

extern AppConfig g_config;
extern ReplayBufferState g_replayBuffer;
extern CaptureState g_capture;
extern HWND g_controlWnd;

/* Forward declarations from overlay.c (still needed for preview/area functions) */
extern void UpdateReplayPreview(void);
extern void AreaSelector_Hide(void);
extern void AreaSelector_Shutdown(void);
extern BOOL AreaSelector_IsVisible(void);
extern void AreaSelector_GetRect(RECT* rect);
extern void GetAspectRatioDimensions(int aspectIndex, int* ratioW, int* ratioH);
extern void SaveAreaSelectorPosition(void);

/* Forward declarations for region debug overlay */
static void AutoClipRegionOverlay_Show(void);
static void AutoClipRegionOverlay_Hide(void);

/* Hotkey IDs HOTKEY_REPLAY_SAVE, HOTKEY_MARKER defined in constants.h */

/* ============================================================================
 * MODULE-LEVEL STATE
 * ============================================================================ */

static HWND s_settingsWnd = NULL;
static HFONT s_settingsFont = NULL;
static HFONT s_settingsSmallFont = NULL;
static HBRUSH s_settingsBgBrush = NULL;
static HBRUSH s_editBrush = NULL;
static HINSTANCE s_hInstance = NULL;
static HWND* s_externalHandleRef = NULL;  /* For updating caller's reference */

/* A hotkey the user can rebind from a button. The marker key is held all the
 * time; the save keys are held by the control window while replay buffers. */
typedef struct {
    int buttonId;
    int hotkeyId;
    int* key;
    BOOL clearable;     /* Delete or Backspace while capturing sets it to none */
} HotkeyBinding;

static const HotkeyBinding s_hotkeys[] = {
    { ID_BTN_REPLAY_HOTKEY, HOTKEY_REPLAY_SAVE,       &g_config.replaySaveKey,      FALSE },
    { ID_BTN_SHORT_HOTKEY,  HOTKEY_REPLAY_SHORT_SAVE, &g_config.replayShortSaveKey, TRUE  },
    { ID_BTN_MARKER_HOTKEY, HOTKEY_MARKER,            &g_config.markerKey,          FALSE },
};

/* The binding waiting for a key press, or NULL. */
static const HotkeyBinding* s_capturing = NULL;

/* Tab state */
static SettingsTab s_currentTab = SETTINGS_TAB_GENERAL;

/* Log child-control creation failures without aborting the dialog. Downstream
 * use (SendMessage, AddToSection, ShowSection) already tolerates NULL HWNDs,
 * so a failed control just leaves a visible gap and a diagnostic line.
 * Per docs/tracking/may26review/plan/settings_dialog.md item 9. */
#define CHECK_CTL(h_) do { \
    if (!(h_)) Logger_Log("settings_dialog: control creation failed at %s:%d (err=%lu)\n", \
                          __FILE__, __LINE__, (unsigned long)GetLastError()); \
} while (0)

/* Control handle arrays for each tab section (max 48 controls for Video which is larger) */
#define MAX_SECTION_CONTROLS 48
static HWND s_generalControls[MAX_SECTION_CONTROLS];
static HWND s_audioControls[MAX_SECTION_CONTROLS];
static HWND s_videoControls[MAX_SECTION_CONTROLS];
static HWND s_autoClipControls[MAX_SECTION_CONTROLS];
static int s_generalControlCount = 0;
static int s_audioControlCount = 0;
static int s_videoControlCount = 0;
static int s_autoClipControlCount = 0;

/* Auto-clip region debug overlay state (definitions live further down with
 * the overlay window proc; forward-declared here so the per-game UI created
 * in CreateGeneralSection and the WM_COMMAND handlers can reference them). */
static HWND s_regionOverlayWnd = NULL;
static GameProfile* s_selectedProfile = NULL;
static void UpdateRegionOverlayBitmap(void);

/* ============================================================================
 * HELPER FUNCTIONS
 * ============================================================================ */

static const HotkeyBinding* FindHotkeyBinding(int buttonId) {
    for (int i = 0; i < (int)ARRAYSIZE(s_hotkeys); i++) {
        if (s_hotkeys[i].buttonId == buttonId) return &s_hotkeys[i];
    }
    return NULL;
}

/* Binds vk (0 = none) and registers it, or keeps the old key and returns FALSE
 * when another hotkey uses vk or registration fails. */
static BOOL ApplyHotkey(const HotkeyBinding* binding, int vk) {
    int oldKey = *binding->key;
    BOOL ok;

    for (int i = 0; i < (int)ARRAYSIZE(s_hotkeys); i++) {
        if (&s_hotkeys[i] != binding && vk != 0 && *s_hotkeys[i].key == vk) {
            Logger_Log("Hotkey 0x%02X is already bound to hotkey %d; keeping old key=0x%02X\n",
                       vk, s_hotkeys[i].hotkeyId, oldKey);
            return FALSE;
        }
    }

    *binding->key = vk;
    if (binding->hotkeyId == HOTKEY_MARKER) {
        UnregisterHotKey(g_controlWnd, HOTKEY_MARKER);
        ok = RegisterHotKey(g_controlWnd, HOTKEY_MARKER, 0, vk);
        if (!ok) {
            Logger_Log("RegisterHotKey marker key failed (GetLastError=%lu)\n", GetLastError());
            *binding->key = oldKey;
            RegisterHotKey(g_controlWnd, HOTKEY_MARKER, 0, oldKey);
        }
    } else {
        /* WM_SYNC_REPLAY_HOTKEY releases the previous key, then registers
         * this one only while replay is buffering. */
        ok = g_controlWnd && SendMessage(g_controlWnd, WM_SYNC_REPLAY_HOTKEY, (WPARAM)binding->hotkeyId, 0);
        if (!ok) {
            *binding->key = oldKey;
            if (g_controlWnd) SendMessage(g_controlWnd, WM_SYNC_REPLAY_HOTKEY, 0, 0);
        }
    }
    Logger_Log("Hotkey %s VK=0x%02X (hotkey %d)\n", ok ? "changed to" : "kept", *binding->key, binding->hotkeyId);
    return ok;
}

/**
 * Convert a virtual key code to a human-readable key name.
 */
static void GetKeyNameFromVK(int vk, char* buffer, int bufSize) {
    // Handle special keys first
    switch (vk) {
        case VK_F1: case VK_F2: case VK_F3: case VK_F4:
        case VK_F5: case VK_F6: case VK_F7: case VK_F8:
        case VK_F9: case VK_F10: case VK_F11: case VK_F12:
            snprintf(buffer, bufSize, "F%d", vk - VK_F1 + 1);
            return;
        case VK_F13: case VK_F14: case VK_F15: case VK_F16:
        case VK_F17: case VK_F18: case VK_F19: case VK_F20:
        case VK_F21: case VK_F22: case VK_F23: case VK_F24:
            snprintf(buffer, bufSize, "F%d", vk - VK_F13 + 13);
            return;
        case VK_NUMPAD0: case VK_NUMPAD1: case VK_NUMPAD2: case VK_NUMPAD3:
        case VK_NUMPAD4: case VK_NUMPAD5: case VK_NUMPAD6: case VK_NUMPAD7:
        case VK_NUMPAD8: case VK_NUMPAD9:
            snprintf(buffer, bufSize, "Num %d", vk - VK_NUMPAD0);
            return;
        case VK_MULTIPLY:    strncpy(buffer, "Num *", bufSize); return;
        case VK_ADD:         strncpy(buffer, "Num +", bufSize); return;
        case VK_SUBTRACT:    strncpy(buffer, "Num -", bufSize); return;
        case VK_DECIMAL:     strncpy(buffer, "Num .", bufSize); return;
        case VK_DIVIDE:      strncpy(buffer, "Num /", bufSize); return;
        case VK_PRIOR:       strncpy(buffer, "Page Up", bufSize); return;
        case VK_NEXT:        strncpy(buffer, "Page Down", bufSize); return;
        case VK_END:         strncpy(buffer, "End", bufSize); return;
        case VK_HOME:        strncpy(buffer, "Home", bufSize); return;
        case VK_LEFT:        strncpy(buffer, "Left", bufSize); return;
        case VK_UP:          strncpy(buffer, "Up", bufSize); return;
        case VK_RIGHT:       strncpy(buffer, "Right", bufSize); return;
        case VK_DOWN:        strncpy(buffer, "Down", bufSize); return;
        case VK_INSERT:      strncpy(buffer, "Insert", bufSize); return;
        case VK_DELETE:      strncpy(buffer, "Delete", bufSize); return;
        case VK_SPACE:       strncpy(buffer, "Space", bufSize); return;
        case VK_TAB:         strncpy(buffer, "Tab", bufSize); return;
        case VK_RETURN:      strncpy(buffer, "Enter", bufSize); return;
        case VK_BACK:        strncpy(buffer, "Backspace", bufSize); return;
        case VK_ESCAPE:      strncpy(buffer, "Escape", bufSize); return;
        case VK_PAUSE:       strncpy(buffer, "Pause", bufSize); return;
        case VK_CAPITAL:     strncpy(buffer, "Caps Lock", bufSize); return;
        case VK_NUMLOCK:     strncpy(buffer, "Num Lock", bufSize); return;
        case VK_SCROLL:      strncpy(buffer, "Scroll Lock", bufSize); return;
        case VK_SNAPSHOT:    strncpy(buffer, "Print Screen", bufSize); return;
        case VK_OEM_1:       strncpy(buffer, ";", bufSize); return;
        case VK_OEM_PLUS:    strncpy(buffer, "=", bufSize); return;
        case VK_OEM_COMMA:   strncpy(buffer, ",", bufSize); return;
        case VK_OEM_MINUS:   strncpy(buffer, "-", bufSize); return;
        case VK_OEM_PERIOD:  strncpy(buffer, ".", bufSize); return;
        case VK_OEM_2:       strncpy(buffer, "/", bufSize); return;
        case VK_OEM_3:       strncpy(buffer, "`", bufSize); return;
        case VK_OEM_4:       strncpy(buffer, "[", bufSize); return;
        case VK_OEM_5:       strncpy(buffer, "\\", bufSize); return;
        case VK_OEM_6:       strncpy(buffer, "]", bufSize); return;
        case VK_OEM_7:       strncpy(buffer, "'", bufSize); return;
    }
    
    // For letter keys (A-Z)
    if (vk >= 'A' && vk <= 'Z') {
        snprintf(buffer, bufSize, "%c", (char)vk);
        return;
    }
    
    // For number keys (0-9)
    if (vk >= '0' && vk <= '9') {
        snprintf(buffer, bufSize, "%c", (char)vk);
        return;
    }
    
    // Fall back to GetKeyNameText
    UINT scanCode = MapVirtualKey(vk, MAPVK_VK_TO_VSC);
    if (scanCode != 0) {
        GetKeyNameTextA(scanCode << 16, buffer, bufSize);
        if (buffer[0] != '\0') return;
    }
    
    // Last resort: show hex code
    snprintf(buffer, bufSize, "Key 0x%02X", vk);
}

static void ShowHotkey(HWND hwnd, const HotkeyBinding* binding) {
    char keyName[64];
    if (*binding->key == 0) {
        strncpy(keyName, "None", sizeof(keyName));
    } else {
        GetKeyNameFromVK(*binding->key, keyName, sizeof(keyName));
    }
    SetWindowTextA(GetDlgItem(hwnd, binding->buttonId), keyName);
}

/**
 * Populate an audio dropdown with devices.
 * Returns the index that matches the given deviceId, or 0 if not found.
 */
static int PopulateAudioDropdown(HWND comboBox, const AudioDeviceList* devices, const char* selectedDeviceId) {
    if (!comboBox || !devices) return 0;
    
    int selectedIdx = 0;
    int currentIdx = 0;
    
    /* Add "None (Disabled)" option */
    int itemIdx = (int)SendMessageA(comboBox, CB_ADDSTRING, 0, (LPARAM)"None (Disabled)");
    SendMessageA(comboBox, CB_SETITEMDATA, itemIdx, (LPARAM)NULL);
    currentIdx++;
    
    /* Add separator for outputs (system audio) */
    itemIdx = (int)SendMessageA(comboBox, CB_ADDSTRING, 0, (LPARAM)"--- System Audio (Loopback) ---");
    SendMessageA(comboBox, CB_SETITEMDATA, itemIdx, (LPARAM)NULL);
    currentIdx++;
    
    /* Add output devices */
    for (int i = 0; i < devices->count; i++) {
        if (devices->devices[i].type == AUDIO_DEVICE_OUTPUT) {
            char displayName[160];
            if (devices->devices[i].isDefault) {
                snprintf(displayName, sizeof(displayName), "%s (Default)", devices->devices[i].name);
            } else {
                strncpy(displayName, devices->devices[i].name, sizeof(displayName) - 1);
                displayName[sizeof(displayName) - 1] = '\0';
            }
            itemIdx = (int)SendMessageA(comboBox, CB_ADDSTRING, 0, (LPARAM)displayName);
            SendMessageA(comboBox, CB_SETITEMDATA, itemIdx, (LPARAM)devices->devices[i].id);
            
            if (selectedDeviceId && selectedDeviceId[0] != '\0' &&
                strcmp(devices->devices[i].id, selectedDeviceId) == 0) {
                selectedIdx = currentIdx;
            }
            currentIdx++;
        }
    }
    
    /* Add separator for inputs (microphones) */
    itemIdx = (int)SendMessageA(comboBox, CB_ADDSTRING, 0, (LPARAM)"--- Microphones ---");
    SendMessageA(comboBox, CB_SETITEMDATA, itemIdx, (LPARAM)NULL);
    currentIdx++;
    
    /* Add input devices */
    for (int i = 0; i < devices->count; i++) {
        if (devices->devices[i].type == AUDIO_DEVICE_INPUT) {
            char displayName[160];
            if (devices->devices[i].isDefault) {
                snprintf(displayName, sizeof(displayName), "%s (Default)", devices->devices[i].name);
            } else {
                strncpy(displayName, devices->devices[i].name, sizeof(displayName) - 1);
                displayName[sizeof(displayName) - 1] = '\0';
            }
            itemIdx = (int)SendMessageA(comboBox, CB_ADDSTRING, 0, (LPARAM)displayName);
            SendMessageA(comboBox, CB_SETITEMDATA, itemIdx, (LPARAM)devices->devices[i].id);
            
            if (selectedDeviceId && selectedDeviceId[0] != '\0' &&
                strcmp(devices->devices[i].id, selectedDeviceId) == 0) {
                selectedIdx = currentIdx;
            }
            currentIdx++;
        }
    }
    
    return selectedIdx;
}

/**
 * Update the RAM estimate display for replay buffer settings.
 */
static void UpdateReplayRAMEstimate(HWND hwnd) {
    int hours = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_HOURS), CB_GETCURSEL, 0, 0);
    int mins = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_MINS), CB_GETCURSEL, 0, 0);
    int secs = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_SECS), CB_GETCURSEL, 0, 0);
    int duration = hours * 3600 + mins * 60 + secs;
    if (duration < 1) duration = 1;
    
    int fpsIdx = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_FPS), CB_GETCURSEL, 0, 0);
    int fpsValues[] = { 30, 60, 120, 240 };
    int fps = (fpsIdx >= 0 && fpsIdx < 4) ? fpsValues[fpsIdx] : 60;
    
    /* Get resolution based on source selection */
    int srcIdx = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_SOURCE), CB_GETCURSEL, 0, 0);
    int monCount = GetSystemMetrics(SM_CMONITORS);
    int width = 1920, height = 1080;
    
    if (srcIdx < monCount) {
        /* Get monitor dimensions and apply aspect ratio */
        HWND cmbAspect = GetDlgItem(hwnd, ID_CMB_REPLAY_ASPECT);
        int sel = (int)SendMessage(cmbAspect, CB_GETCURSEL, 0, 0);
        int aspectIdx = (int)SendMessage(cmbAspect, CB_GETITEMDATA, sel, 0);
        
        /* Selected monitor's dimensions, primary as fallback */
        RECT mon;
        if (srcIdx >= 0 && Capture_GetMonitorBoundsByIndex(srcIdx, &mon)) {
            width = mon.right - mon.left;
            height = mon.bottom - mon.top;
        } else {
            width = GetSystemMetrics(SM_CXSCREEN);
            height = GetSystemMetrics(SM_CYSCREEN);
        }
        
        /* Apply aspect ratio if not native */
        if (aspectIdx > 0) {
            int ratioW, ratioH;
            GetAspectRatioDimensions(aspectIdx, &ratioW, &ratioH);
            if (ratioW > 0 && ratioH > 0) {
                /* Calculate dimensions maintaining aspect while fitting in monitor */
                if (width * ratioH > height * ratioW) {
                    /* Fit to height */
                    width = (height * ratioW) / ratioH;
                } else {
                    /* Fit to width */
                    height = (width * ratioH) / ratioW;
                }
            }
        }
    }
    
    QualityPreset quality = (QualityPreset)SendMessage(GetDlgItem(hwnd, ID_CMB_QUALITY), CB_GETCURSEL, 0, 0);
    int totalMB = ReplayBuffer_EstimateRAMUsage(duration, width, height, fps, quality);
    
    char ramText[128];
    if (totalMB >= 1024) {
        snprintf(ramText, sizeof(ramText), "up to ~%.1f GB RAM", totalMB / 1024.0);
    } else {
        snprintf(ramText, sizeof(ramText), "up to ~%d MB RAM", totalMB);
    }
    
    SetWindowTextA(GetDlgItem(hwnd, ID_STATIC_REPLAY_RAM), ramText);
    
    double mbps = Util_VideoBitrateCeiling(width, height, fps, quality) / 1000000.0;
    char calcText[256];
    snprintf(calcText, sizeof(calcText), 
             "%dx%d @ %d fps (max %.0f Mbps)", 
             width, height, fps, mbps);
    SetWindowTextA(GetDlgItem(hwnd, ID_STATIC_REPLAY_CALC), calcText);
}

/* ============================================================================
 * SETTINGS LAYOUT HELPERS
 * ============================================================================ */

/* Settings layout parameters */
typedef struct {
    int y;              /* Current Y position */
    int labelX;         /* X position for labels */
    int labelW;         /* Label width */
    int controlX;       /* X position for controls */
    int controlW;       /* Control width */
    int rowH;           /* Row height */
    int contentW;       /* Total content width */
    HFONT font;         /* Standard font */
    HFONT smallFont;    /* Small font */
} SettingsLayout;

/* ============================================================================
 * TAB SWITCHING HELPERS
 * ============================================================================ */

/**
 * Add a control to a section's control array for show/hide management.
 */
static void AddToSection(HWND hwnd, HWND* controls, int* count) {
    LWSR_ASSERT(*count < MAX_SECTION_CONTROLS);
    if (*count < MAX_SECTION_CONTROLS) {
        controls[(*count)++] = hwnd;
    } else {
        Logger_Log("AddToSection: MAX_SECTION_CONTROLS (%d) exceeded; control dropped\n",
                   MAX_SECTION_CONTROLS);
    }
}

/**
 * Show or hide all controls in a section.
 * Uses SetWindowPos with SWP_NOREDRAW to prevent white flash.
 */
static void ShowSection(HWND* controls, int count, BOOL show) {
    for (int i = 0; i < count; i++) {
        if (controls[i]) {
            /* Use SetWindowPos to avoid visual artifacts during show/hide */
            SetWindowPos(controls[i], NULL, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOREDRAW |
                (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        }
    }
}

/**
 * Switch to a specific tab, showing its controls and hiding others.
 * Uses deferred redraw to prevent white flash artifacts.
 */
static void FitWindowToSection(HWND* controls, int count) {
    if (!s_settingsWnd) return;
    int bottom = 0;
    for (int i = 0; i < count; i++) {
        RECT r;
        if (!controls[i] || !GetWindowRect(controls[i], &r)) continue;
        /* A combo box reports its dropped-down height; its visible part is the edit field */
        COMBOBOXINFO cbi = { sizeof(cbi) };
        POINT pt = { 0, GetComboBoxInfo(controls[i], &cbi) ? r.top + cbi.rcItem.bottom + 4 : r.bottom };
        ScreenToClient(s_settingsWnd, &pt);
        if (pt.y > bottom) bottom = pt.y;
    }
    RECT wr = { 0, 0, SETTINGS_WIDTH, bottom + 20 };
    AdjustWindowRectEx(&wr, (DWORD)GetWindowLongPtr(s_settingsWnd, GWL_STYLE), FALSE,
                       (DWORD)GetWindowLongPtr(s_settingsWnd, GWL_EXSTYLE));
    SetWindowPos(s_settingsWnd, NULL, 0, 0, SETTINGS_WIDTH, wr.bottom - wr.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Overlay_PlaceSettings(s_settingsWnd);
}

static void SwitchToTab(SettingsTab tab) {
    s_currentTab = tab;
    
    /* Defer painting during control show/hide */
    if (s_settingsWnd) {
        SendMessage(s_settingsWnd, WM_SETREDRAW, FALSE, 0);
    }
    
    /* Hide all sections first */
    ShowSection(s_generalControls, s_generalControlCount, FALSE);
    ShowSection(s_audioControls, s_audioControlCount, FALSE);
    ShowSection(s_videoControls, s_videoControlCount, FALSE);
    ShowSection(s_autoClipControls, s_autoClipControlCount, FALSE);
    
    /* Show the selected section */
    switch (tab) {
        case SETTINGS_TAB_GENERAL:
            ShowSection(s_generalControls, s_generalControlCount, TRUE);
            FitWindowToSection(s_generalControls, s_generalControlCount);
            break;
        case SETTINGS_TAB_AUDIO:
            ShowSection(s_audioControls, s_audioControlCount, TRUE);
            FitWindowToSection(s_audioControls, s_audioControlCount);
            break;
        case SETTINGS_TAB_VIDEO:
            ShowSection(s_videoControls, s_videoControlCount, TRUE);
            FitWindowToSection(s_videoControls, s_videoControlCount);
            break;
        case SETTINGS_TAB_AUTOCLIP:
            ShowSection(s_autoClipControls, s_autoClipControlCount, TRUE);
            FitWindowToSection(s_autoClipControls, s_autoClipControlCount);
            break;
    }
    
    /* Re-enable painting and force full redraw */
    if (s_settingsWnd) {
        SendMessage(s_settingsWnd, WM_SETREDRAW, TRUE, 0);
        RedrawWindow(s_settingsWnd, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

/* ============================================================================
 * SECTION CREATORS - Each creates controls for a specific tab
 * ============================================================================ */

/**
 * Create GENERAL tab controls:
 * - Capture mouse cursor checkbox
 * - Show recording border checkbox  
 * - Time limit (enable + h/m/s dropdowns)
 * - Save to (path + browse)
 * - Debug logging checkbox
 */
static void CreateGeneralSection(HWND hwnd, SettingsLayout* layout) {
    s_generalControlCount = 0;
    HWND ctl;
    
    /* Capture mouse cursor */
    ctl = CreateWindowW(L"BUTTON", L"Capture mouse cursor",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX, layout->y, 200, 24, hwnd, (HMENU)ID_CHK_MOUSE, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_MOUSE, g_config.captureMouse ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Show recording border */
    ctl = CreateWindowW(L"BUTTON", L"Show recording border",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX + 220, layout->y, 200, 24, hwnd, (HMENU)ID_CHK_BORDER, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_BORDER, g_config.showRecordingBorder ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += 38;
    
    /* Time limit label */
    ctl = CreateWindowW(L"STATIC", L"Time limit",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Calculate time from seconds */
    int totalSecs = g_config.maxRecordingSeconds;
    if (totalSecs < 0) totalSecs = 0;
    int hours = totalSecs / 3600;
    int mins = (totalSecs % 3600) / 60;
    int secs = totalSecs % 60;
    
    /* Hours dropdown */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX, layout->y, 55, 300, hwnd, (HMENU)ID_CMB_HOURS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SendMessage(ctl, CB_SETITEMHEIGHT, (WPARAM)-1, 18);
    for (int i = 0; i <= 24; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, hours, 0);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"h",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 58, layout->y, 15, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Minutes dropdown */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX + 78, layout->y, 55, 300, hwnd, (HMENU)ID_CMB_MINUTES, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SendMessage(ctl, CB_SETITEMHEIGHT, (WPARAM)-1, 18);
    for (int i = 0; i <= 59; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, mins, 0);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"m",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 136, layout->y, 18, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Seconds dropdown */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX + 158, layout->y, 55, 300, hwnd, (HMENU)ID_CMB_SECONDS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SendMessage(ctl, CB_SETITEMHEIGHT, (WPARAM)-1, 18);
    for (int i = 0; i <= 59; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, secs, 0);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"s",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 216, layout->y, 15, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);

    ctl = CreateWindowW(L"STATIC", L"0 = no limit",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 236, layout->y, 110, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;
    
    /* Save path label */
    ctl = CreateWindowW(L"STATIC", L"Save to",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y + 1, layout->labelW, 22, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Save path edit */
    ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_AUTOHSCROLL,
        layout->controlX, layout->y, layout->controlW - 80, 22, hwnd, (HMENU)ID_EDT_PATH, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SetWindowTextA(ctl, g_config.savePath);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Browse button */
    ctl = CreateWindowW(L"BUTTON", L"Browse",
        WS_CHILD | BS_PUSHBUTTON,
        layout->controlX + layout->controlW - 72, layout->y, 72, 22, hwnd, (HMENU)ID_BTN_BROWSE, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH + 12;
    
    /* Separator */
    ctl = CreateWindowW(L"STATIC", L"",
        WS_CHILD | SS_ETCHEDHORZ,
        layout->labelX, layout->y, layout->contentW, 2, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += 14;
    
    /* Marker hotkey label */
    ctl = CreateWindowW(L"STATIC", L"Marker Hotkey",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Marker hotkey button */
    {
        char keyName[64];
        GetKeyNameFromVK(g_config.markerKey, keyName, sizeof(keyName));
        ctl = CreateWindowExA(0, "BUTTON", keyName,
            WS_CHILD | BS_PUSHBUTTON,
            layout->controlX, layout->y, 100, 24, hwnd, (HMENU)ID_BTN_MARKER_HOTKEY, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);
    }
    layout->y += layout->rowH;
    
    /* Control bar position */
    ctl = CreateWindowW(L"STATIC", L"Control Bar",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    ctl = CreateWindowW(L"BUTTON", L"Reset position",
        WS_CHILD | BS_PUSHBUTTON,
        layout->controlX, layout->y, 100, 24, hwnd, (HMENU)ID_BTN_RESET_BAR, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"Hold Ctrl and drag the bar to move it",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 110, layout->y, 300, 24, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;
    
    /* Debug logging checkbox */
    ctl = CreateWindowW(L"BUTTON", L"Enable debug logging (creates log files in Debug folder)",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX, layout->y, 400, 24, hwnd, (HMENU)ID_CHK_DEBUG_LOGGING, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_DEBUG_LOGGING, g_config.debugLogging ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH + 12;
    
    /* ── Auto-Clip Section ── */
    ctl = CreateWindowW(L"STATIC", L"",
        WS_CHILD | SS_ETCHEDHORZ,
        layout->labelX, layout->y, layout->contentW, 2, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += 14;
    
    /* Enable auto-clip checkbox */
    ctl = CreateWindowW(L"BUTTON", L"Per-game auto-clip (kill / event detection)",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX, layout->y, 420, 24, hwnd, (HMENU)ID_CHK_AUTOCLIP_ENABLED, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_AUTOCLIP_ENABLED, g_config.autoClipEnabled ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;

    /* Game dropdown — populated from game catalog (bin/games/*.ini) */
    {
        if (!s_selectedProfile && GameProfile_GetCount() > 0) {
            s_selectedProfile = GameProfile_GetByIndex(0);
        }

        ctl = CreateWindowW(L"STATIC", L"Game",
            WS_CHILD | SS_CENTERIMAGE,
            layout->labelX, layout->y, layout->labelW, 22, hwnd, NULL, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);

        HWND combo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VSCROLL | CBS_DROPDOWNLIST | WS_TABSTOP,
            layout->controlX, layout->y, 200, 200, hwnd,
            (HMENU)ID_CMB_AUTOCLIP_GAME, s_hInstance, NULL);
        CHECK_CTL(combo);
        SendMessage(combo, WM_SETFONT, (WPARAM)layout->font, TRUE);

        int catalogCount = GameProfile_GetCount();
        int selectedIdx = 0;
        if (catalogCount == 0) {
            SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)"(no games installed)");
            EnableWindow(combo, FALSE);
        } else {
            for (int i = 0; i < catalogCount; i++) {
                GameProfile* p = GameProfile_GetByIndex(i);
                if (!p) continue;
                SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)p->displayName);
                if (p == s_selectedProfile) selectedIdx = i;
            }
        }
        SendMessage(combo, CB_SETCURSEL, (WPARAM)selectedIdx, 0);
        AddToSection(combo, s_generalControls, &s_generalControlCount);
        layout->y += layout->rowH;
    }

    /* Per-game enabled checkbox (toggles s_selectedProfile->userEnabled) */
    {
        BOOL gameEnabled = s_selectedProfile ? s_selectedProfile->userEnabled : FALSE;
        ctl = CreateWindowW(L"BUTTON", L"Enable detection for this game",
            WS_CHILD | BS_AUTOCHECKBOX,
            layout->labelX + 16, layout->y, 300, 24, hwnd,
            (HMENU)ID_CHK_AUTOCLIP_GAME_ENABLED, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
        CheckDlgButton(hwnd, ID_CHK_AUTOCLIP_GAME_ENABLED, gameEnabled ? BST_CHECKED : BST_UNCHECKED);
        EnableWindow(ctl, s_selectedProfile != NULL);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);
        layout->y += layout->rowH;
    }

    /* Show regions checkbox (debug overlay) */
    ctl = CreateWindowW(L"BUTTON", L"Show detection region (calibration)",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX + 16, layout->y, 300, 24, hwnd, (HMENU)ID_CHK_AUTOCLIP_SHOW_REGIONS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_AUTOCLIP_SHOW_REGIONS, g_config.autoClipShowRegions ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;

    /* Debug console checkbox */
    ctl = CreateWindowW(L"BUTTON", L"Debug console (live detector feed)",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX + 16, layout->y, 300, 24, hwnd, (HMENU)ID_CHK_AUTOCLIP_DEBUG_CONSOLE, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_AUTOCLIP_DEBUG_CONSOLE, DebugConsole_IsOpen() ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;
    
    {
        int cooldownSec = GameProfile_GetActiveCooldownSec(s_selectedProfile);
        char cdBuf[16];
        BOOL hasGame = s_selectedProfile != NULL;
        ctl = CreateWindowW(L"STATIC", L"Cooldown (sec)",
            WS_CHILD | SS_CENTERIMAGE,
            layout->labelX, layout->y, layout->labelW, 22, hwnd, NULL, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);

        snprintf(cdBuf, sizeof(cdBuf), "%d", cooldownSec);
        ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_NUMBER | ES_CENTER,
            layout->controlX + 155, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUTOCLIP_COOLDOWN, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
        SetWindowTextA(ctl, cdBuf);
        EnableWindow(ctl, hasGame);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);

        ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
            WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
            layout->controlX, layout->y, 150, 26, hwnd, (HMENU)ID_SLD_AUTOCLIP_COOLDOWN, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(AUTOCLIP_COOLDOWN_MIN_SEC, AUTOCLIP_COOLDOWN_MAX_SEC));
        SendMessage(ctl, TBM_SETPOS, TRUE, cooldownSec);
        EnableWindow(ctl, hasGame);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);
    }
    layout->y += layout->rowH;
    
    /* Before kill */
    ctl = CreateWindowW(L"STATIC", L"Before kill (sec)",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 22, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    {
        char bfBuf[16];
        snprintf(bfBuf, sizeof(bfBuf), "%d", g_config.autoClipBeforeSec);
        ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_NUMBER | ES_CENTER,
            layout->controlX + 155, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUTOCLIP_BEFORE, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
        SetWindowTextA(ctl, bfBuf);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);
    }
    ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
        WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
        layout->controlX, layout->y, 150, 26, hwnd, (HMENU)ID_SLD_AUTOCLIP_BEFORE, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(AUTOCLIP_BEFORE_MIN_SEC, AUTOCLIP_BEFORE_MAX_SEC));
    SendMessage(ctl, TBM_SETPOS, TRUE, g_config.autoClipBeforeSec);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    ctl = CreateWindowW(L"STATIC", L"0 = whole buffer",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 200, layout->y, 120, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;
    
    /* Save delay label */
    ctl = CreateWindowW(L"STATIC", L"After kill (sec)",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 22, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    
    /* Save delay value label */
    {
        char dlBuf[16];
        snprintf(dlBuf, sizeof(dlBuf), "%d", g_config.autoClipDelaySec);
        ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_NUMBER | ES_CENTER,
            layout->controlX + 155, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUTOCLIP_DELAY, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
        SetWindowTextA(ctl, dlBuf);
        AddToSection(ctl, s_generalControls, &s_generalControlCount);
    }
    
    /* Save delay slider */
    ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
        WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
        layout->controlX, layout->y, 150, 26, hwnd, (HMENU)ID_SLD_AUTOCLIP_DELAY, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(AUTOCLIP_DELAY_MIN_SEC, AUTOCLIP_DELAY_MAX_SEC));
    SendMessage(ctl, TBM_SETPOS, TRUE, g_config.autoClipDelaySec);
    AddToSection(ctl, s_generalControls, &s_generalControlCount);
    layout->y += layout->rowH;
}

/**
 * Create VIDEO tab controls:
 * - Quality dropdown
 * - Frame Rate dropdown
 * - Replay Buffer: Enable, Source, Aspect, Duration, RAM, Hotkey
 */
static void CreateVideoSection(HWND hwnd, SettingsLayout* layout) {
    s_videoControlCount = 0;
    HWND ctl;
    
    /* Quality label */
    ctl = CreateWindowW(L"STATIC", L"Quality",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y + 3, layout->labelW, 20, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Quality dropdown */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST,
        layout->controlX, layout->y, layout->controlW, 120, hwnd, (HMENU)ID_CMB_QUALITY, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"Good (smaller files)");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"High");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"Ultra");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"Maximum (largest files)");
    SendMessage(ctl, CB_SETCURSEL, g_config.quality, 0);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH;
    
    /* Frame Rate label */
    ctl = CreateWindowW(L"STATIC", L"Frame Rate",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y + 3, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Frame Rate dropdown */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST,
        layout->controlX, layout->y, 120, 120, hwnd, (HMENU)ID_CMB_REPLAY_FPS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"30 fps");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"60 fps");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"120 fps");
    SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)L"240 fps");
    int fpsIdx = 1; /* Default 60fps */
    int fpsValues[] = { 30, 60, 120, 240 };
    for (int i = 0; i < 4; i++) {
        if (g_config.replayFPS == fpsValues[i]) { fpsIdx = i; break; }
    }
    SendMessage(ctl, CB_SETCURSEL, fpsIdx, 0);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Note about FPS usage */
    ctl = CreateWindowW(L"STATIC", L"(used for replay buffer; regular recording captures at display refresh rate)",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 130, layout->y + 3, 320, 20, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH + 8;
    
    /* ========== REPLAY BUFFER SECTION ========== */
    
    /* Enable replay checkbox */
    ctl = CreateWindowW(L"BUTTON", L"Enable replay buffer (records constantly in background)",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX, layout->y, 400, 24, hwnd, (HMENU)ID_CHK_REPLAY_ENABLED, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_REPLAY_ENABLED, g_config.replayEnabled ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += 32;
    
    /* Source label */
    ctl = CreateWindowW(L"STATIC", L"Source",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Source dropdown */
    HWND cmbSource = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX, layout->y, 250, 200, hwnd, (HMENU)ID_CMB_REPLAY_SOURCE, s_hInstance, NULL);
    CHECK_CTL(cmbSource);
    SendMessage(cmbSource, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(cmbSource, s_videoControls, &s_videoControlCount);
    
    int monCount = GetSystemMetrics(SM_CMONITORS);
    for (int i = 0; i < monCount; i++) {
        WCHAR buf[64];
        RECT monBounds;
        BOOL isPrimary = FALSE;
        if (Capture_GetMonitorBoundsByIndex(i, &monBounds)) {
            POINT pt = { monBounds.left, monBounds.top };
            HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
            if (hMon) {
                MONITORINFO mi;
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hMon, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY)) {
                    isPrimary = TRUE;
                }
            }
        }
        if (isPrimary) {
            wsprintfW(buf, L"Monitor %d (primary)", i + 1);
        } else {
            wsprintfW(buf, L"Monitor %d", i + 1);
        }
        SendMessageW(cmbSource, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    
    int resolved = Capture_ResolveMonitor(g_config.replayMonitorId, sizeof(g_config.replayMonitorId),
                                          g_config.replayMonitorIndex);
    if (resolved >= 0) g_config.replayMonitorIndex = resolved;
    SendMessage(cmbSource, CB_SETCURSEL, g_config.replayMonitorIndex, 0);
    layout->y += layout->rowH;
    
    /* Aspect Ratio label */
    ctl = CreateWindowW(L"STATIC", L"Aspect Ratio",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Aspect dropdown — item data stores the Util_GetAspectRatioDimensions index */
    HWND cmbAspect = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST,
        layout->controlX, layout->y, 180, 120, hwnd, (HMENU)ID_CMB_REPLAY_ASPECT, s_hInstance, NULL);
    CHECK_CTL(cmbAspect);
    SendMessage(cmbAspect, WM_SETFONT, (WPARAM)layout->font, TRUE);
    
    /* Each entry: {label, aspectIndex matching Util_GetAspectRatioDimensions} */
    struct { const WCHAR* label; int aspectIdx; } aspectItems[] = {
        { L"Native (full screen)", 0 },
        { L"16:9 (centered)",      1 },
        { L"4:3 (centered)",       6 },
        { L"21:9 (ultrawide)",     7 },
    };
    int aspectItemCount = sizeof(aspectItems) / sizeof(aspectItems[0]);
    int selectedComboIdx = 0;
    for (int i = 0; i < aspectItemCount; i++) {
        int idx = (int)SendMessageW(cmbAspect, CB_ADDSTRING, 0, (LPARAM)aspectItems[i].label);
        SendMessage(cmbAspect, CB_SETITEMDATA, idx, (LPARAM)aspectItems[i].aspectIdx);
        if (aspectItems[i].aspectIdx == g_config.replayAspectRatio) {
            selectedComboIdx = idx;
        }
    }
    SendMessage(cmbAspect, CB_SETCURSEL, selectedComboIdx, 0);
    AddToSection(cmbAspect, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH;
    
    /* Duration label */
    ctl = CreateWindowW(L"STATIC", L"Duration",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    int durSecs = g_config.replayDuration;
    if (durSecs < 1) durSecs = 30;
    int durH = durSecs / 3600;
    int durM = (durSecs % 3600) / 60;
    int durS = durSecs % 60;
    
    /* Duration hours */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX, layout->y, 50, 300, hwnd, (HMENU)ID_CMB_REPLAY_HOURS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    for (int i = 0; i <= 1; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, durH > 1 ? 1 : durH, 0);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"h",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 53, layout->y, 15, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Duration minutes */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX + 70, layout->y, 50, 300, hwnd, (HMENU)ID_CMB_REPLAY_MINS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    for (int i = 0; i <= 59; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, durM, 0);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"m",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 123, layout->y, 18, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Duration seconds */
    ctl = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->controlX + 142, layout->y, 50, 300, hwnd, (HMENU)ID_CMB_REPLAY_SECS, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    for (int i = 0; i <= 59; i++) {
        WCHAR buf[8]; wsprintfW(buf, L"%d", i);
        SendMessageW(ctl, CB_ADDSTRING, 0, (LPARAM)buf);
    }
    SendMessage(ctl, CB_SETCURSEL, durS, 0);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    ctl = CreateWindowW(L"STATIC", L"s",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 195, layout->y, 15, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH;
    
    /* RAM estimate label */
    ctl = CreateWindowW(L"STATIC", L"RAM Usage",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* RAM value display */
    ctl = CreateWindowW(L"STATIC", L"~0 MB RAM",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX, layout->y, 100, 26, hwnd, (HMENU)ID_STATIC_REPLAY_RAM, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* RAM calculation details */
    ctl = CreateWindowW(L"STATIC", L"",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 105, layout->y, 250, 26, hwnd, (HMENU)ID_STATIC_REPLAY_CALC, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH;
    
    /* Save hotkey label */
    ctl = CreateWindowW(L"STATIC", L"Save Hotkey",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    /* Save hotkey button */
    char keyName[64];
    GetKeyNameFromVK(g_config.replaySaveKey, keyName, sizeof(keyName));
    ctl = CreateWindowExA(0, "BUTTON", keyName,
        WS_CHILD | BS_PUSHBUTTON,
        layout->controlX, layout->y, 100, 24, hwnd, (HMENU)ID_BTN_REPLAY_HOTKEY, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    layout->y += layout->rowH;
    
    ctl = CreateWindowW(L"STATIC", L"Short Clip",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, layout->labelW, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    ctl = CreateWindowExA(0, "BUTTON", "",
        WS_CHILD | BS_PUSHBUTTON,
        layout->controlX, layout->y, 100, 24, hwnd, (HMENU)ID_BTN_SHORT_HOTKEY, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    ShowHotkey(hwnd, FindHotkeyBinding(ID_BTN_SHORT_HOTKEY));
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
    
    {
        char secBuf[16];
        snprintf(secBuf, sizeof(secBuf), "%d", g_config.replayShortClipSeconds);
        ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | ES_NUMBER | ES_CENTER,
            layout->controlX + 110, layout->y + 2, 40, 20, hwnd, (HMENU)ID_EDT_SHORT_CLIP_SECS, s_hInstance, NULL);
        CHECK_CTL(ctl);
        SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
        SetWindowTextA(ctl, secBuf);
        AddToSection(ctl, s_videoControls, &s_videoControlCount);
    }
    
    ctl = CreateWindowW(L"STATIC", L"sec   (Delete while choosing the key clears it)",
        WS_CHILD | SS_CENTERIMAGE,
        layout->controlX + 155, layout->y, 280, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    AddToSection(ctl, s_videoControls, &s_videoControlCount);
}

/**
 * Create AUDIO tab controls:
 * - Enable checkbox
 * - Source 1 dropdown + volume slider + edit
 * - Source 2 dropdown + volume slider + edit
 * - Source 3 dropdown + volume slider + edit
 */
static void CreateAudioSection(HWND hwnd, SettingsLayout* layout) {
    s_audioControlCount = 0;
    HWND ctl;
    
    /* Enable checkbox */
    ctl = CreateWindowW(L"BUTTON", L"Enable audio recording",
        WS_CHILD | BS_AUTOCHECKBOX,
        layout->labelX, layout->y, 250, 24, hwnd, (HMENU)ID_CHK_AUDIO_ENABLED, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    CheckDlgButton(hwnd, ID_CHK_AUDIO_ENABLED, g_config.audioEnabled ? BST_CHECKED : BST_UNCHECKED);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    layout->y += 32;
    
    /* Enumerate audio devices */
    static AudioDeviceList audioDevices;
    AudioDevice_Enumerate(&audioDevices);
    
    /* Audio source 1 */
    ctl = CreateWindowW(L"STATIC", L"Source 1",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, 60, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    HWND cmbAudio1 = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->labelX + 65, layout->y, 330, 200, hwnd, (HMENU)ID_CMB_AUDIO_SOURCE1, s_hInstance, NULL);
    CHECK_CTL(cmbAudio1);
    SendMessage(cmbAudio1, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(cmbAudio1, s_audioControls, &s_audioControlCount);
    
    ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
        WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
        layout->labelX + 400, layout->y, 120, 26, hwnd, (HMENU)ID_SLD_AUDIO_VOLUME1, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(0, AUDIO_VOLUME_MAX));
    SendMessage(ctl, TBM_SETPOS, TRUE, g_config.audioVolume1);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    char volBuf1[16];
    snprintf(volBuf1, sizeof(volBuf1), "%d", g_config.audioVolume1);
    ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_NUMBER | ES_CENTER,
        layout->labelX + 525, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUDIO_VOL1, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    SetWindowTextA(ctl, volBuf1);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    layout->y += 30;
    
    /* Audio source 2 */
    ctl = CreateWindowW(L"STATIC", L"Source 2",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, 60, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    HWND cmbAudio2 = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->labelX + 65, layout->y, 330, 200, hwnd, (HMENU)ID_CMB_AUDIO_SOURCE2, s_hInstance, NULL);
    CHECK_CTL(cmbAudio2);
    SendMessage(cmbAudio2, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(cmbAudio2, s_audioControls, &s_audioControlCount);
    
    ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
        WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
        layout->labelX + 400, layout->y, 120, 26, hwnd, (HMENU)ID_SLD_AUDIO_VOLUME2, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(0, AUDIO_VOLUME_MAX));
    SendMessage(ctl, TBM_SETPOS, TRUE, g_config.audioVolume2);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    char volBuf2[16];
    snprintf(volBuf2, sizeof(volBuf2), "%d", g_config.audioVolume2);
    ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_NUMBER | ES_CENTER,
        layout->labelX + 525, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUDIO_VOL2, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    SetWindowTextA(ctl, volBuf2);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    layout->y += 30;
    
    /* Audio source 3 */
    ctl = CreateWindowW(L"STATIC", L"Source 3",
        WS_CHILD | SS_CENTERIMAGE,
        layout->labelX, layout->y, 60, 26, hwnd, NULL, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    HWND cmbAudio3 = CreateWindowW(L"COMBOBOX", L"",
        WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
        layout->labelX + 65, layout->y, 330, 200, hwnd, (HMENU)ID_CMB_AUDIO_SOURCE3, s_hInstance, NULL);
    CHECK_CTL(cmbAudio3);
    SendMessage(cmbAudio3, WM_SETFONT, (WPARAM)layout->font, TRUE);
    AddToSection(cmbAudio3, s_audioControls, &s_audioControlCount);
    
    ctl = CreateWindowW(TRACKBAR_CLASSW, L"",
        WS_CHILD | TBS_HORZ | TBS_NOTICKS | TBS_TRANSPARENTBKGND,
        layout->labelX + 400, layout->y, 120, 26, hwnd, (HMENU)ID_SLD_AUDIO_VOLUME3, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, TBM_SETRANGE, TRUE, MAKELPARAM(0, AUDIO_VOLUME_MAX));
    SendMessage(ctl, TBM_SETPOS, TRUE, g_config.audioVolume3);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    char volBuf3[16];
    snprintf(volBuf3, sizeof(volBuf3), "%d", g_config.audioVolume3);
    ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | ES_NUMBER | ES_CENTER,
        layout->labelX + 525, layout->y + 2, 40, 20, hwnd, (HMENU)ID_LBL_AUDIO_VOL3, s_hInstance, NULL);
    CHECK_CTL(ctl);
    SendMessage(ctl, WM_SETFONT, (WPARAM)layout->smallFont, TRUE);
    SetWindowTextA(ctl, volBuf3);
    AddToSection(ctl, s_audioControls, &s_audioControlCount);
    
    /* Populate audio dropdowns */
    SendMessage(cmbAudio1, CB_SETCURSEL, PopulateAudioDropdown(cmbAudio1, &audioDevices, g_config.audioSource1), 0);
    SendMessage(cmbAudio2, CB_SETCURSEL, PopulateAudioDropdown(cmbAudio2, &audioDevices, g_config.audioSource2), 0);
    SendMessage(cmbAudio3, CB_SETCURSEL, PopulateAudioDropdown(cmbAudio3, &audioDevices, g_config.audioSource3), 0);
}

/* ============================================================================
 * SETTINGS WINDOW PROCEDURE
 * ============================================================================ */

/* Replay-duration apply-on-close: in-place Stop/Start during editing races the
 * buffer thread and leaks the NVENC encoder when Stop times out (see crash
 * 2026-05-27). We now collect the new duration into g_config during editing
 * and perform a single Stop/Start only when the settings dialog closes. The
 * actual Stop/Start runs on a worker thread so the UI does not stall (Stop can
 * block up to 5s waiting for the buffer thread to drain). */
static int s_replayDurationAtOpen = -1;
/* Reload requests since the worker last caught up; nonzero means a worker is running. */
static LONG s_replayReloadRequests = 0;

typedef enum ReplayReloadReason {
    REPLAY_RELOAD_QUALITY,
    REPLAY_RELOAD_FPS,
    REPLAY_RELOAD_DURATION,
    REPLAY_RELOAD_AUTOCLIP_PROFILE,
    REPLAY_RELOAD_AUDIO_SOURCE1,
    REPLAY_RELOAD_AUDIO_SOURCE2,
    REPLAY_RELOAD_AUDIO_SOURCE3,
    REPLAY_RELOAD_MONITOR,
    REPLAY_RELOAD_ASPECT,
    REPLAY_RELOAD_ENABLED
} ReplayReloadReason;

static const char* ReplayReloadReasonText(ReplayReloadReason reason) {
    switch (reason) {
        case REPLAY_RELOAD_QUALITY:          return "quality change";
        case REPLAY_RELOAD_FPS:              return "FPS change";
        case REPLAY_RELOAD_DURATION:         return "duration on close";
        case REPLAY_RELOAD_AUTOCLIP_PROFILE: return "per-game auto-clip toggle";
        case REPLAY_RELOAD_AUDIO_SOURCE1:    return "audio source 1";
        case REPLAY_RELOAD_AUDIO_SOURCE2:    return "audio source 2";
        case REPLAY_RELOAD_AUDIO_SOURCE3:    return "audio source 3";
        case REPLAY_RELOAD_MONITOR:          return "replay monitor";
        case REPLAY_RELOAD_ASPECT:           return "aspect ratio";
        case REPLAY_RELOAD_ENABLED:          return "replay enable toggle";
        default:                             return "?";
    }
}

static DWORD WINAPI ReplayReloadWorker(LPVOID param) {
    (void)param;
    LONG seen;
    do {
        seen = InterlockedCompareExchange(&s_replayReloadRequests, 0, 0);
        Logger_Log("Replay reload worker: Stop, then Start if enabled=%d\n", g_config.replayEnabled);
        Logger_ResetHeartbeat(THREAD_BUFFER);
        if (!ReplayBuffer_Stop(&g_replayBuffer)) {
            Logger_Log("Replay reload worker: Stop timed out; refusing restart to avoid overlapping buffer threads\n");
            InterlockedExchange(&s_replayReloadRequests, 0);
            break;
        }
        if (g_config.replayEnabled && !ReplayBuffer_Start(&g_replayBuffer, &g_config)) {
            Logger_Log("Replay reload worker: Start failed after successful Stop\n");
        }
    } while (InterlockedCompareExchange(&s_replayReloadRequests, 0, seen) != seen);
    PostMessage(g_controlWnd, WM_SYNC_REPLAY_HOTKEY, 0, 0);
    Logger_Log("Replay reload worker: done\n");
    return 0;
}

/* Schedule an async replay buffer Stop/Start. Every start and stop of the
 * buffer from settings goes through here, so the worker is the only owner.
 * In-place Stop/Start on the UI thread races the buffer thread and leaks
 * the NVENC encoder when Stop times out (crash 2026-05-27).
 * Requests during a run make the worker loop again; it re-reads g_config
 * each pass, so the final values win. */
static void ScheduleReplayReload(const char* reason) {
    if (InterlockedIncrement(&s_replayReloadRequests) != 1) {
        Logger_Log("ScheduleReplayReload(%s): reload in flight, worker will run again\n",
                   reason ? reason : "?");
        return;
    }
    Logger_Log("ScheduleReplayReload(%s): dispatching worker (async)\n",
               reason ? reason : "?");
    HANDLE hThr = CreateThread(NULL, 0, ReplayReloadWorker, NULL, 0, NULL);
    if (hThr) {
        CloseHandle(hThr);
    } else {
        Logger_Log("ScheduleReplayReload: CreateThread failed, falling back to inline\n");
        ReplayReloadWorker(NULL);
    }
}

static void ScheduleReplayPipelineReload(ReplayReloadReason reason) {
    ScheduleReplayReload(ReplayReloadReasonText(reason));
}

static void ShowSelectedCooldown(HWND hwnd, int sec) {
    char buf[16];
    HWND slider = GetDlgItem(hwnd, ID_SLD_AUTOCLIP_COOLDOWN);
    HWND edit = GetDlgItem(hwnd, ID_LBL_AUTOCLIP_COOLDOWN);
    snprintf(buf, sizeof(buf), "%d", sec);
    if (slider) SendMessage(slider, TBM_SETPOS, TRUE, sec);
    if (edit) SetWindowTextA(edit, buf);
}

static void CommitSelectedCooldown(HWND hwnd, int sec) {
    if (!s_selectedProfile) return;
    if (sec < AUTOCLIP_COOLDOWN_MIN_SEC) sec = AUTOCLIP_COOLDOWN_MIN_SEC;
    if (sec > AUTOCLIP_COOLDOWN_MAX_SEC) sec = AUTOCLIP_COOLDOWN_MAX_SEC;
    ShowSelectedCooldown(hwnd, sec);
    if (GameProfile_GetActiveCooldownSec(s_selectedProfile) == sec) return;
    s_selectedProfile->userCooldownSec = sec;
    s_selectedProfile->userHasCooldown = TRUE;
    GameProfile_SaveUserOverrides(s_selectedProfile);
}

static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            s_settingsWnd = hwnd;  /* SwitchToTab below sizes the window, before CreateWindowEx returns */
            s_replayDurationAtOpen = g_config.replayDuration;
            s_capturing = NULL;
            /* Create fonts (NULL-checked: GDI failures yield NULL handles that
             * silently no-op on WM_SETFONT — log so failures aren't invisible). */
            s_settingsFont = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            s_settingsSmallFont = CreateFontW(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            s_settingsBgBrush = CreateSolidBrush(RGB(32, 32, 32));
            s_editBrush = CreateSolidBrush(RGB(45, 45, 45));
            if (!s_settingsFont || !s_settingsSmallFont || !s_settingsBgBrush || !s_editBrush) {
                Logger_Log("WM_CREATE: GDI allocation failed (font=%p smallFont=%p bg=%p edit=%p)\n",
                           (void*)s_settingsFont, (void*)s_settingsSmallFont,
                           (void*)s_settingsBgBrush, (void*)s_editBrush);
            }
            
            /* Initialize layout parameters - same starting position for all tabs */
            SettingsLayout layout = {
                .y = 16,
                .labelX = 20,
                .labelW = 100,
                .controlX = 130,
                .controlW = 460,
                .rowH = 32,
                .contentW = 570,
                .font = s_settingsFont,
                .smallFont = s_settingsSmallFont
            };
            
            /* Create all tab sections - each resets layout.y internally */
            /* Controls are created without WS_VISIBLE - SwitchToTab shows them */
            SettingsLayout generalLayout = layout;
            CreateGeneralSection(hwnd, &generalLayout);
            
            SettingsLayout videoLayout = layout;
            CreateVideoSection(hwnd, &videoLayout);
            
            SettingsLayout audioLayout = layout;
            CreateAudioSection(hwnd, &audioLayout);
            
            /* Show default tab (General) and update RAM estimate.
             * SwitchToTab assigns s_currentTab itself; no separate assignment needed. */
            SwitchToTab(SETTINGS_TAB_GENERAL);
            UpdateReplayRAMEstimate(hwnd);
            
            return 0;
        }
        
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, s_settingsBgBrush);
            EndPaint(hwnd, &ps);
            return 0;
        }
        
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = (HDC)wParam;
            SetTextColor(hdc, RGB(220, 220, 220));
            SetBkMode(hdc, TRANSPARENT);
            return (LRESULT)s_settingsBgBrush;
        }
        
        case WM_CTLCOLOREDIT: {
            HDC hdc = (HDC)wParam;
            SetTextColor(hdc, RGB(220, 220, 220));
            SetBkColor(hdc, RGB(45, 45, 45));
            return (LRESULT)s_editBrush;
        }
        
        case WM_COMMAND: {
            switch (LOWORD(wParam)) {
                case ID_CMB_QUALITY:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int newQuality = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_QUALITY), CB_GETCURSEL, 0, 0);
                        if (newQuality != g_config.quality) {
                            int oldQuality = g_config.quality;
                            g_config.quality = newQuality;
                            Logger_Log("Quality changed: %d -> %d\n", oldQuality, newQuality);
                            ScheduleReplayPipelineReload(REPLAY_RELOAD_QUALITY);
                            UpdateReplayRAMEstimate(hwnd);
                        }
                    }
                    break;
                    
                case ID_CHK_MOUSE:
                    g_config.captureMouse = (IsDlgButtonChecked(hwnd, ID_CHK_MOUSE) == BST_CHECKED);
                    break;
                    
                case ID_CHK_BORDER:
                    g_config.showRecordingBorder = (IsDlgButtonChecked(hwnd, ID_CHK_BORDER) == BST_CHECKED);
                    break;
                    
                case ID_CMB_HOURS:
                case ID_CMB_MINUTES:
                case ID_CMB_SECONDS:
                    /* Time limit dropdowns - just save on close */
                    break;
                    
                case ID_BTN_BROWSE: {
                    BROWSEINFOW bi = { 0 };
                    bi.hwndOwner = hwnd;
                    bi.lpszTitle = L"Select save location";
                    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                    
                    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
                    if (pidl) {
                        WCHAR path[MAX_PATH];
                        if (SHGetPathFromIDListW(pidl, path)) {
                            char pathA[MAX_PATH];
                            WideCharToMultiByte(CP_ACP, 0, path, -1, pathA, MAX_PATH, NULL, NULL);
                            pathA[MAX_PATH - 1] = '\0';
                            SetWindowTextA(GetDlgItem(hwnd, ID_EDT_PATH), pathA);
                            strncpy(g_config.savePath, pathA, MAX_PATH - 1);
                            g_config.savePath[MAX_PATH - 1] = '\0';
                        }
                        SAFE_COTASKMEM_FREE(pidl);
                    }
                    break;
                }
                
                case ID_CHK_REPLAY_ENABLED: {
                    BOOL wasEnabled = g_config.replayEnabled;
                    g_config.replayEnabled = IsDlgButtonChecked(hwnd, ID_CHK_REPLAY_ENABLED) == BST_CHECKED;
                    Logger_Log("Replay enabled toggled: %d -> %d\n", wasEnabled, g_config.replayEnabled);
                    if (g_config.replayEnabled != wasEnabled) {
                        ScheduleReplayPipelineReload(REPLAY_RELOAD_ENABLED);
                    }
                    break;
                }
                    
                case ID_CMB_REPLAY_SOURCE:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int sel = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_SOURCE), CB_GETCURSEL, 0, 0);
                        int oldMonitor = g_config.replayMonitorIndex;
                        char oldMonitorId[sizeof(g_config.replayMonitorId)];
                        strcpy_s(oldMonitorId, sizeof(oldMonitorId), g_config.replayMonitorId);
                        
                        g_config.replayMonitorIndex = sel;
                        g_config.replayMonitorId[0] = '\0';
                        Capture_ResolveMonitor(g_config.replayMonitorId, sizeof(g_config.replayMonitorId), sel);
                        UpdateReplayPreview();
                        
                        if (g_config.replayMonitorIndex != oldMonitor ||
                            strcmp(g_config.replayMonitorId, oldMonitorId) != 0) {
                            ScheduleReplayPipelineReload(REPLAY_RELOAD_MONITOR);
                        }
                    }
                    break;
                    
                case ID_CMB_REPLAY_HOURS:
                case ID_CMB_REPLAY_MINS:
                case ID_CMB_REPLAY_SECS:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int h = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_HOURS), CB_GETCURSEL, 0, 0);
                        int m = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_MINS), CB_GETCURSEL, 0, 0);
                        int s = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_SECS), CB_GETCURSEL, 0, 0);
                        int total = h * 3600 + m * 60 + s;
                        if (total < 1) total = 1;
                        g_config.replayDuration = total;
                        UpdateReplayRAMEstimate(hwnd);
                        /* Applied on WM_CLOSE to avoid Stop/Start races. */
                    }
                    break;
                    
                case ID_CMB_REPLAY_ASPECT:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        HWND cmbAspect = GetDlgItem(hwnd, ID_CMB_REPLAY_ASPECT);
                        int sel = (int)SendMessage(cmbAspect, CB_GETCURSEL, 0, 0);
                        int oldAspect = g_config.replayAspectRatio;
                        g_config.replayAspectRatio = (int)SendMessage(cmbAspect, CB_GETITEMDATA, sel, 0);
                        
                        if (g_config.replayAspectRatio > 0) {
                            g_config.replayAreaRect.left = 0;
                            g_config.replayAreaRect.top = 0;
                            g_config.replayAreaRect.right = 0;
                            g_config.replayAreaRect.bottom = 0;
                        }
                        
                        UpdateReplayPreview();
                        UpdateReplayRAMEstimate(hwnd);
                        
                        if (g_config.replayAspectRatio != oldAspect) {
                            ScheduleReplayPipelineReload(REPLAY_RELOAD_ASPECT);
                        }
                    }
                    break;
                
                case ID_CMB_REPLAY_FPS:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int idx = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_FPS), CB_GETCURSEL, 0, 0);
                        int fpsValues[] = { 30, 60, 120, 240 };
                        int newFPS = (idx >= 0 && idx < 4) ? fpsValues[idx] : 60;
                        
                        if (newFPS != g_config.replayFPS) {
                            int oldFPS = g_config.replayFPS;
                            g_config.replayFPS = newFPS;
                            Logger_Log("Replay FPS changed: %d -> %d\n", oldFPS, newFPS);
                            ScheduleReplayPipelineReload(REPLAY_RELOAD_FPS);
                        }
                        
                        UpdateReplayRAMEstimate(hwnd);
                    }
                    break;
                    
                case ID_BTN_REPLAY_HOTKEY:
                case ID_BTN_SHORT_HOTKEY:
                case ID_BTN_MARKER_HOTKEY:
                    if (s_capturing) ShowHotkey(hwnd, s_capturing);
                    s_capturing = FindHotkeyBinding(LOWORD(wParam));
                    SetWindowTextA(GetDlgItem(hwnd, LOWORD(wParam)), "Press a key...");
                    SetFocus(hwnd);
                    break;
                
                case ID_BTN_RESET_BAR:
                    Overlay_ResetBarPosition();
                    break;

                    
                case ID_CHK_AUDIO_ENABLED:
                    if (IsDlgButtonChecked(hwnd, ID_CHK_AUDIO_ENABLED) == BST_CHECKED) {
                        if (!AACEncoder_IsAvailable()) {
                            MessageBoxA(hwnd,
                                "AAC audio encoder is not available on this system.\n\n"
                                "Audio recording requires the Microsoft AAC encoder which is\n"
                                "included with Windows Media Feature Pack.\n\n"
                                "On Windows N/KN editions, install the Media Feature Pack from:\n"
                                "Settings > Apps > Optional features > Add a feature",
                                "Audio Encoder Not Available",
                                MB_OK | MB_ICONWARNING);
                            SendMessage(GetDlgItem(hwnd, ID_CHK_AUDIO_ENABLED), BM_SETCHECK, BST_UNCHECKED, 0);
                            g_config.audioEnabled = FALSE;
                        } else {
                            g_config.audioEnabled = TRUE;
                        }
                    } else {
                        g_config.audioEnabled = FALSE;
                    }
                    break;
                
                case ID_CHK_DEBUG_LOGGING:
                    g_config.debugLogging = (IsDlgButtonChecked(hwnd, ID_CHK_DEBUG_LOGGING) == BST_CHECKED);
                    if (g_config.debugLogging && !Logger_IsInitialized()) {
                        char exePath[MAX_PATH];
                        char debugFolder[MAX_PATH];
                        char logFilename[MAX_PATH];
                        GetModuleFileNameA(NULL, exePath, MAX_PATH);
                        char* lastSlash = strrchr(exePath, '\\');
                        if (lastSlash) {
                            *lastSlash = '\0';
                            snprintf(debugFolder, sizeof(debugFolder), "%s\\Debug", exePath);
                            CreateDirectoryA(debugFolder, NULL);
                            SYSTEMTIME st;
                            GetLocalTime(&st);
                            snprintf(logFilename, sizeof(logFilename), "%s\\lwsr_log_%04d%02d%02d_%02d%02d%02d.txt",
                                    debugFolder, (int)st.wYear, (int)st.wMonth, (int)st.wDay, (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
                            if (!Logger_Init(logFilename, "w")) {
                                MessageBoxA(hwnd,
                                    "Failed to create debug log file. Check write permissions for the Debug folder.",
                                    "Debug Logging", MB_OK | MB_ICONWARNING);
                                g_config.debugLogging = FALSE;
                                CheckDlgButton(hwnd, ID_CHK_DEBUG_LOGGING, BST_UNCHECKED);
                            } else {
                                Logger_Log("Debug logging enabled (live toggle)\n");
                            }
                        }
                    } else if (!g_config.debugLogging && Logger_IsInitialized()) {
                        Logger_Log("Debug logging disabled (live toggle)\n");
                        Logger_Shutdown();
                    }
                    break;
                    
                case ID_CHK_AUTOCLIP_ENABLED:
                    g_config.autoClipEnabled = (IsDlgButtonChecked(hwnd, ID_CHK_AUTOCLIP_ENABLED) == BST_CHECKED);
                    break;
                
                case ID_CHK_AUTOCLIP_SHOW_REGIONS:
                    g_config.autoClipShowRegions = (IsDlgButtonChecked(hwnd, ID_CHK_AUTOCLIP_SHOW_REGIONS) == BST_CHECKED);
                    /* Toggle calibration region overlay */
                    if (g_config.autoClipShowRegions)
                        AutoClipRegionOverlay_Show();
                    else
                        AutoClipRegionOverlay_Hide();
                    break;
                
                case ID_CHK_AUTOCLIP_DEBUG_CONSOLE:
                    if (IsDlgButtonChecked(hwnd, ID_CHK_AUTOCLIP_DEBUG_CONSOLE) == BST_CHECKED)
                        DebugConsole_Open();
                    else
                        DebugConsole_Close();
                    break;

                case ID_CMB_AUTOCLIP_GAME:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int idx = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_AUTOCLIP_GAME), CB_GETCURSEL, 0, 0);
                        GameProfile* p = GameProfile_GetByIndex(idx);
                        if (p) {
                            s_selectedProfile = p;
                            CheckDlgButton(hwnd, ID_CHK_AUTOCLIP_GAME_ENABLED,
                                p->userEnabled ? BST_CHECKED : BST_UNCHECKED);
                            EnableWindow(GetDlgItem(hwnd, ID_CHK_AUTOCLIP_GAME_ENABLED), TRUE);
                            ShowSelectedCooldown(hwnd, GameProfile_GetActiveCooldownSec(p));
                            if (s_regionOverlayWnd) UpdateRegionOverlayBitmap();
                        }
                    }
                    break;

                case ID_CHK_AUTOCLIP_GAME_ENABLED:
                    if (s_selectedProfile) {
                        BOOL on = IsDlgButtonChecked(hwnd, ID_CHK_AUTOCLIP_GAME_ENABLED) == BST_CHECKED;
                        s_selectedProfile->userEnabled = on;
                        GameProfile_SaveUserOverrides(s_selectedProfile);
                        ScheduleReplayPipelineReload(REPLAY_RELOAD_AUTOCLIP_PROFILE);
                    }
                    break;
                
                case ID_CMB_AUDIO_SOURCE1:
                case ID_CMB_AUDIO_SOURCE2:
                case ID_CMB_AUDIO_SOURCE3:
                    if (HIWORD(wParam) == CBN_SELCHANGE) {
                        int src = LOWORD(wParam) - ID_CMB_AUDIO_SOURCE1;
                        char* const cfgIds[] = { g_config.audioSource1, g_config.audioSource2, g_config.audioSource3 };
                        char* cfgId = cfgIds[src];
                        HWND combo = (HWND)lParam;
                        int idx = (int)SendMessage(combo, CB_GETCURSEL, 0, 0);
                        char* deviceId = (char*)SendMessage(combo, CB_GETITEMDATA, idx, 0);
                        if (deviceId == (char*)CB_ERR) deviceId = NULL;
                        if (!deviceId && idx != 0) {
                            /* Separator row: put back the row matching the current source. */
                            int count = (int)SendMessage(combo, CB_GETCOUNT, 0, 0);
                            int prev = 0;
                            for (int i = 1; i < count; i++) {
                                char* id = (char*)SendMessage(combo, CB_GETITEMDATA, i, 0);
                                if (id && id != (char*)CB_ERR && strcmp(id, cfgId) == 0) { prev = i; break; }
                            }
                            SendMessage(combo, CB_SETCURSEL, prev, 0);
                            break;
                        }
                        strncpy(cfgId, deviceId ? deviceId : "", sizeof(g_config.audioSource1) - 1);
                        cfgId[sizeof(g_config.audioSource1) - 1] = '\0';
                        ScheduleReplayPipelineReload((ReplayReloadReason)(REPLAY_RELOAD_AUDIO_SOURCE1 + src));
                    }
                    break;
                
                /* Value edit boxes - sync to slider on focus loss */
                case ID_EDT_SHORT_CLIP_SECS:
                    if (HIWORD(wParam) == EN_KILLFOCUS) {
                        char buf[16];
                        GetWindowTextA(GetDlgItem(hwnd, ID_EDT_SHORT_CLIP_SECS), buf, sizeof(buf));
                        int secs = atoi(buf);
                        if (secs < SHORT_CLIP_MIN_SECS) secs = SHORT_CLIP_MIN_SECS;
                        if (secs > SHORT_CLIP_MAX_SECS) secs = SHORT_CLIP_MAX_SECS;
                        g_config.replayShortClipSeconds = secs;
                        snprintf(buf, sizeof(buf), "%d", secs);
                        SetWindowTextA(GetDlgItem(hwnd, ID_EDT_SHORT_CLIP_SECS), buf);
                    }
                    break;

                case ID_LBL_AUTOCLIP_COOLDOWN:
                    if (HIWORD(wParam) == EN_KILLFOCUS) {
                        char buf[16];
                        GetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUTOCLIP_COOLDOWN), buf, sizeof(buf));
                        CommitSelectedCooldown(hwnd, atoi(buf));
                    }
                    break;

                case ID_LBL_AUDIO_VOL1:
                case ID_LBL_AUDIO_VOL2:
                case ID_LBL_AUDIO_VOL3:
                case ID_LBL_AUTOCLIP_DELAY:
                case ID_LBL_AUTOCLIP_BEFORE:
                    if (HIWORD(wParam) == EN_KILLFOCUS) {
                        int ctrlId = LOWORD(wParam);
                        char buf[16];
                        GetWindowTextA(GetDlgItem(hwnd, ctrlId), buf, sizeof(buf));
                        int val = atoi(buf);
                        
                        int sliderId;
                        int* target;
                        switch (ctrlId) {
                            case ID_LBL_AUDIO_VOL1:        sliderId = ID_SLD_AUDIO_VOLUME1;     target = &g_config.audioVolume1; break;
                            case ID_LBL_AUDIO_VOL2:        sliderId = ID_SLD_AUDIO_VOLUME2;     target = &g_config.audioVolume2; break;
                            case ID_LBL_AUDIO_VOL3:        sliderId = ID_SLD_AUDIO_VOLUME3;     target = &g_config.audioVolume3; break;
                            case ID_LBL_AUTOCLIP_BEFORE:   sliderId = ID_SLD_AUTOCLIP_BEFORE;   target = &g_config.autoClipBeforeSec; break;
                            default:                       sliderId = ID_SLD_AUTOCLIP_DELAY;    target = &g_config.autoClipDelaySec; break;
                        }
                        HWND slider = GetDlgItem(hwnd, sliderId);
                        int lo = (int)SendMessage(slider, TBM_GETRANGEMIN, 0, 0);
                        int hi = (int)SendMessage(slider, TBM_GETRANGEMAX, 0, 0);
                        if (val < lo) val = lo;
                        if (val > hi) val = hi;
                        
                        *target = val;
                        SendMessage(slider, TBM_SETPOS, TRUE, val);
                        
                        snprintf(buf, sizeof(buf), "%d", val);
                        SetWindowTextA(GetDlgItem(hwnd, ctrlId), buf);
                    }
                    break;
            }
            return 0;
        }
        
        case WM_HSCROLL: {
            HWND hSlider = (HWND)lParam;
            int ctrlId = GetDlgCtrlID(hSlider);
            int pos = (int)SendMessage(hSlider, TBM_GETPOS, 0, 0);
            char buf[16];
            
            if (ctrlId == ID_SLD_AUDIO_VOLUME1) {
                g_config.audioVolume1 = pos;
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUDIO_VOL1), buf);
            } else if (ctrlId == ID_SLD_AUDIO_VOLUME2) {
                g_config.audioVolume2 = pos;
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUDIO_VOL2), buf);
            } else if (ctrlId == ID_SLD_AUDIO_VOLUME3) {
                g_config.audioVolume3 = pos;
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUDIO_VOL3), buf);
            } else if (ctrlId == ID_SLD_AUTOCLIP_COOLDOWN) {
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUTOCLIP_COOLDOWN), buf);
                if (LOWORD(wParam) != TB_THUMBTRACK) {
                    CommitSelectedCooldown(hwnd, pos);
                }
            } else if (ctrlId == ID_SLD_AUTOCLIP_DELAY) {
                g_config.autoClipDelaySec = pos;
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUTOCLIP_DELAY), buf);
            } else if (ctrlId == ID_SLD_AUTOCLIP_BEFORE) {
                g_config.autoClipBeforeSec = pos;
                snprintf(buf, sizeof(buf), "%d", pos);
                SetWindowTextA(GetDlgItem(hwnd, ID_LBL_AUTOCLIP_BEFORE), buf);
            }
            return 0;
        }
        
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (s_capturing) {
                const HotkeyBinding* binding = s_capturing;
                int vk = (int)wParam;
                
                /* Ignore modifier keys alone */
                if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || 
                    vk == VK_LSHIFT || vk == VK_RSHIFT || 
                    vk == VK_LCONTROL || vk == VK_RCONTROL ||
                    vk == VK_LMENU || vk == VK_RMENU) {
                    return 0;
                }
                if (binding->clearable && (vk == VK_DELETE || vk == VK_BACK)) vk = 0;
                
                s_capturing = NULL;
                if (!ApplyHotkey(binding, vk)) MessageBeep(MB_ICONWARNING);
                ShowHotkey(hwnd, binding);
                return 0;
            }
            break;
            
        case WM_TIMER:
            break;

        case WM_CLOSE: {
            /* Apply replay duration change once, on close, to avoid the race
             * where rapid in-place Stop/Start hangs and leaks the encoder.
             * Runs on a worker thread so the UI close stays responsive. */
            if (s_replayDurationAtOpen >= 0 &&
                g_config.replayDuration != s_replayDurationAtOpen) {
                Logger_Log("Scheduling replay duration change on close: %ds -> %ds (async)\n",
                           s_replayDurationAtOpen, g_config.replayDuration);
                ScheduleReplayPipelineReload(REPLAY_RELOAD_DURATION);
            }
            s_replayDurationAtOpen = -1;
            SaveAreaSelectorPosition();
            AreaSelector_Hide();
            AutoClipRegionOverlay_Hide();
            
            /* Save time limit */
            int hours = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_HOURS), CB_GETCURSEL, 0, 0);
            int mins = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_MINUTES), CB_GETCURSEL, 0, 0);
            int secs = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_SECONDS), CB_GETCURSEL, 0, 0);
            if (hours < 0) hours = 0;
            if (mins < 0) mins = 0;
            if (secs < 0) secs = 0;
            g_config.maxRecordingSeconds = hours * 3600 + mins * 60 + secs;
            
            /* Save replay duration */
            int rh = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_HOURS), CB_GETCURSEL, 0, 0);
            int rm = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_MINS), CB_GETCURSEL, 0, 0);
            int rs = (int)SendMessage(GetDlgItem(hwnd, ID_CMB_REPLAY_SECS), CB_GETCURSEL, 0, 0);
            int replayTotal = rh * 3600 + rm * 60 + rs;
            if (replayTotal < 1) replayTotal = 1;
            g_config.replayDuration = replayTotal;
            
            /* Save path */
            GetWindowTextA(GetDlgItem(hwnd, ID_EDT_PATH), g_config.savePath, MAX_PATH);
            Config_Save(&g_config);
            
            AreaSelector_Shutdown();
            
            /* GDI cleanup happens in WM_DESTROY (single source of truth). */
            DestroyWindow(hwnd);
            s_settingsWnd = NULL;
            if (s_externalHandleRef) *s_externalHandleRef = NULL;
            
            /* Refresh mode buttons and settings button in control panel.
             * IDs imported from overlay.h. */
            if (g_controlWnd) {
                InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_AREA), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_WINDOW), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_controlWnd, ID_MODE_MONITOR), NULL, TRUE);
                InvalidateRect(GetDlgItem(g_controlWnd, ID_BTN_SETTINGS), NULL, TRUE);
            }
            return 0;
        }
        
        case WM_DESTROY:
            if (s_settingsFont) { DeleteObject(s_settingsFont); s_settingsFont = NULL; }
            if (s_settingsSmallFont) { DeleteObject(s_settingsSmallFont); s_settingsSmallFont = NULL; }
            if (s_settingsBgBrush) { DeleteObject(s_settingsBgBrush); s_settingsBgBrush = NULL; }
            if (s_editBrush) { DeleteObject(s_editBrush); s_editBrush = NULL; }
            return 0;
    }
    
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

/* ============================================================================
 * PUBLIC API
 * ============================================================================ */

BOOL SettingsDialog_Register(HINSTANCE hInstance) {
    s_hInstance = hInstance;
    
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_3DFACE + 1);
    wc.lpszClassName = "LWSRSettings";
    /* Load icons from EXE resource for taskbar (NULL falls back to default icon) */
    wc.hIcon = (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                  GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    if (!wc.hIcon) Logger_Log("settings_dialog: LoadImageA(hIcon) failed err=%lu\n",
                              (unsigned long)GetLastError());
    wc.hIconSm = (HICON)LoadImageA(hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON,
                                    GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!wc.hIconSm) Logger_Log("settings_dialog: LoadImageA(hIconSm) failed err=%lu\n",
                                (unsigned long)GetLastError());
    
    return RegisterClassExA(&wc) != 0;
}

HWND SettingsDialog_ShowAt(HINSTANCE hInstance, int x, int y) {
    if (s_settingsWnd) {
        /* Already open - bring to front */
        SetForegroundWindow(s_settingsWnd);
        return s_settingsWnd;
    }
    
    s_hInstance = hInstance;
    
    s_settingsWnd = CreateWindowExA(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_COMPOSITED,
        "LWSRSettings",
        NULL,
        WS_POPUP | WS_VISIBLE | WS_BORDER | WS_CLIPCHILDREN,
        x, y, SETTINGS_WIDTH, SETTINGS_HEIGHT,
        NULL, NULL, hInstance, NULL);
    
    if (s_settingsWnd) {
        if (s_externalHandleRef) *s_externalHandleRef = s_settingsWnd;
        ShowWindow(s_settingsWnd, SW_SHOW);
        UpdateWindow(s_settingsWnd);
    } else {
        Logger_Log("settings_dialog: CreateWindowExA(LWSRSettings) failed err=%lu\n",
                   (unsigned long)GetLastError());
    }
    
    return s_settingsWnd;
}

void SettingsDialog_Close(void) {
    if (s_settingsWnd) {
        SendMessage(s_settingsWnd, WM_CLOSE, 0, 0);
    }
}

HWND SettingsDialog_GetHandle(void) {
    return s_settingsWnd;
}

BOOL SettingsDialog_IsVisible(void) {
    return s_settingsWnd != NULL && IsWindowVisible(s_settingsWnd);
}

void SettingsDialog_SetExternalHandle(HWND* externalRef) {
    s_externalHandleRef = externalRef;
}

SettingsTab SettingsDialog_GetCurrentTab(void) {
    return s_currentTab;
}

void SettingsDialog_SwitchTab(SettingsTab tab) {
    if (s_settingsWnd && tab >= SETTINGS_TAB_GENERAL && tab <= SETTINGS_TAB_AUTOCLIP) {
        SwitchToTab(tab);
        
        /* Update RAM estimate when switching to Video tab (which contains Replay settings) */
        if (tab == SETTINGS_TAB_VIDEO) {
            UpdateReplayRAMEstimate(s_settingsWnd);
        }
    }
}

/* ============================================================================
 * AUTO-CLIP REGION DEBUG OVERLAY
 * ============================================================================
 * Draws outline rectangles over the kill feed and badge regions using
 * per-pixel alpha (UpdateLayeredWindow), same as border.c.
 * Click-through, no collision, just visual debug.
 * ============================================================================ */

#include "layered_window.h"
#include "kill_feed_sampler.h"

/* s_regionOverlayWnd and s_selectedProfile are defined at top of file so the
 * per-game UI in CreateGeneralSection can reference them. */
static const char* REGION_OVERLAY_CLASS = "LWSRRegionOverlay";
/* Repaint the region overlay 5x/sec so the dynamic match rect tracks the
 * sampler (which scans every SCAN_INTERVAL_MS ≈ 2s). Cheap — just redraws a
 * full-screen layered bitmap with two rects + a label. */
#define REGION_OVERLAY_TIMER_ID  1
#define REGION_OVERLAY_TIMER_MS  200

/* Draw a 2px outline rectangle into a LayeredBitmap at the given coords */
static void DrawOutlineRect(LayeredBitmap* lb, int rx, int ry, int rw, int rh,
                            BYTE r, BYTE g, BYTE b, BYTE a)
{
    int bw = lb->width;
    int bh = lb->height;
    int thick = 2;
    
    /* Pre-multiplied alpha */
    BYTE pb = (BYTE)(b * a / 255);
    BYTE pg = (BYTE)(g * a / 255);
    BYTE pr = (BYTE)(r * a / 255);
    
    for (int y = ry; y < ry + rh && y < bh; y++) {
        if (y < 0) continue;
        for (int x = rx; x < rx + rw && x < bw; x++) {
            if (x < 0) continue;
            BOOL isBorder = (x < rx + thick || x >= rx + rw - thick ||
                             y < ry + thick || y >= ry + rh - thick);
            if (isBorder) {
                int idx = (y * bw + x) * 4;
                lb->pixels[idx + 0] = pb;
                lb->pixels[idx + 1] = pg;
                lb->pixels[idx + 2] = pr;
                lb->pixels[idx + 3] = a;
            }
        }
    }
}

/* Draw centered text label into a LayeredBitmap rect */
static void DrawLabelOnBitmap(LayeredBitmap* lb, int rx, int ry, int rw, int rh,
                              const char* text, BYTE r, BYTE g, BYTE b)
{
    HFONT font = CreateFontA(14, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
    HFONT oldFont = SelectObject(lb->memDC, font);
    
    SetBkMode(lb->memDC, TRANSPARENT);
    SetTextColor(lb->memDC, RGB(r, g, b));
    
    RECT textRect = { rx + 4, ry + 4, rx + rw - 4, ry + rh - 4 };
    DrawTextA(lb->memDC, text, -1, &textRect, DT_LEFT | DT_TOP | DT_SINGLELINE);
    
    /* Fix pre-multiplied alpha for text pixels — any pixel with color but 0 alpha
       was drawn by GDI which doesn't set alpha. Force alpha to 255. */
    for (int y = ry; y < ry + rh && y < lb->height; y++) {
        if (y < 0) continue;
        for (int x = rx; x < rx + rw && x < lb->width; x++) {
            if (x < 0) continue;
            int idx = (y * lb->width + x) * 4;
            if (lb->pixels[idx + 3] == 0 &&
                (lb->pixels[idx + 0] || lb->pixels[idx + 1] || lb->pixels[idx + 2])) {
                lb->pixels[idx + 3] = 255;
            }
        }
    }
    
    SelectObject(lb->memDC, oldFont);
    DeleteObject(font);
}

static void UpdateRegionOverlayBitmap(void)
{
    if (!s_regionOverlayWnd) return;
    
    RECT mon;
    if (!Capture_GetMonitorBoundsByIndex(g_config.replayMonitorIndex, &mon)) {
        SetRect(&mon, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    }
    int monW = mon.right - mon.left;
    int monH = mon.bottom - mon.top;
    
    LayeredBitmap lb = {0};
    if (!LayeredBitmap_Create(&lb, monW, monH)) return;
    
    /* Kill feed region - green outline (selected profile's active region) */
    float rx, ry, rw, rh;
    if (s_selectedProfile && GameProfile_GetActiveRegion(s_selectedProfile, &rx, &ry, &rw, &rh)) {
        int kx = (int)(rx * monW);
        int ky = (int)(ry * monH);
        int kw = (int)(rw * monW);
        int kh = (int)(rh * monH);
        DrawOutlineRect(&lb, kx, ky, kw, kh, 0, 255, 0, 200);
        char regionLabel[96];
        snprintf(regionLabel, sizeof(regionLabel), "%s region",
                 s_selectedProfile->displayName);
        DrawLabelOnBitmap(&lb, kx, ky, kw, kh, regionLabel, 0, 255, 0);
    }

    /* Dynamic best-match rect from the live scanner:
     *   score >= 0.80  -> red   (would fire save)
     *   0.50 <= s <0.80 -> orange (near miss, useful for debugging missed kills)
     *   < 0.50          -> not published, nothing drawn
     * Score is rendered as text just below the rect. */
    int mx, my, mw, mh;
    float mscore;
    if (KillFeedSampler_GetLastMatch(&mx, &my, &mw, &mh, &mscore)) {
        BYTE r, g, b;
        if (mscore >= 0.80f) { r = 255; g = 0;   b = 0;   }  /* red  */
        else                 { r = 255; g = 140; b = 0;   }  /* orange */
        DrawOutlineRect(&lb, mx, my, mw, mh, r, g, b, 230);

        char label[32];
        snprintf(label, sizeof(label), "%.2f", mscore);
        /* Label box below the rect; clamp inside screen. */
        int lx = mx;
        int ly = my + mh + 2;
        int lw = 60, lh = 18;
        if (ly + lh > monH) ly = my - lh - 2;
        DrawLabelOnBitmap(&lb, lx, ly, lw, lh, label, r, g, b);
    }

    LayeredBitmap_Apply(&lb, s_regionOverlayWnd, mon.left, mon.top);
    LayeredBitmap_Destroy(&lb);
}

static LRESULT CALLBACK RegionOverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_TIMER:
            if (wParam == REGION_OVERLAY_TIMER_ID) {
                UpdateRegionOverlayBitmap();
                return 0;
            }
            break;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

static void AutoClipRegionOverlay_Show(void)
{
    if (s_regionOverlayWnd) {
        UpdateRegionOverlayBitmap();
        ShowWindow(s_regionOverlayWnd, SW_SHOWNA);
        return;
    }
    
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = RegionOverlayWndProc;
    wc.hInstance = s_hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = REGION_OVERLAY_CLASS;
    RegisterClassExA(&wc);
    
    RECT mon;
    if (!Capture_GetMonitorBoundsByIndex(g_config.replayMonitorIndex, &mon)) {
        SetRect(&mon, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    }
    
    s_regionOverlayWnd = CreateWindowExA(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        REGION_OVERLAY_CLASS, NULL,
        WS_POPUP,
        mon.left, mon.top, mon.right - mon.left, mon.bottom - mon.top,
        NULL, NULL, s_hInstance, NULL);
    
    if (!s_regionOverlayWnd) {
        Logger_Log("settings_dialog: CreateWindowExA(%s) failed err=%lu\n",
                   REGION_OVERLAY_CLASS, (unsigned long)GetLastError());
        return;
    }
    
    UpdateRegionOverlayBitmap();
    SetTimer(s_regionOverlayWnd, REGION_OVERLAY_TIMER_ID, REGION_OVERLAY_TIMER_MS, NULL);
    ShowWindow(s_regionOverlayWnd, SW_SHOWNA);
}

static void AutoClipRegionOverlay_Hide(void)
{
    if (s_regionOverlayWnd) {
        KillTimer(s_regionOverlayWnd, REGION_OVERLAY_TIMER_ID);
        DestroyWindow(s_regionOverlayWnd);
        s_regionOverlayWnd = NULL;
    }
}
