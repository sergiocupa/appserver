//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Room router (phase 8.7): forwards each publisher's encoded frames to its subscribers, without
//  re-encoding. Logic only, like the rest of core/: connections are opaque pointers owned by the
//  caller, and sending, keyframe requests and closing are the caller's functions (SfuOutput).
//  routes/room_controller.c wires this to the real WebRTC connections.
//
//  Model: each participant publishes over one connection (video and audio reaching the server) and
//  subscribes to each publisher over a connection of its own (the server only sends). Joining or
//  leaving does not renegotiate anybody's connection.
//
//  Moderation is checked on every frame (finding ADM-05: kicking or demoting only changed the table,
//  forwarding went on): a frame goes out only if the publisher may publish that media (video:
//  video_moderation_can_publish; audio: video_moderation_can_publish_audio) and the subscriber may
//  subscribe. Kicking (sfu_router_kick) also removes the participant from the room and closes all of
//  its connections, the publishing and subscribing ones, and those of others subscribed to it.
//
//  Keyframe: a subscription's video only starts (and only resumes, after being blocked by
//  moderation) on a keyframe; the router asks the publisher for one (PLI) and drops what comes
//  before. A subscriber's keyframe request (the browser lost packets) goes to the publisher; requests
//  to the same publisher are at least SFU_KEYFRAME_INTERVAL_US apart.
//
//  Time: the frame goes out with its capture instant on the local clock. Each media of each publisher
//  has an anchor at the first frame; from there on the time follows the publisher's RTP timestamp
//  (90 kHz video, 48 kHz audio), so the publisher's pacing passes through intact. The anchor uses the
//  capture instant from the publisher's SR, when it has arrived, with a single offset for video and
//  audio of the same publisher: their synchronization reaches the subscribers.
//
//  Tests: RealtimeVideo.SfuRouterForwardsAndModerates (unittests); with Chrome,
//  Core/WebRtc/test/interop/room87.py.

#ifndef RTV_SFU_ROUTER_H
#define RTV_SFU_ROUTER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "sfu_session_manager.h"
#include "admission_moderation.h"
#include <stdint.h>
#include <stddef.h>

#define SFU_MAX_PUBLICATIONS      SFU_MAX_PARTICIPANTS
#define SFU_MAX_SUBSCRIPTIONS     256
#define SFU_KEYFRAME_INTERVAL_US  300000

typedef enum SfuMedia
{
    SFU_MEDIA_VIDEO = 0,
    SFU_MEDIA_AUDIO = 1
} SfuMedia;

typedef struct SfuFrame
{
    SfuMedia       Media;
    const uint8_t* Data;
    size_t         N;
    int            Key;            /* video: keyframe */
    uint32_t       Ts;             /* publisher's RTP timestamp */
    int64_t        CaptureNtpUs;   /* capture instant from the publisher's SR; -1 = no SR yet */
} SfuFrame;

typedef struct SfuOutput
{
    /* Sends a frame over a subscription connection. 0 = ok. */
    int  (*Send)(void* user, void* connection, SfuMedia media, const uint8_t* f, size_t n, uint64_t capture_us);
    /* Asks the publisher for a keyframe, over the publishing connection. 0 = ok. */
    int  (*RequestKeyframe)(void* user, void* connection);
    /* The connection left the router (kick or leave): the caller closes it. May be NULL. */
    void (*Close)(void* user, void* connection);
    void* User;
} SfuOutput;

typedef struct SfuAnchor
{
    int      Has;
    uint32_t Ts0, LastTs;
    int64_t  Cycles;               /* wraps of the 32-bit timestamp */
    uint64_t Base;                 /* capture (local clock) of the first frame */
} SfuAnchor;

typedef struct SfuPublication
{
    boolean   Active;
    char      Participant[64];
    void*     Connection;
    SfuAnchor Anchor[2];
    int       HasNtpOffset;
    int64_t   NtpOffset;           /* local clock - publisher's NTP */
    uint64_t  LastKeyframeRequest;
    long long Received[2], Blocked[2], KeyframeRequests, KeyframeRequestsHeld;
} SfuPublication;

typedef struct SfuSubscription
{
    boolean   Active;
    char      Subscriber[64];
    char      Publisher[64];
    void*     Connection;
    int       WaitsKeyframe;       /* video: drops until the next keyframe */
    int       BlockedNow[2];       /* moderation held the last frame (diagnostics and resume) */
    long long Sent[2], Failures[2], BeforeKeyframe, Blocked[2];
} SfuSubscription;

typedef struct VideoSfuRouter
{
    VideoRoom*               Room;
    VideoAdmissionModerator* Mod;
    SfuOutput                Output;
    SfuPublication           Pub[SFU_MAX_PUBLICATIONS];
    SfuSubscription          Sub[SFU_MAX_SUBSCRIPTIONS];
} VideoSfuRouter;

void sfu_router_init(VideoSfuRouter* r, VideoRoom* room, VideoAdmissionModerator* mod, const SfuOutput* output);

/* Publishes over 'connection'. The participant must be in the room; the permission is checked on
 * every frame (someone who cannot publish yet gets its frames blocked). Returns the index, or -1
 * (not in the room, repeated connection, no free slot). */
int  sfu_router_publish(VideoSfuRouter* r, const char* participant, void* connection);

/* 'subscriber' starts receiving what 'publisher' publishes, over 'connection' (send only). The
 * publisher need not be publishing yet. Requests a keyframe if it already is. Index or -1
 * (subscriber not in the room, subscribing to itself, repeated connection, no free slot). */
int  sfu_router_subscribe(VideoSfuRouter* r, const char* subscriber, const char* publisher, void* connection, uint64_t now_us);

/* A frame arrived over the publishing connection 'connection'. Returns to how many subscriptions it
 * went (-1: the connection is not a publishing one). */
int  sfu_router_frame(VideoSfuRouter* r, void* connection, const SfuFrame* f, uint64_t now_us);

/* The subscriber of 'connection' asked for a keyframe: it goes to the publisher (with the minimum
 * interval). 1 = requested, 0 = held or the publisher is not publishing, -1 = not a subscription. */
int  sfu_router_request_keyframe(VideoSfuRouter* r, void* connection, uint64_t now_us);

/* The connection closed (the browser left, the network dropped): it leaves the router, without
 * calling Close. 1 = it was the router's, 0 = it was not. */
int  sfu_router_connection_lost(VideoSfuRouter* r, void* connection);

/* The participant leaves: its publication, its subscriptions and those of others subscribed to it
 * leave the router (Close on each connection), and it leaves the room and the admission. Returns how
 * many connections. */
int  sfu_router_leave(VideoSfuRouter* r, const char* participant);

/* Kicks (video_moderation_kick) and removes everything of it, like sfu_router_leave; it stays refused
 * in the admission. Returns how many connections it closed, or -1 if it was not in the admission. */
int  sfu_router_kick(VideoSfuRouter* r, const char* participant, const char* reason);

SfuPublication*  sfu_router_publication(VideoSfuRouter* r, const char* participant);
SfuSubscription* sfu_router_subscription(VideoSfuRouter* r, const char* subscriber, const char* publisher);

#ifdef __cplusplus
}
#endif

#endif /* RTV_SFU_ROUTER_H */
