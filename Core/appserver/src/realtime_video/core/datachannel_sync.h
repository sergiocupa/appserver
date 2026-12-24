//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Object and metadata synchronization over WebRTC DataChannels (step 21).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef RTV_DATACHANNEL_SYNC_H
#define RTV_DATACHANNEL_SYNC_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include "protocol_contracts.h"
#include <stdint.h>
#include <stddef.h>

#define DATA_SYNC_MAX_OBJECT_TYPE_LEN 32
#define DATA_SYNC_MAX_PAYLOAD_LEN     1024
#define DATA_SYNC_QUEUE_CAPACITY      128

/* ---- Data channel delivery mode (step 21) ---- */
typedef enum DataDeliveryMode
{
    DATA_DELIVERY_RELIABLE_ORDERED   = 0, /* TCP-like: events, commands, chat, state */
    DATA_DELIVERY_UNRELIABLE_TIMED   = 1  /* UDP-like: telemetry, bounding boxes, subtitles dropped when late */
} DataDeliveryMode;

/* ---- Timeline entry for objects / metadata (step 21) ---- */
typedef struct VideoTimelineEntry
{
    VideoDirection    Direction;
    uint32_t          TrackId;
    vframe_id_t       FrameId;
    vtime_us          PtsUs;
    vepoch_t          Epoch;
    uint32_t          SchemaVersion;
    char              ObjectType[DATA_SYNC_MAX_OBJECT_TYPE_LEN];
    uint8_t           Payload[DATA_SYNC_MAX_PAYLOAD_LEN];
    size_t            PayloadLen;
    DataDeliveryMode  DeliveryMode;
    uint64_t          MaxLifetimeUs; /* UNRELIABLE_TIMED: expires when age > MaxLifetimeUs */
    vtime_us          EnqueueTimeUs;
    boolean           Delivered;     /* internal: already returned by match_frame (never again, finding DC-02) */
} VideoTimelineEntry;

/* ---- Data and timeline synchronization manager (step 21) ---- */
typedef struct VideoDataSyncManager
{
    boolean              ChannelOpen;
    boolean              StandbyMode; /* DataChannel active even while video is paused or absent */
    vepoch_t             CurrentEpoch;
    uint32_t             TotalPushed;
    uint32_t             TotalDelivered;
    uint32_t             TotalExpiredDropped;
    uint32_t             TotalEpochMismatchDropped;
    uint32_t             TotalReliableRefused;   /* reliable entries refused because the queue was full of reliable ones */

    /* Bounded circular queue in the memory pool */
    VideoTimelineEntry*  Entries;
    uint32_t             Capacity;
    uint32_t             Head;
    uint32_t             Tail;
    uint32_t             Count;
} VideoDataSyncManager;

/* ---- Step 21 API ---- */
int video_datasync_init(VideoDataSyncManager* mgr, uint32_t capacity, vepoch_t initial_epoch);
void video_datasync_destroy(VideoDataSyncManager* mgr);

/* Channel control (independent of the video media state) */
void video_datasync_set_channel_open(VideoDataSyncManager* mgr, boolean open);
void video_datasync_set_standby(VideoDataSyncManager* mgr, boolean standby);
void video_datasync_set_epoch(VideoDataSyncManager* mgr, vepoch_t new_epoch);

/* Queues a metadata entry / object bound to a frame, PTS and epoch. When full, the oldest
 * UNRELIABLE_TIMED entry leaves; if every entry is RELIABLE_ORDERED the new one is refused (-3), so
 * nothing reliable disappears silently (finding DC-01). 0 = queued, -2 = old epoch, -1 = bad argument. */
int video_datasync_push(VideoDataSyncManager* mgr, const VideoTimelineEntry* entry);

/* Finds the objects bound to a PTS within a time tolerance (e.g. +-33 ms) and checks the epoch.
 * Each entry is returned only once (finding DC-02); purge_stale removes the delivered ones. */
int video_datasync_match_frame(VideoDataSyncManager* mgr,
                               vepoch_t current_epoch,
                               vtime_us target_pts_us,
                               vtime_us tolerance_us,
                               VideoTimelineEntry* out_entries,
                               uint32_t max_out,
                               uint32_t* out_count);

/* Removes expired entries and entries from an old epoch */
uint32_t video_datasync_purge_stale(VideoDataSyncManager* mgr,
                                    vepoch_t current_epoch,
                                    vtime_us current_time_us);

#ifdef __cplusplus
}
#endif

#endif /* RTV_DATACHANNEL_SYNC_H */
