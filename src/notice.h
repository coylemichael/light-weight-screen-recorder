/*
 * notice.h - One small notice for save, refusal, auto-clip, and marker
 *
 * Callers pass a kind and a short line. Notice_SaveResultText is the
 * wording for a save that did not start.
 */

#ifndef NOTICE_H
#define NOTICE_H

#include <windows.h>
#include "replay_buffer.h"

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
#define NOTICE_TEXT_MARKER_FAILED    "Marker not added. Replay has stopped. Open Settings."
#define NOTICE_TEXT_MARKER_IDLE      "Nothing is recording or buffering"
#define NOTICE_SAVED_FMT             "Saved %d s  %s"
#define NOTICE_TEXT_CLIP_STOPPED     "Clip not saved. Replay stopped before it was written."
#define NOTICE_TEXT_CLIP_TOO_LONG    "Clip not saved. Another save took too long."
/* A clip waiting for its after time: "<game>: <what> in N s", or "<What> in N s". */
#define NOTICE_WAIT_SAVING           "saving"
#define NOTICE_WAIT_EXTENDED         "extended, saving"
#define NOTICE_WAIT_JOINED           "joined the auto-clip, saving"
#define NOTICE_WAIT_AUTOCLIP_GAME    "Auto-clip"
#define NOTICE_AUTOCLIP_SAVED_FMT    "Auto-clip saved %d s  %s"

/* UI thread only. A new call replaces the current notice. */
void Notice_Show(NoticeKind kind, const char* text);
void Notice_Shutdown(void);

/* NULL when result is REPLAY_SAVE_STARTED. */
const char* Notice_SaveResultText(ReplaySaveStatus result);

#endif /* NOTICE_H */
