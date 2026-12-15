/*
 * main.c - Entry point, instance mutex, window creation, message loop
 *
 * WinMain initializes all subsystems in order, runs the message loop,
 * and cleans up in reverse order. Uses goto-cleanup pattern for error paths.
 *
 * ============================================================================
 * PROJECT-WIDE ERROR HANDLING STANDARDS
 * ============================================================================
 *
 * This codebase follows these consistent error handling patterns:
 *
 * 1. HRESULT CHECKING:
 *    - ALWAYS use FAILED(hr) or SUCCEEDED(hr) macros
 *    - NEVER compare directly: hr != S_OK, hr == E_FAIL, etc.
 *    - Log the HRESULT value in hex: Logger_Log("...failed: 0x%08X\n", hr);
 *
 * 2. ERROR LOGGING:
 *    - All errors MUST be logged with descriptive context
 *    - Include function name and parameter values when helpful
 *    - Use rate limiting for high-frequency error paths
 *
 * 3. PATTERN SELECTION:
 *    - Goto-cleanup: Functions allocating multiple COM/heap resources
 *    - Early return: Simple validation at function start
 *    - Continue-on-error: Loops processing multiple items (best effort)
 *
 * 4. ERROR PROPAGATION:
 *    - Functions return BOOL (success/fail) or NULL (pointer-returning)
 *    - Callers MUST check return values
 *    - Fatal errors may return special codes (e.g., -1 for device loss)
 *
 * 5. THREAD SAFETY:
 *    - Use InterlockedExchange/InterlockedCompareExchange for flags
 *    - Use CRITICAL_SECTION for shared data structures
 *    - Document thread-safety expectations in comments
 *
 * Each source file documents its specific pattern in the file header comment.
 * See mem_utils.h for SAFE_FREE/SAFE_RELEASE macros and goto-cleanup examples.
 */

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <initguid.h>
#include <windows.h>
#include <mfapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

// Forward declarations
#include "config.h"
#include "capture.h"
#include "overlay.h"
#include "border.h"
#include "replay_buffer.h"
#include "logger.h"
#include "crash_handler.h"
#include "leak_tracker.h"
#include "gdiplus_api.h"
#include "audio_device.h"
#include "audio_capture.h"
#include "aac_encoder.h"
#include "mem_utils.h"
#include "debug_console.h"
#include "game_profile.h"
#include "tray_icon.h"

#include "constants.h"

/* ============================================================================
 * GLOBAL STATE
 * ============================================================================
 * Thread access patterns documented for each variable.
 * Extern declarations in main.h allow other modules to access these.
 */

/*
 * Application configuration loaded from INI file.
 * Thread Access: [Main writes during init/settings, Any thread reads]
 * Lifetime: Program duration
 */
AppConfig g_config;

/*
 * DXGI desktop duplication capture state.
 * Thread Access: [Main thread and Recording thread]
 * Lifetime: Program duration (init at start, shutdown at exit)
 */
CaptureState g_capture;

/*
 * Instant replay circular buffer state.
 * Thread Access: [Main thread for control, Buffer thread for capture]
 * Synchronization: events (hReadyEvent, hStopEvent) and clipLock for the clips
 * Lifetime: Program duration
 */
ReplayBufferState g_replayBuffer;

/*
 * Recording active flag.
 * Thread Access: [Any thread - atomic operations only]
 * Use InterlockedExchange/InterlockedCompareExchange to modify.
 */
volatile LONG g_isRecording = FALSE;

/*
 * Area selection mode flag.
 * Thread Access: [Any thread - atomic operations only]
 * Use InterlockedExchange/InterlockedCompareExchange to modify.
 */
volatile LONG g_isSelecting = FALSE;

/*
 * Main overlay window handle.
 * Thread Access: [Main thread only]
 * Lifetime: Created in Overlay_Create, destroyed at shutdown
 */
HWND g_overlayWnd = NULL;

/*
 * Control panel window handle.
 * Thread Access: [Main thread only]
 * Lifetime: Created in Overlay_Create, destroyed at shutdown
 */
HWND g_controlWnd = NULL;

/* Hotkey ID for replay save */
/* HOTKEY_REPLAY_SAVE, HOTKEY_MARKER defined in constants.h */
/* Hotkey ID for marker */


/*
 * Single instance mutex handle.
 * Thread Access: [Main thread only]
 * Lifetime: Created at startup, closed at shutdown
 */
static HANDLE g_mutex = NULL;

/*
 * String constants - read-only after compile time.
 */
static const char* const MUTEX_NAME = "LightweightScreenRecorderMutex";

static void ActivateExistingInstance(void) {
    for (int attempt = 0; attempt < 20; attempt++) {
        HWND existing = FindWindowA("LWSRControl", NULL);
        if (existing) {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            if (pid != 0) {
                AllowSetForegroundWindow(pid);
            }
            PostMessage(existing, WM_TRAYICON, 0, WM_LBUTTONUP);
            return;
        }
        Sleep(50);
    }
}

static void DeleteOldLogs(const char* debugFolder) {
    char pattern[MAX_PATH];
    char path[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\lwsr_log_*.txt", debugFolder);

    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER cutoff;
    cutoff.LowPart = nowFt.dwLowDateTime;
    cutoff.HighPart = nowFt.dwHighDateTime;
    cutoff.QuadPart -= (ULONGLONG)LOG_RETENTION_DAYS * 24 * 60 * 60 * 10000000ULL;
    FILETIME cutoffFt = { cutoff.LowPart, cutoff.HighPart };

    WIN32_FIND_DATAA fd;
    HANDLE find = FindFirstFileA(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (CompareFileTime(&fd.ftLastWriteTime, &cutoffFt) < 0) {
            snprintf(path, sizeof(path), "%s\\%s", debugFolder, fd.cFileName);
            DeleteFileA(path);
        }
    } while (FindNextFileA(find, &fd));
    FindClose(find);
}

int WINAPI WinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
                   _In_ LPSTR lpCmdLine, _In_ int nCmdShow) {
    (void)hPrevInstance;
    (void)nCmdShow;
    (void)lpCmdLine;

    BOOL crashHandlerInited = FALSE;
    BOOL comInited = FALSE;
    BOOL mfInited = FALSE;
    BOOL gdiInited = FALSE;
    BOOL captureInited = FALSE;
    BOOL overlayCreated = FALSE;
    BOOL replayInited = FALSE;
    BOOL loggerInited = FALSE;
    BOOL configLoaded = FALSE;
    BOOL mutexOwned = FALSE;
    BOOL hotkeyMarkerRegistered = FALSE;
    BOOL watchdogStarted = FALSE;
    int exitCode = 0;
    MSG msg = {0};
    DWORD msgCount = 0;
    DWORD hotkeyCount = 0;
    HRESULT hr;

    // Initialize crash handler first
    CrashHandler_Init();
    crashHandlerInited = TRUE;

    // Check for existing instance - enforce single-instance and exit if running
    g_mutex = OpenMutexA(MUTEX_ALL_ACCESS, FALSE, MUTEX_NAME);
    if (g_mutex) {
        SAFE_CLOSE_HANDLE(g_mutex);
        ActivateExistingInstance();
        exitCode = 0;
        goto cleanup;
    }

    // Create mutex for this instance
    g_mutex = CreateMutexA(NULL, TRUE, MUTEX_NAME);
    if (!g_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        // Another instance won the race between OpenMutex and CreateMutex
        SAFE_CLOSE_HANDLE(g_mutex);
        ActivateExistingInstance();
        exitCode = 0;
        goto cleanup;
    }
    mutexOwned = TRUE;

    // Initialize COM - STA for main thread (UI message pump).
    // Buffer thread uses MTA (COINIT_MULTITHREADED) separately.
    // COM objects must not be passed between threads without marshaling.
    hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        MessageBoxA(NULL, "Failed to initialize COM", "Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
        goto cleanup;
    }
    comInited = TRUE;

    // Set AppUserModelID for taskbar pinning
    SetCurrentProcessExplicitAppUserModelID(L"CarnmorCyber.LightWeightScreenRecorder");

    // Initialize Media Foundation
    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        MessageBoxA(NULL, "Failed to initialize Media Foundation", "Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
        goto cleanup;
    }
    mfInited = TRUE;

    // Load configuration
    Config_Load(&g_config);
    configLoaded = TRUE;

    // Game profiles: clip lengths and auto-clip detection. The replay buffer
    // is sized to the longest clip any profile asks for.
    GameProfile_LoadCatalog();
    g_config.replayDuration = GameProfile_BufferSeconds(g_config.replayShortClipSeconds, NULL);

    // Initialize leak tracker (runtime-controlled via config)
    LeakTracker_Init();

    // Initialize shared GDI+ (used by overlay and action_toolbar)
    if (!GdiplusAPI_Init()) {
        MessageBoxA(NULL, "Failed to initialize GDI+", "Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
        goto cleanup;
    }
    gdiInited = TRUE;

    // Initialize capture system
    if (!Capture_Init(&g_capture)) {
        MessageBoxA(NULL, "Failed to initialize screen capture", "Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
        goto cleanup;
    }
    captureInited = TRUE;

    // Create and show overlay
    if (!Overlay_Create(hInstance)) {
        MessageBoxA(NULL, "Failed to create overlay", "Error", MB_OK | MB_ICONERROR);
        exitCode = 1;
        goto cleanup;
    }
    overlayCreated = TRUE;

    // Register the AreaSelector window class so UpdateReplayPreview() can
    // actually show the draggable region-preview overlay. Non-fatal if it fails;
    // the preview just won't appear.
    if (!AreaSelector_Init()) {
        Logger_Log("AreaSelector_Init failed (GetLastError=%lu); region preview disabled\n", GetLastError());
    }

    // Initialize replay buffer
    ReplayBuffer_Init(&g_replayBuffer);
    g_replayBuffer.uiNotifyWnd = g_controlWnd;
    g_replayBuffer.autoClipWnd = g_controlWnd;
    replayInited = TRUE;

    // Initialize logger only if debug logging is enabled in config
    if (g_config.debugLogging) {
        char exePath[MAX_PATH];
        char debugFolder[MAX_PATH];
        char logFilename[MAX_PATH];

        // Get exe directory and create Debug subfolder
        GetModuleFileNameA(NULL, exePath, MAX_PATH);
        char* lastSlash = strrchr(exePath, '\\');
        if (lastSlash) {
            *lastSlash = '\0';
            snprintf(debugFolder, sizeof(debugFolder), "%s\\Debug", exePath);
            CreateDirectoryA(debugFolder, NULL);  // Create Debug folder if it doesn't exist
            DeleteOldLogs(debugFolder);

            SYSTEMTIME st;
            GetLocalTime(&st);
            snprintf(logFilename, sizeof(logFilename), "%s\\lwsr_log_%04d%02d%02d_%02d%02d%02d.txt",
                    debugFolder, (int)st.wYear, (int)st.wMonth, (int)st.wDay, (int)st.wHour, (int)st.wMinute, (int)st.wSecond);
            Logger_Init(logFilename, "w");
        } else {
            // Fallback: use current directory
            Logger_Init("lwsr_log.txt", "w");
        }
        loggerInited = TRUE;
        Logger_Log("Debug logging enabled\n");
        TrayIcon_LogIconSource();
    }

    // Start replay buffer if enabled in config
    if (g_config.replayEnabled) {
        /* Deferred to WM_DEFERRED_INIT (posted below, handled in the control
         * window proc). NVENC + WASAPI warmup costs ~1-3s on cold boot and
         * blocks the main thread while the control panel is already visible,
         * which Windows DWM detects as "not responding" and starts ghosting.
         * Posting the work after the message loop is running keeps the UI
         * interactive from the moment it appears. */
        Logger_Log("Replay buffer enabled in config; deferring start to post-window-create\n");
    } else {
        Logger_Log("Replay buffer disabled in config\n");
    }

    // Register marker hotkey (always active, ignored if not recording/replaying)
    hotkeyMarkerRegistered = RegisterHotKey(g_controlWnd, HOTKEY_MARKER, 0, g_config.markerKey);
    Logger_Log("RegisterHotKey(HOTKEY_MARKER, key=0x%02X): %s\n",
               g_config.markerKey, hotkeyMarkerRegistered ? "SUCCESS" : "FAILED");
    if (!hotkeyMarkerRegistered) {
        Logger_Log("  GetLastError: %lu\n", GetLastError());
    }

    // Start watchdog for hang detection (optional - monitors for frozen app)
    CrashHandler_StartWatchdog();
    watchdogStarted = TRUE;

    // Kick off deferred startup BEFORE the message loop so the handler runs
    // as the first message we process. Until then, the control window pumps
    // mouse/paint/etc. normally — fully interactive while NVENC/WASAPI warm
    // up in the background.
    PostMessage(g_controlWnd, WM_DEFERRED_INIT, 0, 0);

    // Message loop with heartbeat tracking
    Logger_Log("Entering message loop\n");

    while (GetMessage(&msg, NULL, 0, 0)) {
        // Heartbeat to logger and crash handler
        Logger_Heartbeat(THREAD_MAIN);
        CrashHandler_Heartbeat();
        msgCount++;

        // Track WM_HOTKEY messages
        if (msg.message == WM_HOTKEY) {
            hotkeyCount++;
            Logger_Log("WM_HOTKEY received: wParam=%llu, hwnd=%p, total_hotkeys=%lu\n",
                       (unsigned long long)msg.wParam, (void*)msg.hwnd, hotkeyCount);
        }

        if (Overlay_BeginBarDrag(&msg)) continue;

        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    exitCode = (int)msg.wParam;

cleanup:
    // Stop watchdog before tearing subsystems down
    if (watchdogStarted) {
        CrashHandler_StopWatchdog();
    }

    if (loggerInited) {
        Logger_Log("Shutting down (msgs=%lu, hotkeys=%lu)\n", msgCount, hotkeyCount);
    }

    /* Unregister hotkeys unconditionally. The F5/replay hotkey is registered
     * by the WM_DEFERRED_INIT handler in overlay.c, not by WinMain, so we
     * can't gate the unregister on a local flag here. UnregisterHotKey is a
     * no-op on an unregistered ID. */
    if (g_controlWnd) {
        UnregisterHotKey(g_controlWnd, HOTKEY_REPLAY_SAVE);
        UnregisterHotKey(g_controlWnd, HOTKEY_REPLAY_SHORT_SAVE);
        if (hotkeyMarkerRegistered) {
            UnregisterHotKey(g_controlWnd, HOTKEY_MARKER);
        }
    }

    if (overlayCreated) {
        Overlay_Destroy();  // Must be before ReplayBuffer_Shutdown (stops recording first)
    }
    if (replayInited) {
        ReplayBuffer_Shutdown(&g_replayBuffer);
    }

    if (loggerInited) {
        Logger_Flush();
        Logger_Shutdown();
    }

    if (configLoaded) {
        Config_Save(&g_config);
    }

    GameProfile_Shutdown();

    if (gdiInited) {
        GdiplusAPI_Shutdown();
    }
    if (captureInited) {
        Capture_Shutdown(&g_capture);
    }

    // Audio subsystems are owned by the replay buffer lifecycle.
    if (replayInited) {
        AudioCapture_Shutdown();
        AudioDevice_Shutdown();
    }

    if (mfInited) {
        MFShutdown();
    }
    if (comInited) {
        CoUninitialize();
    }

    DebugConsole_Destroy();

    if (mutexOwned && g_mutex) {
        ReleaseMutex(g_mutex);
        SAFE_CLOSE_HANDLE(g_mutex);
    }

    if (crashHandlerInited) {
        CrashHandler_Shutdown();
    }

    return exitCode;
}