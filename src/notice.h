/*
 * notice.h - One small notice for save, refusal, auto-clip, and marker
 *
 * One entry point, Notice_Show. Callers pass a kind and a short line.
 * The lines live here so a refusal does not grow a second copy of the wording.
 */

#ifndef NOTICE_H
#define NOTICE_H

#include <windows.h>
#include "replay_buffer.h"

#define NOTICE_WINDOW_CLASS "LWSRNotice"

typedef enum {
    NOTICE_SUCCESS = 0,
    NOTICE_FAILURE = 1
} NoticeKind;

#define NOTICE_TEXT_FOLDER           "Save folder is missing"
#define NOTICE_TEXT_SAVE_FAILED      "Save failed"
#define NOTICE_TEXT_SAVING           "Saving"
#define NOTICE_TEXT_AUTOCLIP_SAVING  "Saving auto-clip"
#define NOTICE_TEXT_AUTOCLIP_FAILED  "Auto-clip save failed"
#define NOTICE_TEXT_AUTOCLIP_DROPPED "Auto-clip dropped."
#define NOTICE_TEXT_MARKER           "Marker added"
#define NOTICE_TEXT_MARKER_IDLE      "Nothing is recording or buffering"
#define NOTICE_SAVED_FMT             "Saved %d s  %s"
#define NOTICE_AUTOCLIP_SAVED_FMT    "Auto-clip saved %d s  %s"

/* UI thread only. A new call replaces the current notice. */
void Notice_Show(NoticeKind kind, const char* text);
void Notice_Shutdown(void);

/* NULL for REPLAY_SAVE_STARTED. One table in notice.c owns the wording. */
const char* Notice_SaveResultText(ReplaySaveResult result);

#endif /* NOTICE_H */
