//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Object and metadata synchronization over WebRTC DataChannels (step 21).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "datachannel_sync.h"
#include "memory_pool.h"
#include <string.h>

int video_datasync_init(VideoDataSyncManager* mgr, uint32_t capacity, vepoch_t initial_epoch)
{
    if (!mgr) return -1;
    memset(mgr, 0, sizeof(*mgr));

    uint32_t cap = (capacity == 0) ? DATA_SYNC_QUEUE_CAPACITY : capacity;
    mgr->Entries = (VideoTimelineEntry*)memop_alloc_raw(sizeof(VideoTimelineEntry) * cap);
    if (!mgr->Entries)
        return -1;

    memset(mgr->Entries, 0, sizeof(VideoTimelineEntry) * cap);
    mgr->Capacity = cap;
    mgr->Head = 0;
    mgr->Tail = 0;
    mgr->Count = 0;
    mgr->CurrentEpoch = initial_epoch;
    mgr->ChannelOpen = true;
    mgr->StandbyMode = false;

    return 0;
}

void video_datasync_destroy(VideoDataSyncManager* mgr)
{
    if (!mgr) return;

    if (mgr->Entries)
    {
        memop_free_raw(mgr->Entries);
        mgr->Entries = NULL;
    }
    mgr->Capacity = 0;
    mgr->Count = 0;
}

void video_datasync_set_channel_open(VideoDataSyncManager* mgr, boolean open)
{
    if (mgr) mgr->ChannelOpen = open;
}

void video_datasync_set_standby(VideoDataSyncManager* mgr, boolean standby)
{
    if (mgr) mgr->StandbyMode = standby;
}

void video_datasync_set_epoch(VideoDataSyncManager* mgr, vepoch_t new_epoch)
{
    if (mgr) mgr->CurrentEpoch = new_epoch;
}

/* Removes the entry at position k (0 = oldest), shifting the following ones back by one. */
static void remove_at(VideoDataSyncManager* mgr, uint32_t k)
{
    for (uint32_t i = k; i + 1 < mgr->Count; i++)
        mgr->Entries[(mgr->Tail + i) % mgr->Capacity] = mgr->Entries[(mgr->Tail + i + 1) % mgr->Capacity];
    mgr->Count--;
    mgr->Head = (mgr->Tail + mgr->Count) % mgr->Capacity;
}

int video_datasync_push(VideoDataSyncManager* mgr, const VideoTimelineEntry* entry)
{
    if (!mgr || !mgr->Entries || !entry) return -1;

    /* Rejects data from an old epoch (avoids applying stale objects after a source change) */
    if (entry->Epoch < mgr->CurrentEpoch)
    {
        mgr->TotalEpochMismatchDropped++;
        return -2;
    }

    if (mgr->Count >= mgr->Capacity)
    {
        /* full: the oldest timed entry leaves; a reliable one never disappears silently */
        uint32_t k = 0;
        while (k < mgr->Count && mgr->Entries[(mgr->Tail + k) % mgr->Capacity].DeliveryMode != DATA_DELIVERY_UNRELIABLE_TIMED) k++;
        if (k == mgr->Count)
        {
            mgr->TotalReliableRefused++;
            return -3;
        }
        remove_at(mgr, k);
        mgr->TotalExpiredDropped++;
    }

    VideoTimelineEntry* e = &mgr->Entries[mgr->Head];
    *e = *entry;
    e->Delivered = false;
    mgr->Head = (mgr->Head + 1) % mgr->Capacity;
    mgr->Count++;
    mgr->TotalPushed++;
    return 0;
}

int video_datasync_match_frame(VideoDataSyncManager* mgr,
                               vepoch_t current_epoch,
                               vtime_us target_pts_us,
                               vtime_us tolerance_us,
                               VideoTimelineEntry* out_entries,
                               uint32_t max_out,
                               uint32_t* out_count)
{
    if (!mgr || !mgr->Entries || !out_count) return -1;
    *out_count = 0;
    for (uint32_t i = 0; i < mgr->Count; i++)
    {
        VideoTimelineEntry* e = &mgr->Entries[(mgr->Tail + i) % mgr->Capacity];
        if (e->Delivered || e->Epoch != current_epoch) continue;
        int64_t diff = (int64_t)e->PtsUs - (int64_t)target_pts_us;
        if (diff < 0) diff = -diff;
        if ((uint64_t)diff <= tolerance_us && out_entries && *out_count < max_out)
        {
            out_entries[*out_count] = *e;
            (*out_count)++;
            e->Delivered = true;
            mgr->TotalDelivered++;
        }
    }
    return 0;
}

/* Compacts in place, keeping the order (finding DC-03: it used to allocate and copy the whole
 * capacity on every call). Old-epoch, expired and already delivered entries leave. */
uint32_t video_datasync_purge_stale(VideoDataSyncManager* mgr,
                                    vepoch_t current_epoch,
                                    vtime_us current_time_us)
{
    if (!mgr || !mgr->Entries || mgr->Count == 0) return 0;
    uint32_t kept = 0, purged = 0;
    for (uint32_t i = 0; i < mgr->Count; i++)
    {
        VideoTimelineEntry* e = &mgr->Entries[(mgr->Tail + i) % mgr->Capacity];
        boolean drop = false;
        if (e->Epoch < current_epoch) { drop = true; mgr->TotalEpochMismatchDropped++; }
        else if (e->DeliveryMode == DATA_DELIVERY_UNRELIABLE_TIMED && e->MaxLifetimeUs > 0 &&
                 current_time_us > e->EnqueueTimeUs && (current_time_us - e->EnqueueTimeUs) > e->MaxLifetimeUs)
        { drop = true; mgr->TotalExpiredDropped++; }
        else if (e->Delivered) drop = true;
        if (drop) { purged++; continue; }
        if (kept != i) mgr->Entries[(mgr->Tail + kept) % mgr->Capacity] = *e;
        kept++;
    }
    mgr->Count = kept;
    mgr->Head = (mgr->Tail + kept) % mgr->Capacity;
    return purged;
}
