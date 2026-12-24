//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  room_controller: see the header.
//
//  Threads (as in realtime_controller): the HTTP routes call the connection directly (the library
//  has one lock per connection) and never with the lock held here; events arrive only on the loop
//  thread (wrtc_engine_events). The router and the rooms stay under the lock here; the only one that
//  calls the library with it held is the loop thread (sending frames and requesting keyframes, from
//  inside the event). A connection is only closed by the loop and when no route is using it (in_use).
//
//  A connection enters the router when it connects (the publisher gets its frames forwarded; the
//  subscriber asks the publisher for a keyframe and receives from there on) and leaves when it drops
//  or closes. Kick and leave close the connections through the loop (the router marks 'close').

#include "room_controller.h"
#include "appserver_log.h"
#include "connection/wrtc_connection.h"
#include "media/wrtc_format.h"
#include "base/wrtc_base.h"
#include "base/wrtc_time.h"
#include "base/wrtc_udp.h"
#include "../core/sfu_router.h"
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define ROOMS_MAX          4
#define ROOMS_MAX_PEERS    64
#define ROOMS_MAX_CANDS    32
#define ROOMS_SDP_CAP      65536
#define ROOMS_UNUSED_US    120000000ull   /* connection created and never connected: closed after 2 min */

typedef struct Room
{
    int                     used, lobby, ending;   /* ending: rtv_rooms_end; freed once no connection refers to it */
    char                    name[64];
    VideoRoom               room;
    VideoAdmissionModerator mod;
    VideoSfuRouter          rt;
} Room;

typedef struct Peer
{
    int          used, id, room, publishes;
    char         participant[64], publisher[64];
    WrtcConnection* c;
    int          track_v, track_a;
    int          state, connected, registered, refused, close, in_use;
    uint64_t     created_us;
    char         cands[ROOMS_MAX_CANDS][256];
    int          n_cands, cands_end;
    long long    plis;
} Peer;

static struct
{
    int        ready, stop, next_id;
    xmutex_t   lock;
    WrtcEngine* m;
    Thread*    thr;
    Room       rooms[ROOMS_MAX];
    Peer       p[ROOMS_MAX_PEERS];
} G;

static int valid_id(const char* id)
{
    if (!id || !id[0] || strlen(id) >= 64) return 0;
    for (const char* p = id; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-')) return 0;
    return 1;
}

/* ------------------------------------------------------------------ router output (lock held) */

static int output_send(void* u, void* connection, SfuMedia media, const uint8_t* f, size_t n, uint64_t capture_us)
{
    (void)u;
    Peer* p = (Peer*)connection;
    if (!p->c || p->close) return -1;
    int t = media == SFU_MEDIA_VIDEO ? p->track_v : p->track_a;
    return wrtc_connection_send_frame(p->c, t, f, n, WRTC_INPUT_ANNEX_B, capture_us) == WRTC_OK ? 0 : -1;
}

static int output_request_keyframe(void* u, void* connection)
{
    (void)u;
    Peer* p = (Peer*)connection;
    if (!p->c || p->close) return -1;
    return wrtc_connection_request_keyframe(p->c, p->track_v) == WRTC_OK ? 0 : -1;
}

static void output_close(void* u, void* connection)
{
    (void)u;
    ((Peer*)connection)->close = 1;      /* the loop closes it */
}

/* ------------------------------------------------------------------ events (loop thread) */

static void on_event(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    (void)c;
    Peer* p = (Peer*)user;
    uint64_t now = wrtc_now_us();
    thread_mutex_lock_inline(&G.lock);
    Room* s = &G.rooms[p->room];
    switch (e->type)
    {
        case WRTC_CONNECTION_EV_FRAME:
            if (p->publishes && p->registered && s->used)
            {
                SfuFrame f;
                memset(&f, 0, sizeof f);
                f.Media = e->track == p->track_v ? SFU_MEDIA_VIDEO : SFU_MEDIA_AUDIO;
                f.Data = e->data;
                f.N = e->n;
                f.Key = e->key;
                f.Ts = e->ts;
                f.CaptureNtpUs = e->capture_ntp_us;
                sfu_router_frame(&s->rt, p, &f, now);
            }
            break;
        case WRTC_CONNECTION_EV_STATE:
            p->state = (int)e->state;
            if (e->state == WRTC_CONNECTION_CONNECTED && !p->connected)
            {
                p->connected = 1;
                int k = !s->used ? -1 : p->publishes ? sfu_router_publish(&s->rt, p->participant, p)
                                                     : sfu_router_subscribe(&s->rt, p->participant, p->publisher, p, now);
                if (k >= 0) p->registered = 1;
                else { p->refused = 1; p->close = 1; }   /* left the room or was kicked while negotiating */
            }
            if (e->state == WRTC_CONNECTION_FAILED || e->state == WRTC_CONNECTION_CLOSED) p->close = 1;
            break;
        case WRTC_CONNECTION_EV_CANDIDATE:
            if (e->text && p->n_cands < ROOMS_MAX_CANDS) snprintf(p->cands[p->n_cands++], sizeof p->cands[0], "%s", e->text);
            break;
        case WRTC_CONNECTION_EV_END_OF_CANDIDATES:
            p->cands_end = 1;
            break;
        case WRTC_CONNECTION_EV_REQUEST_KEYFRAME:
            p->plis++;
            if (!p->publishes && p->registered && s->used) sfu_router_request_keyframe(&s->rt, p, now);
            break;
        default:
            break;
    }
    thread_mutex_unlock_inline(&G.lock);
}

#ifdef _WIN32
static DWORD WINAPI loop(void* arg)
#else
static void* loop(void* arg)
#endif
{
    (void)arg;
    while (!G.stop)
    {
        wrtc_engine_events(G.m, 2);
        for (int i = 0; i < ROOMS_MAX_PEERS; i++)
        {
            Peer* p = &G.p[i];
            WrtcConnection* to_close = NULL;
            int release = 0;
            uint64_t now = wrtc_now_us();
            thread_mutex_lock_inline(&G.lock);
            if (p->used && !p->connected && now > p->created_us && now - p->created_us > ROOMS_UNUSED_US) p->close = 1;
            if (p->used && p->close && p->in_use == 0)
            {
                /* leaves the router before closing: no frame goes to it any more */
                if (p->registered && G.rooms[p->room].used) sfu_router_connection_lost(&G.rooms[p->room].rt, p);
                p->registered = 0;
                to_close = p->c;
                release = 1;
            }
            int pid = p->id, was_connected = p->connected, refused = p->refused, pub = p->publishes;
            char room_name[80];
            snprintf(room_name, sizeof room_name, "%s", G.rooms[p->room].name);
            thread_mutex_unlock_inline(&G.lock);
            if (!release) continue;
            if (to_close) wrtc_connection_close(to_close);
            {
                /* 9.4 / 10.4: balance of the connection; one never connected is an orphan */
                char tag[24], note[160];
                snprintf(tag, sizeof tag, "room-c%d", pid);
                snprintf(note, sizeof note, "%s in room '%s'%s%s", pub ? "publisher" : "viewer", room_name,
                         was_connected ? "" : ", orphan (never connected, released by timeout)", refused ? ", refused by the room" : "");
                AppLogBalance left = { 0, 0, 0, note };
                if (!was_connected) app_log(APPLOG_WARN, "rooms", tag, room_name, "orphan connection released (created, never connected)");
                app_log_session_end("rooms", tag, &left);
            }
            thread_mutex_lock_inline(&G.lock);
            memset(p, 0, sizeof *p);
            thread_mutex_unlock_inline(&G.lock);
        }
        /* a room being ended is freed once its connections are gone */
        thread_mutex_lock_inline(&G.lock);
        for (int r = 0; r < ROOMS_MAX; r++)
        {
            if (!G.rooms[r].used || !G.rooms[r].ending) continue;
            int refs = 0;
            for (int i = 0; i < ROOMS_MAX_PEERS; i++) if (G.p[i].used && G.p[i].room == r) refs++;
            if (!refs) { app_log(APPLOG_INFO, "rooms", NULL, G.rooms[r].name, "room ended and freed"); memset(&G.rooms[r], 0, sizeof G.rooms[r]); }
        }
        thread_mutex_unlock_inline(&G.lock);
    }
    for (int i = 0; i < ROOMS_MAX_PEERS; i++)
        if (G.p[i].used && G.p[i].c) wrtc_connection_close(G.p[i].c);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

int rtv_rooms_start(void)
{
    if (G.ready) return 1;
    memset(&G, 0, sizeof G);
    thread_mutex_init_inline(&G.lock);
    wrtc_network_init();
    G.m = wrtc_engine_create(NULL);
    if (!G.m) { app_log(APPLOG_WARN, "rooms", NULL, NULL, "could not create the engine\n"); thread_mutex_destroy_inline(&G.lock); return 0; }
    int st = 0;
    G.thr = thread_create(loop, NULL, &st);
    if (!G.thr) { wrtc_engine_destroy(G.m); G.m = NULL; thread_mutex_destroy_inline(&G.lock); return 0; }
    G.next_id = 1;
    G.ready = 1;
    app_log(APPLOG_INFO, "rooms", NULL, NULL, "WebRTC rooms at /api/rooms\n");
    fflush(stdout);
    return 1;
}

void rtv_rooms_stop(void)
{
    if (!G.ready) return;
    G.stop = 1;
    wrtc_engine_wake(G.m);
    thread_join(&G.thr);
    wrtc_engine_destroy(G.m);
    thread_mutex_destroy_inline(&G.lock);
    G.ready = 0;
}

/* ------------------------------------------------------------------ coordinator */

/* With the lock held. */
static Room* find_room(const char* name)
{
    for (int i = 0; i < ROOMS_MAX; i++)
        if (G.rooms[i].used && !G.rooms[i].ending && !strcmp(G.rooms[i].name, name)) return &G.rooms[i];
    return NULL;
}

ParticipantRole rtv_role_from_text(const char* t)
{
    if (!t) return ROLE_NONE;
    if (!strcmp(t, "publisher")) return ROLE_PUBLISHER;
    if (!strcmp(t, "moderator")) return ROLE_MODERATOR;
    if (!strcmp(t, "admin")) return ROLE_ADMIN;
    if (!strcmp(t, "subscriber")) return ROLE_SUBSCRIBER;
    return ROLE_NONE;
}

const char* rtv_role_text(ParticipantRole r)
{
    switch (r)
    {
        case ROLE_SUBSCRIBER: return "subscriber";
        case ROLE_PUBLISHER:  return "publisher";
        case ROLE_MODERATOR:  return "moderator";
        case ROLE_ADMIN:      return "admin";
        default:              return "none";
    }
}

const char* rtv_admission_text(ParticipantAdmissionStatus st)
{
    switch (st)
    {
        case ADMISSION_GRANTED_AUTO:   return "auto";
        case ADMISSION_WAITING_LOBBY:  return "lobby";
        case ADMISSION_GRANTED_MANUAL: return "admitted";
        case ADMISSION_REJECTED:       return "rejected";
        case ADMISSION_REVOKED:        return "revoked";
        case ADMISSION_KICKED:         return "kicked";
        default:                       return "none";
    }
}

RtvRoomResult rtv_rooms_create(const char* name, int lobby, const char* token, const char* client, ParticipantRole role, int* created)
{
    if (created) *created = 0;
    int with_token = token && token[0];
    if (!G.ready || !valid_id(name) || (with_token && (!valid_id(client) || role == ROLE_NONE))) return RTV_ROOM_BAD_ARGUMENT;
    int failed = 0, made = 0;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    for (int i = 0; i < ROOMS_MAX && !s; i++)
        if (!G.rooms[i].used)
        {
            s = &G.rooms[i];
            memset(s, 0, sizeof *s);
            s->used = 1;
            snprintf(s->name, sizeof s->name, "%s", name);
            s->lobby = lobby ? 1 : 0;
            video_room_init(&s->room, name, name, SFU_MAX_PARTICIPANTS);
            video_admission_init(&s->mod, lobby ? true : false);
            SfuOutput out = { output_send, output_request_keyframe, output_close, NULL };
            sfu_router_init(&s->rt, &s->room, &s->mod, &out);
            made = 1;
        }
    if (s && with_token && video_admission_register_token(&s->mod, token, client, role) != 0) failed = 1;
    thread_mutex_unlock_inline(&G.lock);
    if (!s) return RTV_ROOM_FULL;
    if (created) *created = made;
    return failed ? RTV_ROOM_TOKEN_REFUSED : RTV_ROOM_OK;
}

RtvRoomResult rtv_rooms_join(const char* name, const char* participant, const char* token,
                             ParticipantAdmissionStatus* status, ParticipantRole* role)
{
    ParticipantRole r = ROLE_NONE;
    ParticipantAdmissionStatus st = ADMISSION_NONE;
    if (status) *status = st;
    if (role) *role = r;
    if (!G.ready || !valid_id(name) || !valid_id(participant)) return RTV_ROOM_BAD_ARGUMENT;
    RtvRoomResult res = RTV_ROOM_OK;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (!s) res = RTV_ROOM_UNKNOWN;
    else
    {
        st = video_admission_request_entry(&s->mod, participant, token && token[0] ? token : NULL, &r);
        if ((st == ADMISSION_GRANTED_AUTO || st == ADMISSION_GRANTED_MANUAL) &&
            video_room_add_participant(&s->room, participant, participant, r, NULL, wrtc_now_us() / 1000) < 0)
        {
            video_admission_leave(&s->mod, participant);
            res = RTV_ROOM_FULL;
        }
    }
    thread_mutex_unlock_inline(&G.lock);
    if (status) *status = st;
    if (role) *role = r;
    return res;
}

RtvRoomResult rtv_rooms_moderate(const char* name, const char* participant, const char* action, const char* reason, int* closed)
{
    if (closed) *closed = 0;
    if (!G.ready || !valid_id(name) || !valid_id(participant) || !action) return RTV_ROOM_BAD_ARGUMENT;
    int rc = -1, known = 1, n = 0;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (!s) rc = -2;
    else if (!strcmp(action, "kick")) { n = sfu_router_kick(&s->rt, participant, reason && reason[0] ? reason : NULL); rc = n < 0 ? -1 : 0; }
    else if (!strcmp(action, "demote")) rc = video_moderation_revoke_role(&s->mod, participant, ROLE_SUBSCRIBER);
    else if (!strcmp(action, "promote")) rc = video_moderation_revoke_role(&s->mod, participant, ROLE_PUBLISHER);
    else if (!strcmp(action, "mute-video")) rc = video_moderation_set_video_mute(&s->mod, participant, true);
    else if (!strcmp(action, "unmute-video")) rc = video_moderation_set_video_mute(&s->mod, participant, false);
    else if (!strcmp(action, "mute-audio")) rc = video_moderation_set_audio_mute(&s->mod, participant, true);
    else if (!strcmp(action, "unmute-audio")) rc = video_moderation_set_audio_mute(&s->mod, participant, false);
    else if (!strcmp(action, "admit"))
    {
        rc = video_moderation_admit_from_lobby(&s->mod, participant);
        if (rc == 0 && video_room_add_participant(&s->room, participant, participant, ROLE_SUBSCRIBER, NULL, wrtc_now_us() / 1000) < 0) rc = -1;
    }
    else if (!strcmp(action, "reject")) rc = video_moderation_reject_from_lobby(&s->mod, participant);
    else known = 0;
    if (s && rc == 0)
    {
        /* the role in the room follows moderation (publishing: the publishing connection checks it) */
        VideoParticipant* vp = video_room_find_participant(&s->room, participant);
        if (vp && !strcmp(action, "demote")) vp->Role = ROLE_SUBSCRIBER;
        if (vp && !strcmp(action, "promote")) vp->Role = ROLE_PUBLISHER;
    }
    thread_mutex_unlock_inline(&G.lock);
    if (!known) return RTV_ROOM_UNKNOWN_ACTION;
    if (rc == -2) return RTV_ROOM_UNKNOWN;
    if (rc != 0) return RTV_ROOM_REFUSED;
    if (closed) *closed = n;
    return RTV_ROOM_OK;
}

RtvRoomResult rtv_rooms_leave(const char* name, const char* participant, int* closed)
{
    if (closed) *closed = 0;
    if (!G.ready || !valid_id(name) || !valid_id(participant)) return RTV_ROOM_BAD_ARGUMENT;
    int n = -1;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (s) n = sfu_router_leave(&s->rt, participant);
    thread_mutex_unlock_inline(&G.lock);
    if (n < 0) return RTV_ROOM_UNKNOWN;
    if (closed) *closed = n;
    return RTV_ROOM_OK;
}

static int check_permission(const char* name, const char* participant, int subscribe)
{
    if (!G.ready || !name || !participant) return -1;
    int r = -1;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (s) r = subscribe ? video_moderation_can_subscribe(&s->mod, participant) : video_moderation_can_publish(&s->mod, participant);
    thread_mutex_unlock_inline(&G.lock);
    return r;
}

int rtv_rooms_can_publish(const char* name, const char* participant)   { return check_permission(name, participant, 0); }
int rtv_rooms_can_subscribe(const char* name, const char* participant) { return check_permission(name, participant, 1); }

RtvRoomResult rtv_rooms_end(const char* name, int* closed)
{
    if (closed) *closed = 0;
    if (!G.ready || !valid_id(name)) return RTV_ROOM_BAD_ARGUMENT;
    int n = 0;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (s)
    {
        int idx = (int)(s - G.rooms);
        for (int i = 0; i < ROOMS_MAX_PEERS; i++)
            if (G.p[i].used && G.p[i].room == idx && !G.p[i].close) { G.p[i].close = 1; n++; }
        s->ending = 1;
    }
    thread_mutex_unlock_inline(&G.lock);
    if (G.m) wrtc_engine_wake(G.m);
    if (closed) *closed = n;
    return s ? RTV_ROOM_OK : RTV_ROOM_UNKNOWN;
}

int rtv_rooms_snapshot(const char* name, RtvRoomSnapshot* out)
{
    memset(out, 0, sizeof *out);
    if (!G.ready || !valid_id(name)) return 0;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    if (s)
    {
        out->exists = 1;
        out->lobby = s->lobby;
        for (int k = 0; k < SFU_MAX_PUBLICATIONS && out->n_pub < RTV_SNAP_MAX; k++)
        {
            const SfuPublication* p = &s->rt.Pub[k];
            if (!p->Active) continue;
            snprintf(out->pub[out->n_pub].participant, sizeof out->pub[0].participant, "%s", p->Participant);
            out->pub[out->n_pub].video = p->Received[0];
            out->n_pub++;
        }
        for (uint32_t k = 0; k < ADMISSION_MAX_WAITING_PARTICIPANTS && out->n_part < RTV_SNAP_MAX; k++)
        {
            const ParticipantModerationState* m = &s->mod.Participants[k];
            if (!m->ParticipantId[0]) continue;
            snprintf(out->part[out->n_part].id, sizeof out->part[0].id, "%s", m->ParticipantId);
            out->part[out->n_part].admission = (int)m->Status;
            out->part[out->n_part].in_room = video_room_find_participant(&s->room, m->ParticipantId) != NULL;
            out->n_part++;
        }
    }
    thread_mutex_unlock_inline(&G.lock);
    return out->exists;
}

int rtv_rooms_count(void)
{
    if (!G.ready) return 0;
    int n = 0;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < ROOMS_MAX; i++) n += G.rooms[i].used ? 1 : 0;
    thread_mutex_unlock_inline(&G.lock);
    return n;
}

/* ------------------------------------------------------------------ routes */

static void respond(Message* message, Element* root, int status)
{
    StringX* s = yb_render(root);
    if (s) { message->Response = message_response_create_content(status, APPLICATION_JSON, s->Content, (int)s->Length); yb_free_render(s); }
    else message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    yb_free(root);
}

static void fail(Message* message, int status, const char* msg, int code)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 0);
    yb_str(root, "error", (char*)msg);
    if (code) yb_str(root, "code", (char*)wrtc_error_text(code));
    respond(message, root, status);
}

static void ok(Message* message)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_part(Message* message, int idx, char* out, size_t cap)
{
    out[0] = 0;
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    size_t n = s->Length < cap - 1 ? (size_t)s->Length : cap - 1;
    memcpy(out, s->Content, n);
    out[n] = 0;
}

/* Body "key=value&...": the value of 'name'. 1 if the key came (even empty). */
static int read_param(Message* message, const char* name, char* out, size_t cap)
{
    out[0] = 0;
    const char* p = message->Content.Content;
    if (!p || message->Content.Length <= 0) return 0;
    const char* end = p + message->Content.Length;
    size_t ln = strlen(name);
    while (p < end)
    {
        const char* e = p;
        while (e < end && *e != '&') e++;
        if ((size_t)(e - p) > ln && memcmp(p, name, ln) == 0 && p[ln] == '=')
        {
            size_t n = (size_t)(e - p) - ln - 1;
            if (n >= cap) n = cap - 1;
            memcpy(out, p + ln + 1, n);
            out[n] = 0;
            while (n && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
            return 1;
        }
        p = e + 1;
    }
    return 0;
}

static void route_create(Message* message)
{
    char name[64], lobby[8], token[64], client[64], role[16];
    read_param(message, "room", name, sizeof name);
    read_param(message, "lobby", lobby, sizeof lobby);
    int with_token = read_param(message, "token", token, sizeof token) && token[0];
    read_param(message, "client", client, sizeof client);
    read_param(message, "role", role, sizeof role);
    int created = 0;
    RtvRoomResult r = rtv_rooms_create(name, !strcmp(lobby, "1"), with_token ? token : NULL, client, rtv_role_from_text(role), &created);
    if (r == RTV_ROOM_BAD_ARGUMENT) { fail(message, HTTP_STATUS_BAD_REQUEST, "room=<name> and, for a token, client=<id>&role=publisher|moderator|admin|subscriber", 0); return; }
    if (r == RTV_ROOM_FULL) { fail(message, HTTP_STATUS_SERVICE_UNAVAILABLE, "room limit", 0); return; }
    if (r == RTV_ROOM_TOKEN_REFUSED) { fail(message, HTTP_STATUS_BAD_REQUEST, "token not registered (repeated or no free slot)", 0); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_bool(root, "created", created);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_join(Message* message)
{
    char name[64], part[64], token[64];
    read_param(message, "room", name, sizeof name);
    read_param(message, "participant", part, sizeof part);
    read_param(message, "token", token, sizeof token);
    ParticipantRole role = ROLE_NONE;
    ParticipantAdmissionStatus st = ADMISSION_NONE;
    RtvRoomResult r = rtv_rooms_join(name, part, token, &st, &role);
    if (r == RTV_ROOM_BAD_ARGUMENT) { fail(message, HTTP_STATUS_BAD_REQUEST, "room=<name>&participant=<id>", 0); return; }
    if (r == RTV_ROOM_UNKNOWN) { fail(message, HTTP_STATUS_NOT_FOUND, "unknown room", 0); return; }
    if (r == RTV_ROOM_FULL) { fail(message, HTTP_STATUS_SERVICE_UNAVAILABLE, "room full", 0); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", st != ADMISSION_REJECTED && st != ADMISSION_NONE);
    yb_str(root, "admission", (char*)rtv_admission_text(st));
    yb_str(root, "role", (char*)rtv_role_text(role));
    respond(message, root, st == ADMISSION_REJECTED || st == ADMISSION_NONE ? HTTP_STATUS_FORBIDDEN : HTTP_STATUS_OK);
}

static int add_track(WrtcConnection* c, WrtcSdpType type, WrtcSdpDirection dir, const char* stream, const char* id)
{
    static const WrtcFormat H264 = WRTC_FMT_H264;
    static const WrtcFormat OPUS = WRTC_FMT_OPUS;
    WrtcTrackConfig t;
    memset(&t, 0, sizeof t);
    t.type = type;
    t.direction = dir;
    t.formats = type == WRTC_SDP_VIDEO ? &H264 : &OPUS;
    t.n_formats = 1;
    t.stream = stream;
    t.id = id;
    return wrtc_connection_track(c, &t);
}

static void route_connection(Message* message)
{
    char name[64], part[64], type[16], from[64];
    read_param(message, "room", name, sizeof name);
    read_param(message, "participant", part, sizeof part);
    read_param(message, "type", type, sizeof type);
    read_param(message, "from", from, sizeof from);
    int publishes = !strcmp(type, "publish");
    if (!valid_id(name) || !valid_id(part) || (!publishes && (strcmp(type, "subscribe") || !valid_id(from) || !strcmp(from, part))))
    {
        fail(message, HTTP_STATUS_BAD_REQUEST, "room=&participant=&type=publish, or type=subscribe&from=<other participant>", 0);
        return;
    }
    const char* refusal = NULL;
    Peer* p = NULL;
    int id = 0, room = -1;
    thread_mutex_lock_inline(&G.lock);
    Room* s = find_room(name);
    VideoParticipant* vp = s ? video_room_find_participant(&s->room, part) : NULL;
    if (!s) refusal = "unknown room";
    else if (!vp) refusal = "participant not in the room (join first)";
    else if (publishes && vp->Role != ROLE_PUBLISHER && vp->Role != ROLE_ADMIN) refusal = "the role does not publish";
    else if (!publishes && !video_moderation_can_subscribe(&s->mod, part)) refusal = "not allowed to subscribe";
    else
    {
        room = (int)(s - G.rooms);
        for (int i = 0; i < ROOMS_MAX_PEERS && !p; i++)
            if (!G.p[i].used)
            {
                p = &G.p[i];
                memset(p, 0, sizeof *p);
                p->used = 1;
                p->id = id = G.next_id++;
                p->room = room;
                p->publishes = publishes;
                snprintf(p->participant, sizeof p->participant, "%s", part);
                snprintf(p->publisher, sizeof p->publisher, "%s", publishes ? part : from);
                p->track_v = p->track_a = -1;
                p->in_use = 1;                                /* nobody closes it before the connection exists */
                p->created_us = wrtc_now_us();
                char tag[24];
                snprintf(tag, sizeof tag, "room-c%d", p->id);
                app_log_session_begin("rooms", tag);
                app_log(APPLOG_INFO, "rooms", tag, s->name, "%s connection for '%s'", publishes ? "publish" : "subscribe", part);
            }
        if (!p) refusal = "connection limit";
    }
    thread_mutex_unlock_inline(&G.lock);
    if (refusal) { fail(message, !s || !vp ? HTTP_STATUS_NOT_FOUND : room >= 0 ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_FORBIDDEN, refusal, 0); return; }
    WrtcConnectionConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.callback = on_event;
    cfg.user = p;
    cfg.loopback = 1;
    /* a subscriber receives at the publisher's rate: start high, so the queue does not hold the media */
    if (!publishes) { cfg.rate_initial = 2500000u; cfg.rate_max = 20000000u; }
    WrtcConnection* c = wrtc_connection_create(G.m, &cfg);
    int rc = c ? WRTC_OK : WRTC_ERROR_MEMORY;
    WrtcSdpDirection dir = publishes ? WRTC_SDP_RECVONLY : WRTC_SDP_SENDONLY;
    int tv = -1, ta = -1;
    if (c) { tv = add_track(c, WRTC_SDP_VIDEO, dir, p->publisher, "video"); if (tv < 0) rc = tv; }
    if (c && rc == WRTC_OK) { ta = add_track(c, WRTC_SDP_AUDIO, dir, p->publisher, "audio"); if (ta < 0) rc = ta; }
    thread_mutex_lock_inline(&G.lock);
    p->c = c;
    p->track_v = tv;
    p->track_a = ta;
    if (rc != WRTC_OK) p->close = 1;
    p->in_use--;
    thread_mutex_unlock_inline(&G.lock);
    if (rc != WRTC_OK) { fail(message, HTTP_STATUS_INTERNAL_ERROR, "could not create the connection", rc); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_int(root, "id", id);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_moderate(Message* message)
{
    char name[64], part[64], action[32], reason[128];
    read_param(message, "room", name, sizeof name);
    read_param(message, "participant", part, sizeof part);
    read_param(message, "action", action, sizeof action);
    read_param(message, "reason", reason, sizeof reason);
    int closed = 0;
    RtvRoomResult r = rtv_rooms_moderate(name, part, action, reason, &closed);
    if (r == RTV_ROOM_BAD_ARGUMENT) { fail(message, HTTP_STATUS_BAD_REQUEST, "room=&participant=&action=", 0); return; }
    if (r == RTV_ROOM_UNKNOWN_ACTION) { fail(message, HTTP_STATUS_BAD_REQUEST, "unknown action", 0); return; }
    if (r == RTV_ROOM_UNKNOWN) { fail(message, HTTP_STATUS_NOT_FOUND, "unknown room", 0); return; }
    if (r != RTV_ROOM_OK) { fail(message, HTTP_STATUS_CONFLICT, "moderation refused (unknown participant or wrong state)", 0); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    if (!strcmp(action, "kick")) yb_int(root, "connectionsClosed", closed);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_leave(Message* message)
{
    char name[64], part[64];
    read_param(message, "room", name, sizeof name);
    read_param(message, "participant", part, sizeof part);
    int closed = 0;
    RtvRoomResult r = rtv_rooms_leave(name, part, &closed);
    if (r == RTV_ROOM_BAD_ARGUMENT) { fail(message, HTTP_STATUS_BAD_REQUEST, "room=&participant=", 0); return; }
    if (r != RTV_ROOM_OK) { fail(message, HTTP_STATUS_NOT_FOUND, "unknown room", 0); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_int(root, "connectionsClosed", closed);
    respond(message, root, HTTP_STATUS_OK);
}

/* Takes the connection for a library call (in_use++); give it back with release_peer(). */
static Peer* take_peer(int id)
{
    Peer* r = NULL;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < ROOMS_MAX_PEERS && !r; i++)
        if (G.p[i].used && !G.p[i].close && G.p[i].id == id && G.p[i].c) { r = &G.p[i]; r->in_use++; }
    thread_mutex_unlock_inline(&G.lock);
    return r;
}

static void release_peer(Peer* p)
{
    thread_mutex_lock_inline(&G.lock);
    p->in_use--;
    thread_mutex_unlock_inline(&G.lock);
}

static void route_offer(Message* message, Peer* p)
{
    char* buf = (char*)malloc(ROOMS_SDP_CAP);
    if (!buf) { fail(message, HTTP_STATUS_INTERNAL_ERROR, "memory", 0); return; }
    int t = 0;
    int rc = wrtc_connection_remote_offer(p->c, message->Content.Content, (size_t)message->Content.Length);
    if (rc == WRTC_OK) t = wrtc_connection_answer(p->c, buf, ROOMS_SDP_CAP);
    if (rc != WRTC_OK || t <= 0) { free(buf); fail(message, HTTP_STATUS_BAD_REQUEST, "offer refused", rc != WRTC_OK ? rc : t); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_str(root, "sdp", buf);
    free(buf);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_candidate(Message* message, Peer* p)
{
    char line[600];
    size_t n = message->Content.Length < (int)sizeof line - 1 ? (size_t)message->Content.Length : sizeof line - 1;
    memcpy(line, message->Content.Content ? message->Content.Content : "", n);
    line[n] = 0;
    while (n && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' ')) line[--n] = 0;
    int rc = wrtc_connection_remote_candidate(p->c, n ? line : NULL);
    Element* root = yb_root_object();
    yb_bool(root, "ok", rc == WRTC_OK || rc == WRTC_ERROR_SUPPORT);
    if (rc != WRTC_OK) yb_str(root, "code", (char*)wrtc_error_text(rc));
    respond(message, root, rc == WRTC_OK || rc == WRTC_ERROR_SUPPORT ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST);
}

static void route_candidates(Message* message, Peer* p)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    Element* arr = yb_array(root, "candidates");
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < p->n_cands; i++) yb_array_str(arr, p->cands[i]);
    yb_bool(root, "end", p->cands_end);
    thread_mutex_unlock_inline(&G.lock);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_connection_state(Message* message, Peer* p)
{
    WrtcConnectionStats st;
    int has = wrtc_connection_stats(p->c, &st) == WRTC_OK;
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    thread_mutex_lock_inline(&G.lock);
    yb_str(root, "state", (char*)wrtc_connection_state_text((WrtcConnectionState)p->state));
    yb_bool(root, "registered", p->registered);
    yb_bool(root, "refused", p->refused);
    yb_int(root, "plis", p->plis);
    thread_mutex_unlock_inline(&G.lock);
    if (has)
    {
        Element* arr = yb_array(root, "tracks");
        for (int i = 0; i < st.n_tracks && i < 8; i++)
        {
            const WrtcTrackStats* t = &st.tracks[i];
            Element* o = yb_array_object(arr);
            yb_str(o, "codec", (char*)t->codec);
            yb_int(o, "framesSent", t->frames_sent);
            yb_int(o, "framesReceived", t->frames_received);
            yb_int(o, "lost", t->lost_count);
            yb_int(o, "plisReceived", t->plis_received);
            yb_int(o, "plisSent", t->plis_sent);
        }
    }
    respond(message, root, HTTP_STATUS_OK);
}

static void route_overview(Message* message)
{
    const WrtcCounter* alive = wrtc_counter_find("WrtcConnection");
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_int(root, "liveConnections", alive ? (int)wrtc_counter_live(alive) : 0);
    thread_mutex_lock_inline(&G.lock);
    int peers = 0;
    for (int i = 0; i < ROOMS_MAX_PEERS; i++) peers += G.p[i].used;
    yb_int(root, "connections", peers);
    Element* arr = yb_array(root, "rooms");
    for (int i = 0; i < ROOMS_MAX; i++)
    {
        Room* s = &G.rooms[i];
        if (!s->used) continue;
        Element* o = yb_array_object(arr);
        yb_str(o, "name", s->name);
        Element* ps = yb_array(o, "participants");
        for (uint32_t k = 0; k < ADMISSION_MAX_WAITING_PARTICIPANTS; k++)
        {
            const ParticipantModerationState* m = &s->mod.Participants[k];
            if (!m->ParticipantId[0]) continue;
            Element* x = yb_array_object(ps);
            yb_str(x, "id", (char*)m->ParticipantId);
            yb_str(x, "admission", (char*)rtv_admission_text(m->Status));
            yb_str(x, "role", (char*)rtv_role_text(m->CurrentRole));
            yb_bool(x, "inRoom", video_room_find_participant(&s->room, m->ParticipantId) != NULL);
            yb_bool(x, "videoMuted", m->VideoMuted);
            yb_bool(x, "audioMuted", m->AudioMuted);
        }
        Element* pubs = yb_array(o, "publications");
        for (int k = 0; k < SFU_MAX_PUBLICATIONS; k++)
        {
            const SfuPublication* p = &s->rt.Pub[k];
            if (!p->Active) continue;
            Element* x = yb_array_object(pubs);
            yb_str(x, "participant", (char*)p->Participant);
            yb_int(x, "videoReceived", p->Received[0]);
            yb_int(x, "audioReceived", p->Received[1]);
            yb_int(x, "videoBlocked", p->Blocked[0]);
            yb_int(x, "audioBlocked", p->Blocked[1]);
            yb_int(x, "keyframeRequests", p->KeyframeRequests);
            yb_int(x, "requestsHeld", p->KeyframeRequestsHeld);
        }
        Element* subs = yb_array(o, "subscriptions");
        for (int k = 0; k < SFU_MAX_SUBSCRIPTIONS; k++)
        {
            const SfuSubscription* a = &s->rt.Sub[k];
            if (!a->Active) continue;
            Element* x = yb_array_object(subs);
            yb_str(x, "subscriber", (char*)a->Subscriber);
            yb_str(x, "publisher", (char*)a->Publisher);
            yb_int(x, "videoSent", a->Sent[0]);
            yb_int(x, "audioSent", a->Sent[1]);
            yb_int(x, "videoFailures", a->Failures[0]);
            yb_int(x, "audioFailures", a->Failures[1]);
            yb_int(x, "beforeKeyframe", a->BeforeKeyframe);
            yb_int(x, "videoBlocked", a->Blocked[0]);
            yb_int(x, "audioBlocked", a->Blocked[1]);
        }
        yb_int(o, "kicked", s->mod.TotalKicked);
    }
    thread_mutex_unlock_inline(&G.lock);
    respond(message, root, HTTP_STATUS_OK);
}

Element* rtv_rooms_route(Message* message)
{
    if (!message) return 0;
    if (!G.ready) { fail(message, HTTP_STATUS_SERVICE_UNAVAILABLE, "rooms are off", 0); return 0; }
    int base = -1;
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 5 && memcmp(s->Content, "rooms", 5) == 0) { base = i; break; }
    }
    char action[32], ids[16];
    route_part(message, base + 1, action, sizeof action);
    route_part(message, base + 2, ids, sizeof ids);
    if (base < 0 || !action[0]) { fail(message, HTTP_STATUS_BAD_REQUEST, "invalid route", 0); return 0; }
    if (!strcmp(action, "create")) { route_create(message); return 0; }
    if (!strcmp(action, "join")) { route_join(message); return 0; }
    if (!strcmp(action, "connection")) { route_connection(message); return 0; }
    if (!strcmp(action, "moderate")) { route_moderate(message); return 0; }
    if (!strcmp(action, "leave")) { route_leave(message); return 0; }
    if (!strcmp(action, "state") && !ids[0]) { route_overview(message); return 0; }
    int id = atoi(ids);
    Peer* p = id > 0 ? take_peer(id) : NULL;
    if (!p) { fail(message, HTTP_STATUS_NOT_FOUND, "unknown connection", 0); return 0; }
    if (!strcmp(action, "offer")) route_offer(message, p);
    else if (!strcmp(action, "candidate")) route_candidate(message, p);
    else if (!strcmp(action, "candidates")) route_candidates(message, p);
    else if (!strcmp(action, "state")) route_connection_state(message, p);
    else if (!strcmp(action, "close"))
    {
        thread_mutex_lock_inline(&G.lock);
        p->close = 1;
        thread_mutex_unlock_inline(&G.lock);
        ok(message);
    }
    else fail(message, HTTP_STATUS_BAD_REQUEST, "unknown action", 0);
    release_peer(p);
    return 0;
}
