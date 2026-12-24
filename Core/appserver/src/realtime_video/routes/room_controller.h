//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  room_controller: rooms with several browsers over our own WebRTC (phase 8.7 of
//  docs/webrtc.html). Each participant publishes (camera and microphone) over one connection and
//  subscribes to each other publisher over a connection of its own; the server forwards the encoded
//  frames without re-encoding (core/sfu_router), with admission and moderation checked on every
//  frame (core/admission_moderation). Joining or leaving renegotiates nobody.
//
//  The coordinator (rtv_rooms_create ... rtv_rooms_leave) is the room logic without HTTP: the HTTP
//  route below only parses and calls it, and the unit tests call it directly.
//
//    POST /api/rooms/create               body: "room=<name>&lobby=0|1" and, as many times as wanted,
//                                         "token=<t>&client=<id>&role=publisher|moderator|admin|subscriber":
//                                         creates the room (lobby=1: whoever arrives without a token
//                                         waits) and registers the token
//    POST /api/rooms/join                 "room=&participant=&token=" -> {"admission":"auto|lobby|rejected","role"}
//    POST /api/rooms/connection           "room=&participant=&type=publish" or "...&type=subscribe&from=<publisher>"
//                                         -> {"id"}: the client makes the offer (H.264 video and Opus audio)
//    POST /api/rooms/offer/<id>           client's SDP offer -> {"sdp"}
//    POST /api/rooms/candidate/<id>       "candidate:..." (empty = end)
//    GET  /api/rooms/candidates/<id>      -> {"candidates":[...],"end"}
//    GET  /api/rooms/state/<id>           -> connection and track state
//    POST /api/rooms/close/<id>
//    POST /api/rooms/moderate             "room=&participant=&action=kick|demote|promote|mute-video|
//                                         unmute-video|mute-audio|unmute-audio|admit|reject&reason="
//    POST /api/rooms/leave                "room=&participant="
//    GET  /api/rooms/state                -> rooms, participants, publications and subscriptions with counters
//
//  Tests: RealtimeVideo.SfuRouterForwardsAndModerates (the router), RealtimeVideo.RoomCoordinatorLifecycle
//  (the coordinator); with Chrome, Core/WebRtc/test/interop/room87.py.

#pragma once
#include "appserver.h"
#include "../core/admission_moderation.h"

#ifdef __cplusplus
extern "C" {
#endif

Element* rtv_rooms_route(Message* message);
int      rtv_rooms_start(void);
void     rtv_rooms_stop(void);

/* ---- coordinator (no HTTP) ---- */

typedef enum RtvRoomResult
{
    RTV_ROOM_OK            = 0,
    RTV_ROOM_BAD_ARGUMENT  = -1,
    RTV_ROOM_UNKNOWN       = -2,   /* no such room */
    RTV_ROOM_FULL          = -3,   /* room or room table full */
    RTV_ROOM_REFUSED       = -4,   /* moderation refused (unknown participant or wrong state) */
    RTV_ROOM_TOKEN_REFUSED = -5,   /* token repeated or no free slot */
    RTV_ROOM_UNKNOWN_ACTION = -6
} RtvRoomResult;

/* Creates the room (or finds it) and, with a token, registers it. *created = 1 if it is new. */
RtvRoomResult rtv_rooms_create(const char* room, int lobby, const char* token, const char* client, ParticipantRole role, int* created);
/* Admission: the status and the role; admitted participants enter the room. */
RtvRoomResult rtv_rooms_join(const char* room, const char* participant, const char* token,
                             ParticipantAdmissionStatus* status, ParticipantRole* role);
/* Moderation action: kick, demote, promote, mute-video, unmute-video, mute-audio, unmute-audio, admit,
 * reject. *closed: connections closed by a kick. */
RtvRoomResult rtv_rooms_moderate(const char* room, const char* participant, const char* action, const char* reason, int* closed);
/* The participant leaves; *closed: how many connections were closed. */
RtvRoomResult rtv_rooms_leave(const char* room, const char* participant, int* closed);
/* For tests and diagnostics: may 'participant' publish video / subscribe right now? -1 = unknown room. */
int           rtv_rooms_can_publish(const char* room, const char* participant);
int           rtv_rooms_can_subscribe(const char* room, const char* participant);
/* Number of rooms in use. */
int           rtv_rooms_count(void);
/* Ends the room: closes its connections; the room is freed once they are gone (its name is free at once). */
RtvRoomResult rtv_rooms_end(const char* room, int* closed);

/* What a screen needs to know about one room (first use): publications and participants. */
#define RTV_SNAP_MAX 64
typedef struct RtvRoomSnapshot
{
    int exists, lobby, n_pub, n_part;
    struct { char participant[64]; long long video; } pub[RTV_SNAP_MAX];
    struct { char id[64]; int admission, in_room; } part[RTV_SNAP_MAX];
} RtvRoomSnapshot;
int           rtv_rooms_snapshot(const char* room, RtvRoomSnapshot* out);   /* 1 = the room exists */

const char*   rtv_role_text(ParticipantRole r);
const char*   rtv_admission_text(ParticipantAdmissionStatus st);
ParticipantRole rtv_role_from_text(const char* t);

#ifdef __cplusplus
}
#endif
