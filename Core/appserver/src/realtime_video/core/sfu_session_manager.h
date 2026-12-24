//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Rooms with participants and roles, and the reconnection policy with progressive backoff.
//  Logic only (phase 8.1): knows neither transport nor media. Each participant's connection is
//  an opaque pointer owned by the caller; the room never frees it. The router of the previous
//  version worked over simulated signaling and was discarded; the current one (8.7) is
//  sfu_router.h, over the real connections (routes/room_controller.c).

#ifndef RTV_SFU_SESSION_MANAGER_H
#define RTV_SFU_SESSION_MANAGER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include "protocol_contracts.h"
#include <stdint.h>
#include <stddef.h>

#define SFU_MAX_ROOMS 32
#define SFU_MAX_PARTICIPANTS 64
#define SFU_DEFAULT_MAX_RECONNECT_ATTEMPTS 5

typedef enum ParticipantRole
{
    ROLE_NONE       = 0,
    ROLE_SUBSCRIBER = 1, /* receives only */
    ROLE_PUBLISHER  = 2, /* sends camera / source */
    ROLE_MODERATOR  = 3, /* manages participants */
    ROLE_ADMIN      = 4  /* full control of the room */
} ParticipantRole;

typedef struct VideoParticipant
{
    char            ParticipantId[64];
    char            DisplayName[64];
    ParticipantRole Role;
    boolean         Joined;      /* slot in use */
    vtime_us        JoinTimeMs;
    void*           Connection;  /* the caller's; the room neither creates nor frees it */
} VideoParticipant;

/* Fixed slots: a participant does not move while in the room, so the pointer returned by
 * video_room_find_participant stays valid until it leaves (the previous version shifted the
 * array on removal, finding SFU-06). */
typedef struct VideoRoom
{
    char             RoomId[64];
    char             RoomName[64];
    boolean          Active;
    uint32_t         MaxParticipants;
    uint32_t         ParticipantCount;
    VideoParticipant Participants[SFU_MAX_PARTICIPANTS];
} VideoRoom;

typedef struct VideoReconnectionPolicy
{
    uint32_t MaxAttempts;
    uint32_t InitialBackoffMs;
    uint32_t MaxBackoffMs;
    uint32_t Multiplier;
    uint32_t JitterPct;      /* 0..100: the wait is drawn between (100 - JitterPct)% and 100% */
} VideoReconnectionPolicy;

typedef struct VideoReconnectionState
{
    uint32_t CurrentAttempt;
    uint32_t NextDelayMs;    /* wait without the random draw (the base for the next one) */
    boolean  IsReconnecting;
    vtime_us LastAttemptTimeMs;
    uint32_t Seed;           /* reproducible draw; 0 = fixed seed */
} VideoReconnectionState;

/* ---- rooms ---- */
void video_room_init(VideoRoom* room, const char* room_id, const char* room_name, uint32_t max_participants);

/* Joins (or updates the role of someone already in). Returns the slot, or -1 if the room is full
 * or the arguments are invalid. 'connection' is stored as is. */
int video_room_add_participant(VideoRoom* room, const char* participant_id, const char* display_name,
                               ParticipantRole role, void* connection, vtime_us now_ms);

/* Leaves. 1 if it left, 0 if it was not there, -1 bad argument. The connection is not freed here. */
int video_room_remove_participant(VideoRoom* room, const char* participant_id);

VideoParticipant* video_room_find_participant(VideoRoom* room, const char* participant_id);

/* ---- reconnection with progressive backoff ---- */
void video_reconnect_policy_init(VideoReconnectionPolicy* p, uint32_t max_attempts, uint32_t initial_delay_ms,
                                 uint32_t max_delay_ms, uint32_t multiplier);
void video_reconnect_state_init(VideoReconnectionState* s);

/* Network failure: returns the wait before the next attempt in ms, or 0 past the maximum. The base
 * grows by Multiplier up to MaxBackoffMs (without overflowing, finding SFU-08); with JitterPct, the
 * returned wait is drawn below the base. */
uint32_t video_reconnect_on_failure(VideoReconnectionState* s, const VideoReconnectionPolicy* p, vtime_us current_time_ms);
void     video_reconnect_on_success(VideoReconnectionState* s);

#ifdef __cplusplus
}
#endif

#endif /* RTV_SFU_SESSION_MANAGER_H */
