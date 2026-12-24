//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Authorized automatic admission and session moderation (step 23).
//  Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef RTV_ADMISSION_MODERATION_H
#define RTV_ADMISSION_MODERATION_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include "protocol_contracts.h"
#include "sfu_session_manager.h"
#include <stdint.h>
#include <stddef.h>

#define ADMISSION_MAX_AUTHORIZED_TOKENS 32
#define ADMISSION_MAX_WAITING_PARTICIPANTS 64
#define ADMISSION_TOKEN_MAX_LEN 64

/* ---- Participant admission state (step 23) ---- */
typedef enum ParticipantAdmissionStatus
{
    ADMISSION_NONE           = 0,
    ADMISSION_GRANTED_AUTO   = 1, /* Pre-authorized device/origin: enters directly, no waiting */
    ADMISSION_WAITING_LOBBY  = 2, /* In the lobby waiting for a moderator's authorization */
    ADMISSION_GRANTED_MANUAL = 3, /* Admitted manually by a moderator */
    ADMISSION_REJECTED       = 4, /* Rejected by the moderator */
    ADMISSION_REVOKED        = 5, /* Permission revoked during the session */
    ADMISSION_KICKED         = 6  /* Kicked from the session */
} ParticipantAdmissionStatus;

/* ---- Pre-authorization token for continuous streaming (cameras / drones / operators) ---- */
typedef struct AuthorizedToken
{
    char            Token[ADMISSION_TOKEN_MAX_LEN];
    char            ClientId[64];
    ParticipantRole AssignedRole;
    boolean         Active;
} AuthorizedToken;

/* ---- Admission and moderation state of one participant ---- */
typedef struct ParticipantModerationState
{
    char                       ParticipantId[64];
    ParticipantAdmissionStatus Status;
    ParticipantRole            CurrentRole;
    boolean                    AudioMuted;
    boolean                    VideoMuted;
    vtime_us                   StatusChangeTimeMs;
    char                       KickReason[128];
} ParticipantModerationState;

/* ---- Automatic admission and moderation manager (step 23) ---- */
typedef struct VideoAdmissionModerator
{
    boolean                     RequireLobbyForGuests; /* If true, clients without an authorized token go to the lobby */
    uint32_t                    AuthorizedTokenCount;
    AuthorizedToken             AuthorizedTokens[ADMISSION_MAX_AUTHORIZED_TOKENS];

    uint32_t                    ParticipantCount;
    ParticipantModerationState  Participants[ADMISSION_MAX_WAITING_PARTICIPANTS];

    /* Statistics */
    uint32_t                    TotalAutoAdmitted;
    uint32_t                    TotalLobbyAdmitted;
    uint32_t                    TotalRejected;
    uint32_t                    TotalKicked;
    uint32_t                    TotalRoleRevoked;
} VideoAdmissionModerator;

/* ---- Step 23 API ---- */
void video_admission_init(VideoAdmissionModerator* mod, boolean require_lobby_for_guests);

/* Registers a pre-authorized token for continuous devices (drones, security cameras, etc.) */
int video_admission_register_token(VideoAdmissionModerator* mod,
                                   const char* token,
                                   const char* client_id,
                                   ParticipantRole role);

/* Requests the participant's admission to the session:
 * with a valid pre-authorized token -> ADMISSION_GRANTED_AUTO at once (no waiting);
 * a guest with RequireLobbyForGuests -> ADMISSION_WAITING_LOBBY;
 * otherwise -> ADMISSION_GRANTED_AUTO as a guest. */
ParticipantAdmissionStatus video_admission_request_entry(VideoAdmissionModerator* mod,
                                                         const char* participant_id,
                                                         const char* auth_token,
                                                         ParticipantRole* out_role);

/* Leaving the session frees the slot (finding ADM-04: the table was never cleared and, after 64
 * identities, every new one was refused). Kicked and rejected participants do not leave this way:
 * they stay refused until the end of the session (findings ADM-01 and ADM-02). 0 = left, -1 = not there. */
int video_admission_leave(VideoAdmissionModerator* mod, const char* participant_id);

/* Moderator/admin actions. The room router (sfu_router, 8.7) checks
 * can_publish/can_publish_audio/can_subscribe on every frame (finding ADM-05). */
int video_moderation_admit_from_lobby(VideoAdmissionModerator* mod, const char* participant_id);
int video_moderation_reject_from_lobby(VideoAdmissionModerator* mod, const char* participant_id);

int video_moderation_set_audio_mute(VideoAdmissionModerator* mod, const char* participant_id, boolean mute);
int video_moderation_set_video_mute(VideoAdmissionModerator* mod, const char* participant_id, boolean mute);

int video_moderation_kick(VideoAdmissionModerator* mod, const char* participant_id, const char* reason);

/* Changes the role. Demoting a publisher to subscriber removes only the publishing (finding
 * ADM-03); to ROLE_NONE the participation is revoked. */
int video_moderation_revoke_role(VideoAdmissionModerator* mod,
                                 const char* participant_id,
                                 ParticipantRole new_role);

/* Whether the participant may currently publish video */
boolean video_moderation_can_publish(const VideoAdmissionModerator* mod, const char* participant_id);

/* Audio: admitted, publisher (or admin) and audio not muted. Muted video does not remove the audio
 * (8.7: video_moderation_can_publish includes the muted video). */
boolean video_moderation_can_publish_audio(const VideoAdmissionModerator* mod, const char* participant_id);

/* Whether the participant may currently receive video */
boolean video_moderation_can_subscribe(const VideoAdmissionModerator* mod, const char* participant_id);

#ifdef __cplusplus
}
#endif

#endif /* RTV_ADMISSION_MODERATION_H */
