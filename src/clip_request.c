/*
 * clip_request.c - The one replay clip waiting to be written
 */

#include "clip_request.h"
#include "constants.h"

#include <string.h>

#define MS_PER_SEC 1000ULL

static void CopyName(ClipRequest* req, const char* name)
{
    strncpy(req->name, name ? name : "", sizeof(req->name) - 1);
    req->name[sizeof(req->name) - 1] = '\0';
}

ClipJoin ClipRequest_OnTrigger(ClipRequest* req, ClipTrigger kind, int beforeSec, int afterSec,
                               const char* name, ULONGLONG nowMs)
{
    BOOL manual = kind == CLIP_TRIGGER_SAVE_KEY;
    ULONGLONG dueMs = nowMs + (ULONGLONG)afterSec * MS_PER_SEC;

    LWSR_ASSERT(req != NULL);
    LWSR_ASSERT(beforeSec >= 0 && afterSec >= 0);

    if (req->state == CLIP_IDLE) {
        req->state = CLIP_PENDING;
        req->firstMs = nowMs;
        req->dueMs = dueMs;
        req->beforeSec = beforeSec;
        req->manual = manual;
        CopyName(req, name);
        return CLIP_STARTED;
    }

    if (dueMs > req->dueMs) req->dueMs = dueMs;
    if (beforeSec > req->beforeSec) req->beforeSec = beforeSec;
    if (manual && !req->manual) CopyName(req, name);
    req->manual |= manual;
    return CLIP_JOINED;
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

BOOL ClipRequest_Expired(const ClipRequest* req, int bufferSec, ULONGLONG nowMs)
{
    LWSR_ASSERT(req != NULL && req->state == CLIP_PENDING);
    return nowMs > req->firstMs && nowMs - req->firstMs >= (ULONGLONG)bufferSec * MS_PER_SEC;
}

void ClipRequest_Clear(ClipRequest* req)
{
    LWSR_ASSERT(req != NULL);
    memset(req, 0, sizeof(*req));
}
