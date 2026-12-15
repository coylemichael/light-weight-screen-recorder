/*
 * clip_request.h - The one replay clip waiting to be written
 *
 * A trigger is a press of the save key or an auto-clip detection. It asks
 * for beforeSec seconds before it and afterSec seconds after it. The first
 * trigger starts a request; any trigger while one is pending joins it, so
 * the moment is written once: the longest before, the latest due time, and
 * the length capped to what the buffer holds. Times are GetTickCount64
 * milliseconds. Pure: no Win32 calls, UI thread only.
 */

#ifndef CLIP_REQUEST_H
#define CLIP_REQUEST_H

#include <windows.h>

#define CLIP_REQUEST_NAME_LEN 64

typedef enum {
    CLIP_IDLE,
    CLIP_PENDING
} ClipRequestState;

typedef enum {
    CLIP_TRIGGER_SAVE_KEY,
    CLIP_TRIGGER_AUTO_CLIP
} ClipTrigger;

typedef enum {
    CLIP_STARTED,   /* the trigger started a new request */
    CLIP_JOINED     /* the trigger joined the pending request */
} ClipJoin;

typedef struct {
    ClipRequestState state;
    ULONGLONG firstMs;      /* the first trigger */
    ULONGLONG dueMs;        /* when the clip is written */
    int beforeSec;          /* the longest before of the merged triggers */
    BOOL manual;            /* a save-key press is part of it */
    char name[CLIP_REQUEST_NAME_LEN];  /* file name tag: the first save-key press's, else the first trigger's */
} ClipRequest;

ClipJoin ClipRequest_OnTrigger(ClipRequest* req, ClipTrigger kind, int beforeSec, int afterSec,
                               const char* name, ULONGLONG nowMs);

/* Milliseconds until the pending clip is due; 0 when it is due now. */
ULONGLONG ClipRequest_MsLeft(const ClipRequest* req, ULONGLONG nowMs);

/* Length to write now: before plus the rounded seconds since the first
 * trigger, capped to bufferSec. The newest footage wins the cap. */
int ClipRequest_Seconds(const ClipRequest* req, int bufferSec, ULONGLONG nowMs);

/* TRUE once the first trigger is older than the buffer: retrying cannot
 * save it any more. */
BOOL ClipRequest_Expired(const ClipRequest* req, int bufferSec, ULONGLONG nowMs);

void ClipRequest_Clear(ClipRequest* req);

#endif /* CLIP_REQUEST_H */
