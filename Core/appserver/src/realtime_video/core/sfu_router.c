//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Room router: see the header.

#include "sfu_router.h"
#include <string.h>

static const uint32_t CLOCK_RATE[2] = { 90000, 48000 };

static int same(const char* a, const char* b) { return a && b && strcmp(a, b) == 0; }

static void copy_text(char* d, size_t cap, const char* s)
{
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(d, s, n);
    d[n] = 0;
}

void sfu_router_init(VideoSfuRouter* r, VideoRoom* room, VideoAdmissionModerator* mod, const SfuOutput* output)
{
    if (!r) return;
    memset(r, 0, sizeof *r);
    r->Room = room;
    r->Mod = mod;
    if (output) r->Output = *output;
}

static int connection_in_use(const VideoSfuRouter* r, const void* c)
{
    for (int i = 0; i < SFU_MAX_PUBLICATIONS; i++) if (r->Pub[i].Active && r->Pub[i].Connection == c) return 1;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++) if (r->Sub[i].Active && r->Sub[i].Connection == c) return 1;
    return 0;
}

SfuPublication* sfu_router_publication(VideoSfuRouter* r, const char* participant)
{
    if (!r || !participant) return NULL;
    for (int i = 0; i < SFU_MAX_PUBLICATIONS; i++)
        if (r->Pub[i].Active && same(r->Pub[i].Participant, participant)) return &r->Pub[i];
    return NULL;
}

SfuSubscription* sfu_router_subscription(VideoSfuRouter* r, const char* subscriber, const char* publisher)
{
    if (!r || !subscriber || !publisher) return NULL;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
        if (r->Sub[i].Active && same(r->Sub[i].Subscriber, subscriber) && same(r->Sub[i].Publisher, publisher)) return &r->Sub[i];
    return NULL;
}

static void request_keyframe(VideoSfuRouter* r, SfuPublication* p, uint64_t now_us, int force)
{
    if (!force && p->LastKeyframeRequest && now_us - p->LastKeyframeRequest < SFU_KEYFRAME_INTERVAL_US) { p->KeyframeRequestsHeld++; return; }
    p->LastKeyframeRequest = now_us ? now_us : 1;
    p->KeyframeRequests++;
    if (r->Output.RequestKeyframe) r->Output.RequestKeyframe(r->Output.User, p->Connection);
}

int sfu_router_publish(VideoSfuRouter* r, const char* participant, void* connection)
{
    if (!r || !participant || !participant[0] || !connection || !r->Room) return -1;
    if (!video_room_find_participant(r->Room, participant)) return -1;
    if (sfu_router_publication(r, participant) || connection_in_use(r, connection)) return -1;
    for (int i = 0; i < SFU_MAX_PUBLICATIONS; i++)
        if (!r->Pub[i].Active)
        {
            SfuPublication* p = &r->Pub[i];
            memset(p, 0, sizeof *p);
            p->Active = true;
            copy_text(p->Participant, sizeof p->Participant, participant);
            p->Connection = connection;
            /* those already subscribed to this publisher (before it published) wait for the keyframe */
            for (int k = 0; k < SFU_MAX_SUBSCRIPTIONS; k++)
                if (r->Sub[k].Active && same(r->Sub[k].Publisher, participant)) r->Sub[k].WaitsKeyframe = 1;
            return i;
        }
    return -1;
}

int sfu_router_subscribe(VideoSfuRouter* r, const char* subscriber, const char* publisher, void* connection, uint64_t now_us)
{
    if (!r || !subscriber || !subscriber[0] || !publisher || !publisher[0] || !connection || !r->Room) return -1;
    if (same(subscriber, publisher)) return -1;
    if (!video_room_find_participant(r->Room, subscriber)) return -1;
    if (sfu_router_subscription(r, subscriber, publisher) || connection_in_use(r, connection)) return -1;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
        if (!r->Sub[i].Active)
        {
            SfuSubscription* a = &r->Sub[i];
            memset(a, 0, sizeof *a);
            a->Active = true;
            copy_text(a->Subscriber, sizeof a->Subscriber, subscriber);
            copy_text(a->Publisher, sizeof a->Publisher, publisher);
            a->Connection = connection;
            a->WaitsKeyframe = 1;
            SfuPublication* p = sfu_router_publication(r, publisher);
            if (p) request_keyframe(r, p, now_us, 1);   /* a newcomer does not wait for the browser's GOP */
            return i;
        }
    return -1;
}

/* Capture instant (local clock) of the frame, from the media anchor of the publisher. */
static uint64_t capture_time(SfuPublication* p, const SfuFrame* f, uint64_t now_us)
{
    SfuAnchor* a = &p->Anchor[f->Media];
    if (!a->Has)
    {
        if (f->CaptureNtpUs >= 0)
        {
            if (!p->HasNtpOffset) { p->NtpOffset = (int64_t)now_us - f->CaptureNtpUs; p->HasNtpOffset = 1; }
            a->Base = (uint64_t)(f->CaptureNtpUs + p->NtpOffset);
        }
        else a->Base = now_us;
        a->Ts0 = a->LastTs = f->Ts;
        a->Cycles = 0;
        a->Has = 1;
    }
    /* 32-bit timestamp wrap: moves forward by less than half a turn */
    if (f->Ts < a->LastTs && a->LastTs - f->Ts > 0x80000000u) a->Cycles++;
    else if (f->Ts > a->LastTs && f->Ts - a->LastTs > 0x80000000u) a->Cycles--;   /* reordered across the wrap */
    a->LastTs = f->Ts;
    int64_t dt = a->Cycles * 4294967296LL + (int64_t)f->Ts - (int64_t)a->Ts0;
    int64_t us = dt * 1000000 / (int64_t)CLOCK_RATE[f->Media];
    int64_t c = (int64_t)a->Base + us;
    return c > 0 ? (uint64_t)c : 0;
}

static boolean may_publish_media(const VideoSfuRouter* r, const char* id, SfuMedia m)
{
    return m == SFU_MEDIA_VIDEO ? video_moderation_can_publish(r->Mod, id) : video_moderation_can_publish_audio(r->Mod, id);
}

int sfu_router_frame(VideoSfuRouter* r, void* connection, const SfuFrame* f, uint64_t now_us)
{
    if (!r || !connection || !f || !f->Data || !f->N || (f->Media != SFU_MEDIA_VIDEO && f->Media != SFU_MEDIA_AUDIO)) return -1;
    SfuPublication* p = NULL;
    for (int i = 0; i < SFU_MAX_PUBLICATIONS && !p; i++) if (r->Pub[i].Active && r->Pub[i].Connection == connection) p = &r->Pub[i];
    if (!p) return -1;
    int m = f->Media;
    p->Received[m]++;
    uint64_t cap = capture_time(p, f, now_us);
    boolean allowed = may_publish_media(r, p->Participant, f->Media);
    if (!allowed) p->Blocked[m]++;
    int sent = 0, wants_key = 0;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
    {
        SfuSubscription* a = &r->Sub[i];
        if (!a->Active || !same(a->Publisher, p->Participant)) continue;
        if (!allowed || !video_moderation_can_subscribe(r->Mod, a->Subscriber))
        {
            a->Blocked[m]++;
            a->BlockedNow[m] = 1;
            continue;
        }
        if (a->BlockedNow[m])
        {
            a->BlockedNow[m] = 0;
            if (m == SFU_MEDIA_VIDEO) a->WaitsKeyframe = 1;   /* resumes on a keyframe */
        }
        if (m == SFU_MEDIA_VIDEO && a->WaitsKeyframe)
        {
            if (!f->Key) { a->BeforeKeyframe++; wants_key = 1; continue; }
            a->WaitsKeyframe = 0;
        }
        int rc = r->Output.Send ? r->Output.Send(r->Output.User, a->Connection, f->Media, f->Data, f->N, cap) : -1;
        if (rc == 0) { a->Sent[m]++; sent++; }
        else a->Failures[m]++;
    }
    if (wants_key) request_keyframe(r, p, now_us, 0);
    return sent;
}

int sfu_router_request_keyframe(VideoSfuRouter* r, void* connection, uint64_t now_us)
{
    if (!r || !connection) return -1;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
        if (r->Sub[i].Active && r->Sub[i].Connection == connection)
        {
            SfuPublication* p = sfu_router_publication(r, r->Sub[i].Publisher);
            if (!p) return 0;
            long long before = p->KeyframeRequests;
            request_keyframe(r, p, now_us, 0);
            return p->KeyframeRequests != before;
        }
    return -1;
}

int sfu_router_connection_lost(VideoSfuRouter* r, void* connection)
{
    if (!r || !connection) return 0;
    for (int i = 0; i < SFU_MAX_PUBLICATIONS; i++)
        if (r->Pub[i].Active && r->Pub[i].Connection == connection) { memset(&r->Pub[i], 0, sizeof r->Pub[i]); return 1; }
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
        if (r->Sub[i].Active && r->Sub[i].Connection == connection) { memset(&r->Sub[i], 0, sizeof r->Sub[i]); return 1; }
    return 0;
}

/* Removes everything of the participant from the router; Close on each connection. */
static int remove_all(VideoSfuRouter* r, const char* id)
{
    int n = 0;
    for (int i = 0; i < SFU_MAX_SUBSCRIPTIONS; i++)
    {
        SfuSubscription* a = &r->Sub[i];
        if (!a->Active || !(same(a->Subscriber, id) || same(a->Publisher, id))) continue;
        void* c = a->Connection;
        memset(a, 0, sizeof *a);
        if (r->Output.Close) r->Output.Close(r->Output.User, c);
        n++;
    }
    SfuPublication* p = sfu_router_publication(r, id);
    if (p)
    {
        void* c = p->Connection;
        memset(p, 0, sizeof *p);
        if (r->Output.Close) r->Output.Close(r->Output.User, c);
        n++;
    }
    return n;
}

int sfu_router_leave(VideoSfuRouter* r, const char* participant)
{
    if (!r || !participant || !participant[0]) return 0;
    int n = remove_all(r, participant);
    if (r->Room) video_room_remove_participant(r->Room, participant);
    if (r->Mod) video_admission_leave(r->Mod, participant);
    return n;
}

int sfu_router_kick(VideoSfuRouter* r, const char* participant, const char* reason)
{
    if (!r || !participant || !participant[0] || !r->Mod) return -1;
    if (video_moderation_kick(r->Mod, participant, reason) != 0) return -1;
    int n = remove_all(r, participant);
    if (r->Room) video_room_remove_participant(r->Room, participant);
    return n;
}
