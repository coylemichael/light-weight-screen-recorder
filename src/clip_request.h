/*
 * clip_request.h - The clips the replay buffer has been asked to save
 *
 * A trigger is a press of a save key or an auto-clip detection. A profile
 * trigger asks for beforeSec seconds before it and afterSec seconds after
 * it. The first one starts a request; any profile trigger while one is
 * pending joins it, so the moment is written once: the longest before, the
 * latest due time, and the length capped to what the buffer holds. A
 * short-key trigger has its own request that is due at once and never
 * joins.
 *
 * Capacity: one file being written and one snapshot queued behind it. A
 * pending request has a slot reserved, so a trigger that would need a third
 * is refused at the trigger and every accepted clip is written.
 *
 * Times are GetTickCount64 milliseconds. Pure: no Win32 calls. The replay
 * buffer guards its ClipQueue with one lock and calls these under it.
 */

#ifndef CLIP_REQUEST_H
#define CLIP_REQUEST_H

#include <windows.h>

#define CLIP_QUEUE_CAPACITY 2

typedef enum {
    CLIP_IDLE,
    CLIP_PENDING
} ClipRequestState;

typedef enum {
    CLIP_TRIGGER_SAVE_KEY,
    CLIP_TRIGGER_AUTO_CLIP,
    CLIP_TRIGGER_SHORT_KEY
} ClipTrigger;

typedef enum {
    CLIP_STARTED,   /* the trigger started a new request */
    CLIP_EXTENDED,  /* it joined a pending request that a save-key press is part of */
    CLIP_JOINED     /* it joined a pending auto-clip */
} ClipJoin;

/* Where a clip is written and who hears when its file is closed. */
typedef struct {
    char path[MAX_PATH];
    HWND notifyWnd;
    UINT notifyMsg;
} ClipTarget;

typedef struct {
    ClipRequestState state;
    ULONGLONG firstMs;      /* the first trigger */
    ULONGLONG dueMs;        /* when the snapshot is taken */
    int beforeSec;          /* the longest before of the merged triggers */
    BOOL manual;            /* a save-key press is part of it */
    ClipTarget target;      /* the first save-key press's, else the first trigger's */
} ClipRequest;

ClipJoin ClipRequest_OnTrigger(ClipRequest* req, ClipTrigger kind, int beforeSec, int afterSec,
                               const ClipTarget* target, ULONGLONG nowMs);

/* Milliseconds until the pending clip is due; 0 when it is due now. */
ULONGLONG ClipRequest_MsLeft(const ClipRequest* req, ULONGLONG nowMs);

/* Length to write now: before plus the rounded seconds since the first
 * trigger, capped to bufferSec. The newest footage wins the cap. */
int ClipRequest_Seconds(const ClipRequest* req, int bufferSec, ULONGLONG nowMs);

void ClipRequest_Clear(ClipRequest* req);

typedef enum {
    CLIP_SLOT_PROFILE,
    CLIP_SLOT_SHORT,
    CLIP_SLOT_COUNT
} ClipSlot;

typedef struct {
    BOOL open;                              /* the buffer loop is running */
    ClipRequest requests[CLIP_SLOT_COUNT];
    int jobs;                               /* snapshots taken whose file is not yet closed */
} ClipQueue;

typedef enum {
    CLIP_QUEUE_ACCEPTED,
    CLIP_QUEUE_CLOSED,      /* the buffer is not running, or is stopping */
    CLIP_QUEUE_FULL         /* a file is being written and another is queued or reserved */
} ClipQueueStatus;

/* A due request, moved out of the queue to become one file. */
typedef struct {
    ClipTarget target;
    int seconds;
} ClipOrder;

/* Empties the requests and accepts triggers. No job may be outstanding. */
void ClipQueue_Open(ClipQueue* q);

/* Refuses every later trigger; every pending request is due from now on. */
void ClipQueue_Close(ClipQueue* q);

ClipQueueStatus ClipQueue_Trigger(ClipQueue* q, ClipTrigger kind, int beforeSec, int afterSec,
                                  const ClipTarget* target, ULONGLONG nowMs,
                                  ClipJoin* join, ULONGLONG* msLeft);

/* Moves one due request into out and counts it as a job. FALSE when none is due. */
BOOL ClipQueue_TakeDue(ClipQueue* q, int bufferSec, ULONGLONG nowMs, ClipOrder* out);

/* A job's file is closed, or its snapshot failed and was reported. */
void ClipQueue_JobDone(ClipQueue* q);

#endif /* CLIP_REQUEST_H */
