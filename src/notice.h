/*
 * notice.h - One small notice for save, refusal, auto-clip, and marker
 *
 * One entry point, Notice_Show. Callers pass a kind and a short line.
 * The lines live here so a refusal does not grow a second copy of the wording.
 */

#ifndef NOTICE_H
#define NOTICE_H

#include <windows.h>

#define NOTICE_WINDOW_CLASS "LWSRNotice"

typedef enum {
    NOTICE_SUCCESS = 0,
    NOTICE_FAILURE = 1
} NoticeKind;

#define NOTICE_TEXT_BUFFER_OFF       "Replay is off"
#define NOTICE_TEXT_NOT_READY        "Replay is not ready yet"
#define NOTICE_TEXT_SAVE_IN_PROGRESS "A save is already in progress"
#define NOTICE_TEXT_STALE            "Capture is stale. Switch the game to borderless"
#define NOTICE_TEXT_FOLDER           "Save folder is missing or not writable"
#define NOTICE_TEXT_SAVE_REFUSED     "Save refused"
#define NOTICE_TEXT_SAVE_FAILED      "Save failed"
#define NOTICE_TEXT_SAVING           "Saving"
#define NOTICE_TEXT_AUTOCLIP_SAVING  "Saving auto-clip"
#define NOTICE_TEXT_AUTOCLIP_FAILED  "Auto-clip save failed"
#define NOTICE_TEXT_AUTOCLIP_DROPPED "Auto-clip dropped."
#define NOTICE_TEXT_MARKER           "Marker added"
#define NOTICE_SAVED_FMT             "Saved %s (%d s)"
#define NOTICE_AUTOCLIP_SAVED_FMT    "Auto-clip saved %s (%d s)"

/* UI thread only. A new call replaces the current notice. */
void Notice_Show(NoticeKind kind, const char* text);
void Notice_Shutdown(void);

#endif /* NOTICE_H */
