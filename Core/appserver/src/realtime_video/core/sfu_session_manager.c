//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Rooms with participants and roles, and reconnection with progressive backoff. See the header.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "sfu_session_manager.h"
#include <string.h>

static void copy_text(char* dst, size_t cap, const char* src)
{
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

/* ---- rooms ---- */

void video_room_init(VideoRoom* room, const char* room_id, const char* room_name, uint32_t max_participants)
{
    if (!room) return;
    memset(room, 0, sizeof(*room));
    copy_text(room->RoomId, sizeof(room->RoomId), room_id);
    copy_text(room->RoomName, sizeof(room->RoomName), room_name);
    room->MaxParticipants = (max_participants == 0 || max_participants > SFU_MAX_PARTICIPANTS) ? SFU_MAX_PARTICIPANTS : max_participants;
    room->Active = true;
}

static int slot_of(const VideoRoom* room, const char* participant_id)
{
    for (int i = 0; i < SFU_MAX_PARTICIPANTS; i++)
        if (room->Participants[i].Joined && strcmp(room->Participants[i].ParticipantId, participant_id) == 0) return i;
    return -1;
}

int video_room_add_participant(VideoRoom* room, const char* participant_id, const char* display_name,
                               ParticipantRole role, void* connection, vtime_us now_ms)
{
    if (!room || !room->Active || !participant_id || !participant_id[0]) return -1;
    if (strlen(participant_id) >= sizeof(room->Participants[0].ParticipantId)) return -1;   /* truncated, it would become another id */
    int i = slot_of(room, participant_id);
    if (i >= 0)
    {
        room->Participants[i].Role = role;
        if (connection) room->Participants[i].Connection = connection;
        return i;
    }
    if (room->ParticipantCount >= room->MaxParticipants) return -1;
    for (i = 0; i < SFU_MAX_PARTICIPANTS && room->Participants[i].Joined; i++) {}
    if (i == SFU_MAX_PARTICIPANTS) return -1;
    VideoParticipant* p = &room->Participants[i];
    memset(p, 0, sizeof(*p));
    copy_text(p->ParticipantId, sizeof(p->ParticipantId), participant_id);
    copy_text(p->DisplayName, sizeof(p->DisplayName), display_name);
    p->Role = role;
    p->Joined = true;
    p->JoinTimeMs = now_ms;
    p->Connection = connection;
    room->ParticipantCount++;
    return i;
}

int video_room_remove_participant(VideoRoom* room, const char* participant_id)
{
    if (!room || !participant_id) return -1;
    int i = slot_of(room, participant_id);
    if (i < 0) return 0;
    /* only the slot: the others stay in place, and the connection belongs to the caller (findings SFU-05/06) */
    memset(&room->Participants[i], 0, sizeof(room->Participants[i]));
    room->ParticipantCount--;
    return 1;
}

VideoParticipant* video_room_find_participant(VideoRoom* room, const char* participant_id)
{
    if (!room || !participant_id) return NULL;
    int i = slot_of(room, participant_id);
    return i >= 0 ? &room->Participants[i] : NULL;
}

/* ---- reconnection ---- */

void video_reconnect_policy_init(VideoReconnectionPolicy* p, uint32_t max_attempts, uint32_t initial_delay_ms,
                                 uint32_t max_delay_ms, uint32_t multiplier)
{
    if (!p) return;
    p->MaxAttempts = max_attempts == 0 ? SFU_DEFAULT_MAX_RECONNECT_ATTEMPTS : max_attempts;
    p->InitialBackoffMs = initial_delay_ms == 0 ? 100 : initial_delay_ms;
    p->MaxBackoffMs = max_delay_ms == 0 ? 2000 : max_delay_ms;
    if (p->MaxBackoffMs < p->InitialBackoffMs) p->MaxBackoffMs = p->InitialBackoffMs;
    p->Multiplier = multiplier == 0 ? 2 : multiplier;
    p->JitterPct = 0;
}

void video_reconnect_state_init(VideoReconnectionState* s)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

static uint32_t draw(VideoReconnectionState* s)
{
    uint32_t x = s->Seed ? s->Seed : 0x9E3779B9u;            /* xorshift32 */
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    s->Seed = x;
    return x;
}

uint32_t video_reconnect_on_failure(VideoReconnectionState* s, const VideoReconnectionPolicy* p, vtime_us current_time_ms)
{
    if (!s || !p) return 0;
    if (s->CurrentAttempt >= p->MaxAttempts) { s->IsReconnecting = false; return 0; }
    uint64_t base = s->CurrentAttempt == 0 ? p->InitialBackoffMs : (uint64_t)s->NextDelayMs * p->Multiplier;   /* 64 bits: no overflow */
    if (base > p->MaxBackoffMs) base = p->MaxBackoffMs;
    s->CurrentAttempt++;
    s->NextDelayMs = (uint32_t)base;
    s->IsReconnecting = true;
    s->LastAttemptTimeMs = current_time_ms;
    uint32_t wait = (uint32_t)base;
    uint32_t pct = p->JitterPct > 100 ? 100 : p->JitterPct;
    if (pct)
    {
        uint64_t range = base * pct / 100;                    /* drawn in [base - range, base] */
        wait = (uint32_t)(base - (range ? draw(s) % (range + 1) : 0));
        if (!wait) wait = 1;
    }
    return wait;
}

void video_reconnect_on_success(VideoReconnectionState* s)
{
    if (!s) return;
    s->CurrentAttempt = 0;
    s->NextDelayMs = 0;
    s->IsReconnecting = false;
}
