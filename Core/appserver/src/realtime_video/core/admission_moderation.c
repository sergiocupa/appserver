//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Authorized automatic admission and session moderation (step 23).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "admission_moderation.h"
#include <string.h>

void video_admission_init(VideoAdmissionModerator* mod, boolean require_lobby_for_guests)
{
    if (!mod) return;
    memset(mod, 0, sizeof(*mod));
    mod->RequireLobbyForGuests = require_lobby_for_guests;
}

int video_admission_register_token(VideoAdmissionModerator* mod,
                                   const char* token,
                                   const char* client_id,
                                   ParticipantRole role)
{
    if (!mod || !token || !client_id) return -1;
    if (mod->AuthorizedTokenCount >= ADMISSION_MAX_AUTHORIZED_TOKENS) return -1;

    uint32_t idx = mod->AuthorizedTokenCount++;
    AuthorizedToken* t = &mod->AuthorizedTokens[idx];
    memset(t, 0, sizeof(*t));

    strncpy(t->Token, token, sizeof(t->Token) - 1);
    strncpy(t->ClientId, client_id, sizeof(t->ClientId) - 1);
    t->AssignedRole = role;
    t->Active = true;

    return 0;
}

/* Fixed slots: an empty ParticipantId = free. ParticipantCount = slots in use. */
static ParticipantModerationState* find_state(const VideoAdmissionModerator* mod, const char* participant_id)
{
    for (uint32_t i = 0; i < ADMISSION_MAX_WAITING_PARTICIPANTS; i++)
    {
        const ParticipantModerationState* p = &mod->Participants[i];
        if (p->ParticipantId[0] && strcmp(p->ParticipantId, participant_id) == 0) return (ParticipantModerationState*)p;
    }
    return NULL;
}

static ParticipantModerationState* find_or_create(VideoAdmissionModerator* mod, const char* participant_id)
{
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (p) return p;
    if (strlen(participant_id) >= sizeof(mod->Participants[0].ParticipantId)) return NULL;   /* truncated, it would become another one */
    for (uint32_t i = 0; i < ADMISSION_MAX_WAITING_PARTICIPANTS; i++)
        if (!mod->Participants[i].ParticipantId[0])
        {
            p = &mod->Participants[i];
            memset(p, 0, sizeof(*p));
            memcpy(p->ParticipantId, participant_id, strlen(participant_id) + 1);
            mod->ParticipantCount++;
            return p;
        }
    return NULL;
}

static int is_refused(const ParticipantModerationState* p)
{
    return p->Status == ADMISSION_KICKED || p->Status == ADMISSION_REJECTED;
}

ParticipantAdmissionStatus video_admission_request_entry(VideoAdmissionModerator* mod,
                                                         const char* participant_id,
                                                         const char* auth_token,
                                                         ParticipantRole* out_role)
{
    if (!mod || !participant_id || !participant_id[0]) return ADMISSION_NONE;
    if (out_role) *out_role = ROLE_NONE;
    ParticipantModerationState* p = find_or_create(mod, participant_id);
    if (!p) return ADMISSION_REJECTED;
    if (is_refused(p)) return ADMISSION_REJECTED;            /* kicked or rejected does not come back alone */

    if (auth_token && auth_token[0] != '\0')
    {
        for (uint32_t i = 0; i < mod->AuthorizedTokenCount; i++)
        {
            AuthorizedToken* t = &mod->AuthorizedTokens[i];
            if (t->Active && strcmp(t->Token, auth_token) == 0)
            {
                p->Status = ADMISSION_GRANTED_AUTO;
                p->CurrentRole = t->AssignedRole;
                if (out_role) *out_role = t->AssignedRole;
                mod->TotalAutoAdmitted++;
                return ADMISSION_GRANTED_AUTO;
            }
        }
    }
    if (mod->RequireLobbyForGuests)
    {
        p->Status = ADMISSION_WAITING_LOBBY;
        p->CurrentRole = ROLE_NONE;
        return ADMISSION_WAITING_LOBBY;
    }
    p->Status = ADMISSION_GRANTED_AUTO;
    p->CurrentRole = ROLE_SUBSCRIBER;
    if (out_role) *out_role = ROLE_SUBSCRIBER;
    mod->TotalAutoAdmitted++;
    return ADMISSION_GRANTED_AUTO;
}

int video_admission_leave(VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p) return -1;
    if (is_refused(p)) return 0;                             /* stays in the table as refused */
    memset(p, 0, sizeof(*p));
    mod->ParticipantCount--;
    return 0;
}

int video_moderation_admit_from_lobby(VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p || p->Status != ADMISSION_WAITING_LOBBY) return -1;
    p->Status = ADMISSION_GRANTED_MANUAL;
    p->CurrentRole = ROLE_SUBSCRIBER;
    mod->TotalLobbyAdmitted++;
    return 0;
}

int video_moderation_reject_from_lobby(VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p) return -1;
    p->Status = ADMISSION_REJECTED;
    p->CurrentRole = ROLE_NONE;
    mod->TotalRejected++;
    return 0;
}

int video_moderation_set_audio_mute(VideoAdmissionModerator* mod, const char* participant_id, boolean mute)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p) return -1;
    p->AudioMuted = mute;
    return 0;
}

int video_moderation_set_video_mute(VideoAdmissionModerator* mod, const char* participant_id, boolean mute)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p) return -1;
    p->VideoMuted = mute;
    return 0;
}

int video_moderation_kick(VideoAdmissionModerator* mod, const char* participant_id, const char* reason)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p) return -1;
    p->Status = ADMISSION_KICKED;
    p->CurrentRole = ROLE_NONE;
    if (reason)
    {
        size_t n = strlen(reason);
        if (n >= sizeof(p->KickReason)) n = sizeof(p->KickReason) - 1;
        memcpy(p->KickReason, reason, n);
        p->KickReason[n] = 0;
    }
    mod->TotalKicked++;
    return 0;
}

int video_moderation_revoke_role(VideoAdmissionModerator* mod,
                                 const char* participant_id,
                                 ParticipantRole new_role)
{
    if (!mod || !participant_id) return -1;
    ParticipantModerationState* p = find_state(mod, participant_id);
    if (!p || is_refused(p)) return -1;
    if (new_role < p->CurrentRole) mod->TotalRoleRevoked++;
    p->CurrentRole = new_role;
    if (new_role == ROLE_NONE) p->Status = ADMISSION_REVOKED;   /* demoting to subscriber keeps the subscription */
    return 0;
}

static int is_admitted(const ParticipantModerationState* p)
{
    return p->Status == ADMISSION_GRANTED_AUTO || p->Status == ADMISSION_GRANTED_MANUAL;
}

boolean video_moderation_can_publish(const VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return false;
    const ParticipantModerationState* p = find_state(mod, participant_id);
    return p && is_admitted(p) && !p->VideoMuted && (p->CurrentRole == ROLE_PUBLISHER || p->CurrentRole == ROLE_ADMIN);
}

boolean video_moderation_can_publish_audio(const VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return false;
    const ParticipantModerationState* p = find_state(mod, participant_id);
    return p && is_admitted(p) && !p->AudioMuted && (p->CurrentRole == ROLE_PUBLISHER || p->CurrentRole == ROLE_ADMIN);
}

boolean video_moderation_can_subscribe(const VideoAdmissionModerator* mod, const char* participant_id)
{
    if (!mod || !participant_id) return false;
    const ParticipantModerationState* p = find_state(mod, participant_id);
    return p && is_admitted(p) && p->CurrentRole != ROLE_NONE;
}
