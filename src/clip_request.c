/*
 * clip_request.c - The clips the replay buffer has been asked to save
 */

#include "clip_request.h"
#include "constants.h"

#include <string.h>

#define MS_PER_SEC 1000ULL

static void CopyTarget(ClipRequest* req, const ClipTarget* target)
{
    if (target) {
        req->target = *target;
        req->target.path[sizeof(req->target.path) - 1] = '\0';
    } else {
        memset(&req->target, 0, sizeof(req->target));
    }
}

ClipJoin ClipRequest_OnTrigger(ClipRequest* req, ClipTrigger kind, int beforeSec, int afterSec,
                               const ClipTarget* target, ULONGLONG nowMs)
{
    BOOL manual = kind != CLIP_TRIGGER_AUTO_CLIP;
    ULONGLONG dueMs = nowMs + (ULONGLONG)afterSec * MS_PER_SEC;
    BOOL wasManual = req->manual;

    LWSR_ASSERT(req != NULL);
    LWSR_ASSERT(beforeSec >= 0 && afterSec >= 0);

    if (req->state == CLIP_IDLE) {
        req->state = CLIP_PENDING;
        req->firstMs = nowMs;
        req->dueMs = dueMs;
        req->beforeSec = beforeSec;
        req->manual = manual;
        CopyTarget(req, target);
        return CLIP_STARTED;
    }

    if (dueMs > req->dueMs) req->dueMs = dueMs;
    if (beforeSec > req->beforeSec) req->beforeSec = beforeSec;
    if (manual && !wasManual) CopyTarget(req, target);
    req->manual |= manual;
    return wasManual ? CLIP_EXTENDED : CLIP_JOINED;
}

ULONGLONG ClipRequest_MsLeft(const ClipRequest* req, ULONGLONG nowMs)
{
    LWSR_ASSERT(req != NULL && req->state == CLIP_PENDING);
    return req->dueMs > nowMs ? req->dueMs - nowMs : 0;
}

int ClipRequest_Seconds(const ClipRequest* req, int bufferSec, ULONGLONG nowMs)
{
    ULONGLONG elapsedSec;
    ULONGLONG total;

    LWSR_ASSERT(req != NULL && req->state == CLIP_PENDING);
    elapsedSec = nowMs > req->firstMs ? (nowMs - req->firstMs + MS_PER_SEC / 2) / MS_PER_SEC : 0;
    total = (ULONGLONG)req->beforeSec + elapsedSec;
    return total < (ULONGLONG)bufferSec ? (int)total : bufferSec;
}

void ClipRequest_Clear(ClipRequest* req)
{
    LWSR_ASSERT(req != NULL);
    memset(req, 0, sizeof(*req));
}

static int Claims(const ClipQueue* q)
{
    int claims = q->jobs;
    for (int i = 0; i < CLIP_SLOT_COUNT; i++) {
        if (q->requests[i].state == CLIP_PENDING) claims++;
    }
    return claims;
}

void ClipQueue_Open(ClipQueue* q)
{
    LWSR_ASSERT(q != NULL && q->jobs == 0);
    memset(q, 0, sizeof(*q));
    q->open = TRUE;
}

void ClipQueue_Close(ClipQueue* q)
{
    LWSR_ASSERT(q != NULL);
    q->open = FALSE;
}

ClipQueueStatus ClipQueue_Trigger(ClipQueue* q, ClipTrigger kind, int beforeSec, int afterSec,
                                  const ClipTarget* target, ULONGLONG nowMs,
                                  ClipJoin* join, ULONGLONG* msLeft)
{
    ClipRequest* req;

    LWSR_ASSERT(q != NULL && join != NULL && msLeft != NULL);
    if (!q->open) return CLIP_QUEUE_CLOSED;
    req = &q->requests[kind == CLIP_TRIGGER_SHORT_KEY ? CLIP_SLOT_SHORT : CLIP_SLOT_PROFILE];
    if (req->state == CLIP_PENDING && kind == CLIP_TRIGGER_SHORT_KEY) return CLIP_QUEUE_FULL;
    if (req->state == CLIP_IDLE && Claims(q) >= CLIP_QUEUE_CAPACITY) return CLIP_QUEUE_FULL;
    if (kind == CLIP_TRIGGER_SHORT_KEY) afterSec = 0;

    *join = ClipRequest_OnTrigger(req, kind, beforeSec, afterSec, target, nowMs);
    *msLeft = ClipRequest_MsLeft(req, nowMs);
    return CLIP_QUEUE_ACCEPTED;
}

BOOL ClipQueue_TakeDue(ClipQueue* q, int bufferSec, ULONGLONG nowMs, ClipOrder* out)
{
    LWSR_ASSERT(q != NULL && out != NULL);
    for (int i = 0; i < CLIP_SLOT_COUNT; i++) {
        ClipRequest* req = &q->requests[i];
        if (req->state != CLIP_PENDING) continue;
        if (q->open && ClipRequest_MsLeft(req, nowMs) > 0) continue;
        out->target = req->target;
        out->seconds = ClipRequest_Seconds(req, bufferSec, nowMs);
        ClipRequest_Clear(req);
        q->jobs++;
        LWSR_ASSERT(q->jobs <= CLIP_QUEUE_CAPACITY);
        return TRUE;
    }
    return FALSE;
}

void ClipQueue_JobDone(ClipQueue* q)
{
    LWSR_ASSERT(q != NULL && q->jobs > 0);
    if (q->jobs > 0) q->jobs--;
}
