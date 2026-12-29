//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  direct_controller (WebRtc step 6.9): the server role of the direct session inside the appserver.
//
//  - The direct session server and engine run on a thread of their own (the callbacks run on it,
//    inside wrtc_engine_events); the HTTP route only reads the state, under the lock.
//  - The source of a session (Feed) is a stream of the media link: a file or a camera is read,
//    decoded and encoded in the media process; here only its frames are sent, at the time they
//    arrive. If that process falls, the connection stays and the video goes on when it is back
//    (docs/plano-isolamento-midia.html, step 6.2).
//  - Library video (<library>/<id>/source.mp4): its H.264 as it is, B frames too. Sent in decoding
//    order, with the RTP timestamp of the PTS; at the end of the file it starts over with the
//    timeline continuing. The "open <id>" command on the control channel switches the session video.
//  - Application object, one per frame, at the frame's instant: {"q":n,"c":"CRC32c of the NALs","pts":us}.
//    The app checks the integrity of each frame and the object x frame match (direct_client).
//  - Audio: not sent.
//  - Keyframe request: the file cannot produce one; the file's next IDR solves it. A camera's
//    encoder does.
//  - Camera: the source "camera" (default of new sessions, set by rtv_direct_set_source, or the
//    "open camera" command). The rate the session estimates becomes the encoder bitrate. Closing the
//    session (or switching to a file) releases the camera.

#include "direct_controller.h"
#include "appserver_log.h"
#include "appserver_ai.h"
#include "direct/wrtc_direct.h"
#include "media/wrtc_format.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_time.h"
#include "base/wrtc_udp.h"
#include "media_codec.h"
#include "video_tuning.h"
#include "../../ipc/media_link.h"
#include "xplatbase.h"
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#define MAX_SESSIONS 64
#define MAX_NALS     256

#define OPEN_MS      15000               /* a source to open */
#define CLOSE_MS     8000                /* and to close */

/* What a session sends. Its thread opens the source and closes it; the frames come on the media
 * link's thread. The gate is held while something is sent on the session. */
typedef struct Feed
{
    struct Feed*      next, * after;     /* next: in G.retired */
    WrtcDirect*       d;
    int               fv, fo, camera, announce, paused, muted;
    char              name[400], res[440];   /* id of the video or camera device; its name in the log and for the AI */
    char              tag[24];           /* the session in the log */
    RtvVideoConfig    tune;
    xmutex_t          gate;
    Thread*           thr;
    MediaStream*      media;             /* valid from 'opened' until 'stop' */
    volatile int      stop, opened, failed, lost, done, wants_key;
    volatile uint32_t rate;
    int               w, h, fps;
    volatile long long frames, bytes, failures, loops;
    volatile int      reopens, software, recoveries;
    uint32_t          num;
    int64_t           shift, line_end;   /* file: time of the objects */
    uint64_t          ai_number;
} Feed;

typedef struct Session
{
    WrtcDirect*  d;
    int          close, fv, fo;
    char         video[64];
    Feed*        feed, * next;       /* next: the file asked for, being opened while the other plays */
    uint32_t     num;
    int64_t      line_end;
    long long    frames, bytes, failures, loops;     /* of the feeds that are over */
    char         switch_to[480];
    char         tag[24];            /* "direct-<n>": the session in the log (9.4) */
} Session;

static struct
{
    WrtcEngine*          m;
    WrtcDirectServer* srv;
    Thread*             thr;
    volatile int        stop;
    xmutex_t            lock;
    Session             s[MAX_SESSIONS];
    int                 n, port, tls, ready;
    Feed*               retired;                 /* muted, closing */
    MediaLink*          link;
    int                 own_link;
    char                root[600], video[64];
    int                 use_camera;              /* default source of new sessions: 1 = camera */
    char                camera[400];             /* camera device ("" = the first) */
    unsigned            seq;                     /* session numbers for the log */
    int                 accel;                   /* MediaAccel of the camera encoder */
    RtvVideoConfig      limits, tune;            /* the server's live settings, and what new camera sessions use */
} G;

/* ------------------------------------------------------------------ source */

static int valid_id(const char* id)
{
    if (!id || !id[0] || strlen(id) >= 64) return 0;
    for (const char* p = id; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-')) return 0;
    return 1;
}

/* ------------------------------------------------------------------ feed: the source of a session */

static void feed_say(Feed* f, const char* text)
{
    thread_mutex_lock_inline(&f->gate);
    if (!f->muted) wrtc_direct_message(f->d, text, strlen(text));
    thread_mutex_unlock_inline(&f->gate);
}

static uint32_t crc_nals(const uint8_t* q, size_t n)
{
    WrtcUnit u[MAX_NALS];
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, MAX_NALS);
    uint32_t crc = 0;
    for (int i = 0; i < k; i++) crc = wrtc_crc32c(crc, q + u[i].pos, u[i].n);
    return crc;
}

/* A frame at its time. Runs on the thread that brings the media messages; the gate keeps the direct
 * session alive meanwhile, and after feed_mute nothing else is sent on it. */
static void feed_video(void* user, const MediaVideoHead* h, const uint8_t* data, uint32_t n)
{
    Feed* f = (Feed*)user;
    thread_mutex_lock_inline(&f->gate);
    if (!f->muted)
    {
        uint64_t capture = (uint64_t)h->CaptureUs;
        int64_t pts = f->camera ? h->CaptureUs : h->PtsUs + f->shift;
        if (wrtc_direct_send_frame(f->d, f->fv, data, n, WRTC_INPUT_ANNEX_B, capture) == WRTC_OK) { f->frames++; f->bytes += n; }
        else f->failures++;
        if (f->fo >= 0)
        {
            /* the frame object; 11.2: with the newest AI result for this source, when there is one */
            char t[2200], ai[1900];
            int m = snprintf(t, sizeof t, "{\"q\":%u,\"c\":\"%08X\",\"pts\":%lld", f->num, crc_nals(data, n), (long long)pts);
            uint64_t an = 0;
            int64_t acap = 0;
            if (f->camera && ai_result_newest(f->res, &an, &acap, ai, sizeof ai) > 0)
                m += snprintf(t + m, sizeof t - (size_t)m, ",\"ai\":{\"frame\":%llu,\"capture\":%lld,\"result\":%s}", (unsigned long long)an, (long long)acap, ai);
            if (m < (int)sizeof t - 1) { t[m++] = '}'; t[m] = 0; }
            if (m < (int)sizeof t && wrtc_direct_send_object(f->d, f->fo, WRTC_OBJECT_JSON, capture, t, (size_t)m) != WRTC_OK) f->failures++;
        }
        f->num++;
        f->loops = h->Epoch;
        /* the end of the line is the largest PTS: with B frames the last one sent is before it */
        if (pts + 33333 > f->line_end) f->line_end = pts + 33333;
    }
    thread_mutex_unlock_inline(&f->gate);
}

/* 11.1: the decoded frame to whoever analyses it (bounded queue, dropped when slow) */
static void feed_image(void* user, const MediaImageHead* h, const uint8_t* p, uint32_t n)
{
    Feed* f = (Feed*)user;
    size_t ny = (size_t)h->Width * h->Height;
    if (n < ny * 3 / 2) return;
    ai_offer_i420(f->res, ++f->ai_number, h->CaptureUs, h->Width, h->Height, p, h->Width, p + ny, h->Width / 2, p + ny + ny / 4, h->Width / 2);
}

static void feed_state(void* user, MediaLinkState state, const char* why)
{
    Feed* f = (Feed*)user;
    if (state == MEDIA_LINK_DOWN) app_log(APPLOG_WARN, "direct", f->tag, f->res, "%s: the video stops until it is back; the connection stays", why);
    if (state == MEDIA_LINK_BACK) { f->recoveries++; app_log(APPLOG_INFO, "direct", f->tag, f->res, "the video is back on the same connection"); }
    if (state == MEDIA_LINK_LOST) f->lost = 1;
}

static MediaStream* feed_open(Feed* f, MediaOpened* o)
{
    MediaSourceParams p;
    MediaStreamEvents ev;
    memset(&p, 0, sizeof p);
    memset(&ev, 0, sizeof ev);
    ev.OnVideo = feed_video;
    ev.OnImage = feed_image;
    ev.OnState = feed_state;
    ev.User = f;
    snprintf(p.Tag, sizeof p.Tag, "%s", f->tag);
    if (f->camera)
    {
        p.Camera = 1;
        snprintf(p.Device, sizeof p.Device, "%s", f->name);
        p.Width = f->tune.Width; p.Height = f->tune.Height; p.Fps = f->tune.Fps;
        p.BitrateMin = f->tune.BitrateMin; p.BitrateStart = f->tune.BitrateStart; p.BitrateMax = f->tune.BitrateMax;
        p.KeyframeSeconds = f->tune.KeyframeSeconds > 0 ? f->tune.KeyframeSeconds : 2;
        p.ForwardH264 = f->tune.ForwardH264;
        p.NetworkBps = f->rate;
        p.Accel = G.accel;
    }
    else
    {
        snprintf(p.Path, sizeof p.Path, "%s/%s/source.mp4", G.root, f->name);
        p.Mode = MEDIA_SOURCE_COPY;
        p.Paused = f->paused;
    }
    return media_link_source_open(G.link, &p, &ev, o, OPEN_MS);
}

static void feed_free(Feed* f)
{
    if (f->thr) thread_join(&f->thr);
    thread_mutex_destroy_inline(&f->gate);
    free(f);
}

/* Opens the source, passes on what the session asks and closes it. Opening and closing may take
 * seconds: here they hold nobody. It never takes G.lock. */
static xthread_result_t WINAPI feed_worker(void* arg)
{
    Feed* f = (Feed*)arg;
    if (f->after) { feed_free(f->after); f->after = NULL; }        /* the session's previous camera, closing: it may be the same */
    MediaOpened o;
    MediaStream* media = NULL;
    memset(&o, 0, sizeof o);
    /* a camera just released by another session may still be busy */
    for (int t = 0; t < (f->camera ? 3 : 1) && !media && !f->stop; t++)
    {
        if (t)
        {
            app_log(APPLOG_WARN, "direct", f->tag, f->res, "the camera did not open; trying again (%d/3)", t + 1);
            for (int w = 0; w < 500 << t && !f->stop; w += 50) wrtc_sleep_ms(50);
        }
        if (!f->stop) media = feed_open(f, &o);
    }
    if (media)
    {
        f->w = o.Width; f->h = o.Height; f->fps = o.Fps;
        f->media = media;
        f->opened = 1;
        app_log(APPLOG_INFO, "direct", f->tag, f->res, "%s open %dx%d@%d", f->camera ? "camera" : "video", f->w, f->h, f->fps);
        if (f->camera && f->announce)
        {
            char msg[96];
            snprintf(msg, sizeof msg, "opened camera %dx%d@%d", f->w, f->h, f->fps);
            feed_say(f, msg);
        }
    }
    else if (!f->stop)
    {
        app_log(APPLOG_ERROR, "direct", f->tag, f->res, "the source did not open: %s", o.Error);
        if (f->camera) feed_say(f, "could not open camera");
        f->failed = 1;
    }
    uint32_t rate = 0;
    int images = 0;
    while (media && !f->stop)
    {
        wrtc_sleep_ms(10);
        if (!f->camera) { if (f->lost && !f->failed) { feed_say(f, "video lost"); f->failed = 1; } }
        else
        {
            if (f->wants_key) { f->wants_key = 0; media_link_keyframe(media); }
            if (f->rate != rate) { rate = f->rate; media_link_rate(media, rate); }
            int want = ai_wants(f->res) ? f->fps : 0;
            if (want != images) { images = want; media_link_images(media, want); }
            if (f->lost && !f->failed) { feed_say(f, "camera lost"); f->failed = 1; }
        }
        MediaSourceStatus st;
        media_link_source_status(media, &st);
        if (st.State == MEDIA_SRC_FAILED) f->lost = 1;
        f->reopens = st.Reopens;
        f->software = st.Software;
    }
    if (media)
    {
        int closed = media_link_close(media, NULL, CLOSE_MS);
        app_log(f->failed || !closed ? APPLOG_WARN : APPLOG_INFO, "direct", f->tag, f->res, "%s closed%s: %lld frames, %lld failures, %d reopening(s), %d recover(ies)%s",
                f->camera ? "camera" : "video", closed ? "" : " (no answer from the media process)", (long long)f->frames, (long long)f->failures,
                f->reopens, f->recoveries, f->software ? ", software encoder" : "");
    }
    f->done = 1;
    return 0;
}

/* With G.lock. name = library id, or camera device ("" = the first). paused = a file that waits to take
 * the place of another. after = a feed already muted, waited for first (and then freed). */
static Feed* feed_start(Session* s, int camera, const char* name, int announce, int paused, Feed* after)
{
    Feed* f = (Feed*)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->d = s->d; f->fv = s->fv; f->fo = s->fo; f->num = s->num;
    f->camera = camera; f->announce = announce; f->paused = paused; f->after = after;
    f->tune = G.tune;
    snprintf(f->tag, sizeof f->tag, "%s", s->tag);
    snprintf(f->name, sizeof f->name, "%s", name ? name : "");
    snprintf(f->res, sizeof f->res, "%s%s", camera ? "camera:" : "", f->name);
    thread_mutex_init_inline(&f->gate);
    int st = 0;
    f->thr = thread_create(feed_worker, f, &st);
    if (f->thr) return f;
    app_log(APPLOG_ERROR, "direct", s->tag, f->res, "could not create the source thread");
    f->after = NULL;
    feed_free(f);
    return NULL;
}

/* From here on it sends nothing on the session, and its source closes by itself. */
static void feed_mute(Feed* f)
{
    thread_mutex_lock_inline(&f->gate);
    f->muted = 1;
    thread_mutex_unlock_inline(&f->gate);
    f->stop = 1;
}

static void retire(Feed* f) { f->next = G.retired; G.retired = f; }

/* With G.lock: the session's feed stops and its counters stay in the session. Whoever calls keeps it
 * (retire, or 'after' of another). */
static Feed* session_silence(Session* s)
{
    Feed* f = s->feed;
    if (!f) return NULL;
    feed_mute(f);
    s->frames += f->frames; s->bytes += f->bytes; s->failures += f->failures; s->loops += f->loops;
    s->num = f->num;
    s->line_end = f->camera ? 0 : f->line_end;
    s->feed = NULL;
    return f;
}

static void drop_next(Session* s)
{
    if (!s->next) return;
    feed_mute(s->next);
    retire(s->next);
    s->next = NULL;
}

static int cam_start(Session* s, const char* device, int announce)
{
    drop_next(s);
    Feed* old = session_silence(s);
    s->feed = feed_start(s, 1, device, announce, 0, old);
    if (!s->feed) { if (old) retire(old); return 0; }
    snprintf(s->video, sizeof s->video, "camera");
    return 1;
}

/* The video that was asked for is open: it takes the place of what was playing. */
static void next_in(Session* s)
{
    Feed* f = s->next, * old = session_silence(s);
    if (old) retire(old);
    s->next = NULL;
    f->num = s->num;
    f->shift = s->line_end;           /* the timeline of the objects continues */
    s->feed = f;
    snprintf(s->video, sizeof s->video, "%s", f->name);
    media_link_play(f->media);
}

static void reap(int all)
{
    for (Feed** p = &G.retired; *p; )
    {
        Feed* f = *p;
        if (!all && !f->done) { p = &f->next; continue; }
        *p = f->next;
        feed_free(f);
    }
}

/* ------------------------------------------------------------------ events and thread */

static Session* find_session(WrtcDirect* d)
{
    for (int i = 0; i < G.n; i++) if (G.s[i].d == d) return &G.s[i];
    return NULL;
}

static void on_event(WrtcDirect* d, const WrtcDirectEvent* e, void* u)
{
    (void)u;
    thread_mutex_lock_inline(&G.lock);
    Session* s = find_session(d);
    switch (e->type)
    {
        case WRTC_DIRECT_EV_SESSION_NEW:
            if (G.n == MAX_SESSIONS) { thread_mutex_unlock_inline(&G.lock); wrtc_direct_close(d); return; }
            s = &G.s[G.n++];
            memset(s, 0, sizeof *s);
            s->d = d;
            s->fv = s->fo = -1;
            snprintf(s->tag, sizeof s->tag, "direct-%u", ++G.seq);
            app_log_session_begin("direct", s->tag);
            app_log(APPLOG_INFO, "direct", s->tag, NULL, "session opened");
            break;
        case WRTC_DIRECT_EV_FLOWS:
            if (!s) break;
            s->fv = wrtc_direct_my_flow(d, 0);
            s->fo = wrtc_direct_my_flow(d, 1);
            if (s->fv < 0) s->close = 1;
            else if (G.use_camera) { if (!cam_start(s, G.camera, 0)) s->close = 1; }
            else if (G.video[0])
            {
                snprintf(s->video, sizeof s->video, "%s", G.video);
                s->feed = feed_start(s, 0, G.video, 0, 0, NULL);
                if (!s->feed) s->close = 1;
            }
            else
            {
                static const char NO[] = "no source: choose a video or the camera on the server";
                wrtc_direct_message(d, NO, sizeof NO - 1);
                app_log(APPLOG_WARN, "direct", s->tag, NULL, "%s", NO);
                s->close = 1;
            }
            break;
        case WRTC_DIRECT_EV_MESSAGE:
            /* "open <id>": switches the session video (applied on the thread, outside the callback) */
            if (s && e->n > 5 && e->n < sizeof s->switch_to && !memcmp(e->data, "open ", 5)) snprintf(s->switch_to, sizeof s->switch_to, "%.*s", (int)e->n - 5, (const char*)e->data + 5);
            break;
        case WRTC_DIRECT_EV_STATE:
            if (s && (e->state == WRTC_DIRECT_CLOSED || e->state == WRTC_DIRECT_FAILED)) s->close = 1;
            break;
        case WRTC_DIRECT_EV_REQUEST_KEYFRAME:
            if (s && s->feed) s->feed->wants_key = 1;
            break;
        case WRTC_DIRECT_EV_RATE:
            if (s && s->feed) s->feed->rate = e->rate_bps;
            break;
        default: break;
    }
    thread_mutex_unlock_inline(&G.lock);
}

static void close_session(Session* s)
{
    int had_cam = s->feed && s->feed->camera;
    drop_next(s);
    Feed* f = session_silence(s);     /* before the session: the feed sends on it */
    if (f) retire(f);
    wrtc_direct_close(s->d);
    char note[160];
    snprintf(note, sizeof note, "%s%s; %lld frames, %lld failures", had_cam ? "camera closing, " : "", s->video[0] ? s->video : "no source",
             s->frames, s->failures);
    AppLogBalance left = { 0, 0, 0, note };
    app_log_session_end("direct", s->tag, &left);
}

static void tell_open(Session* s, const char* id, int ok)
{
    char r[96];
    int m = snprintf(r, sizeof r, ok ? "opened %s" : "could not open %s", id);
    wrtc_direct_message(s->d, r, m < (int)sizeof r ? (size_t)m : sizeof r - 1);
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
        thread_mutex_lock_inline(&G.lock);
        reap(0);
        for (int i = 0; i < G.n; i++)
        {
            Session* s = &G.s[i];
            if (s->close)
            {
                close_session(s);
                G.s[i--] = G.s[--G.n];
                continue;
            }
            if (s->switch_to[0])
            {
                char id[480];
                snprintf(id, sizeof id, "%s", s->switch_to);
                s->switch_to[0] = 0;
                if (!strncmp(id, "camera", 6) && (!id[6] || id[6] == ' '))
                {
                    /* "open camera [<device>]": the thread answers once the camera opens */
                    if (!cam_start(s, id[6] ? id + 7 : G.camera, 1)) wrtc_direct_message(s->d, "could not open camera", 21);
                }
                else
                {
                    /* what is playing goes on until the other one is open */
                    drop_next(s);
                    s->next = valid_id(id) ? feed_start(s, 0, id, 0, 1, NULL) : NULL;
                    if (!s->next) tell_open(s, id, 0);
                }
            }
            if (s->next && s->next->failed) { tell_open(s, s->next->name, 0); drop_next(s); }
            if (s->next && s->next->opened) { next_in(s); tell_open(s, s->video, 1); }
            if (s->feed && s->feed->failed) s->close = 1;   /* did not open, or lost: closes on the next turn */
        }
        thread_mutex_unlock_inline(&G.lock);
    }
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < G.n; i++) close_session(&G.s[i]);
    G.n = 0;
    thread_mutex_unlock_inline(&G.lock);
    reap(1);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ start, stop and route */

static int first_video(char* id, size_t cap)
{
#ifdef _WIN32
    char pattern[700];
    snprintf(pattern, sizeof pattern, "%s\\*", G.root);
    WIN32_FIND_DATAA f;
    HANDLE h = FindFirstFileA(pattern, &f);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    do
    {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || f.cFileName[0] == '.' || !valid_id(f.cFileName)) continue;
        char c[800];
        snprintf(c, sizeof c, "%s\\%s\\source.mp4", G.root, f.cFileName);
        if (GetFileAttributesA(c) != INVALID_FILE_ATTRIBUTES) { snprintf(id, cap, "%s", f.cFileName); found = 1; }
    } while (!found && FindNextFileA(h, &f));
    FindClose(h);
    return found;
#else
    DIR* dir = opendir(G.root);
    if (!dir) return 0;
    int found = 0;
    struct dirent* e;
    while (!found && (e = readdir(dir)) != NULL)
    {
        if (e->d_name[0] == '.' || !valid_id(e->d_name)) continue;
        char c[800];
        struct stat st;
        snprintf(c, sizeof c, "%s/%s/source.mp4", G.root, e->d_name);
        if (stat(c, &st) == 0 && S_ISREG(st.st_mode)) { snprintf(id, cap, "%s", e->d_name); found = 1; }
    }
    closedir(dir);
    return found;
#endif
}

static void drop_link(void)
{
    if (G.own_link) media_link_destroy(G.link);
    G.link = NULL;
    G.own_link = 0;
}

int rtv_direct_start(const char* library_root, int port, int tls, const char* video, const char* acceleration, const RtvVideoConfig* tuning)
{
    if (G.ready) return 1;
    memset(&G, 0, sizeof G);
    thread_mutex_init_inline(&G.lock);
    snprintf(G.root, sizeof G.root, "%s", library_root ? library_root : ".");
    G.port = port > 0 ? port : 5440;
    G.tls = tls;
    G.accel = acceleration && !strcmp(acceleration, "sw") ? MEDIA_ACCEL_SOFTWARE
            : acceleration && !strcmp(acceleration, "hw") ? MEDIA_ACCEL_HARDWARE : MEDIA_ACCEL_AUTO;
    if (tuning) G.limits = G.tune = *tuning;
    if (video && video[0]) snprintf(G.video, sizeof G.video, "%s", video);
    else if (!first_video(G.video, sizeof G.video)) { G.video[0] = 0; app_log(APPLOG_INFO, "direct", NULL, NULL, "no video with source.mp4 in %s yet (camera or a later video)\n", G.root); }
    G.link = media_link_server();
    if (!G.link) { G.link = media_link_create(NULL); G.own_link = 1; }
    wrtc_network_init();
    G.m = wrtc_engine_create(NULL);
    static const WrtcDirectRequest SENDS[2] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    WrtcDirectConfig c;
    memset(&c, 0, sizeof c);
    c.callback = on_event;
    c.fec = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    c.do_send = SENDS;
    c.n_send = 2;
    c.rate_initial = 4000000u;                                /* library video: 1080p at 2-5 Mbit/s, not re-encoded */
    c.rate_max = 20000000u;
    WrtcAddress e;
    memset(&e, 0, sizeof e);
    e.family = 4;
    e.port = (uint16_t)G.port;
    G.srv = G.m ? wrtc_direct_server_create(G.m, &e, tls, &c) : NULL;
    if (!G.srv) { app_log(APPLOG_WARN, "direct", NULL, NULL, "could not listen on port %d\n", G.port); if (G.m) wrtc_engine_destroy(G.m); G.m = NULL; drop_link(); thread_mutex_destroy_inline(&G.lock); return 0; }
    int st = 0;
    G.thr = thread_create(loop, NULL, &st);
    if (!G.thr) { wrtc_direct_server_close(G.srv); wrtc_engine_destroy(G.m); drop_link(); thread_mutex_destroy_inline(&G.lock); return 0; }
    G.ready = 1;
    app_log(APPLOG_INFO, "direct", NULL, NULL, "direct session on port %d (%s), default video %s\n", G.port, tls ? "TLS 1.3" : "plain TCP", G.video[0] ? G.video : "(none)");
    if (tls) app_log(APPLOG_INFO, "direct", NULL, NULL, "fingerprint: %s\n", wrtc_direct_server_fingerprint(G.srv));
    fflush(stdout);
    return 1;
}

void rtv_direct_stop(void)
{
    if (!G.ready) return;
    G.stop = 1;
    wrtc_engine_wake(G.m);
    thread_join(&G.thr);
    wrtc_direct_server_close(G.srv);
    wrtc_engine_destroy(G.m);
    drop_link();
    thread_mutex_destroy_inline(&G.lock);
    G.ready = 0;
}

int rtv_direct_set_source(int camera, const char* id)
{
    if (!G.ready) return 0;
    thread_mutex_lock_inline(&G.lock);
    int ok = 1;
    if (camera) { G.use_camera = 1; snprintf(G.camera, sizeof G.camera, "%s", id ? id : ""); }
    else if (id && valid_id(id)) { G.use_camera = 0; snprintf(G.video, sizeof G.video, "%s", id); }
    else ok = 0;
    thread_mutex_unlock_inline(&G.lock);
    return ok;
}

void rtv_direct_set_tuning(const RtvVideoConfig* request)
{
    if (!G.ready) return;
    thread_mutex_lock_inline(&G.lock);
    rtv_tuning_merge(&G.limits, request, &G.tune);
    thread_mutex_unlock_inline(&G.lock);
}

int rtv_direct_info(RtvDirectInfo* out)
{
    memset(out, 0, sizeof *out);
    out->active = G.ready;
    out->port = G.port;
    out->tls = G.tls;
    if (!G.ready) return 0;
    WrtcAddress ad[8];
    int na = wrtc_network_addresses(ad, 8, 0);
    for (int i = 0; i < na && out->n_addresses < 8; i++)
        if (ad[i].family == 4 && !(ad[i].ip[0] == 169 && ad[i].ip[1] == 254) && wrtc_address_ip_text(&ad[i], out->addresses[out->n_addresses], sizeof out->addresses[0]) == WRTC_OK) out->n_addresses++;
    snprintf(out->fingerprint, sizeof out->fingerprint, "%s", G.tls ? wrtc_direct_server_fingerprint(G.srv) : "");
    /* started with an empty library: the first video prepared later becomes the default source */
    char later[256];
    if (!G.use_camera && !G.video[0] && first_video(later, sizeof later) && rtv_direct_has_video(later))
    {
        thread_mutex_lock_inline(&G.lock);
        if (!G.use_camera && !G.video[0]) snprintf(G.video, sizeof G.video, "%s", later);
        thread_mutex_unlock_inline(&G.lock);
        app_log(APPLOG_INFO, "direct", NULL, NULL, "default video now %s (prepared after the start)", later);
    }
    thread_mutex_lock_inline(&G.lock);
    out->camera = G.use_camera;
    snprintf(out->video, sizeof out->video, "%s", G.video);
    snprintf(out->device, sizeof out->device, "%s", G.camera);
    out->sessions = G.n;
    for (int i = 0; i < G.n; i++) if (G.s[i].feed && G.s[i].feed->camera && G.s[i].feed->opened) out->camera_sessions++;
    thread_mutex_unlock_inline(&G.lock);
    return 1;
}

int rtv_direct_has_video(const char* id)
{
    if (!G.ready || !valid_id(id)) return 0;
    char path[700];
    snprintf(path, sizeof path, "%s/%s/source.mp4", G.root, id);
    MediaProbed* p = (MediaProbed*)calloc(1, sizeof *p);
    int ok = p && media_link_probe(G.link, path, 0, p) == MEDIA_PROBE_OK && !strcmp(p->Plan.VideoCodec, "h264");
    free(p);
    return ok;
}

static void respond(Message* message, Element* root, int status)
{
    StringX* s = yb_render(root);
    if (s) { message->Response = message_response_create_content(status, APPLICATION_JSON, s->Content, (int)s->Length); yb_free_render(s); }
    else message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    yb_free(root);
}

Element* rtv_direct_route(Message* message)
{
    if (!message) return 0;
    Element* root = yb_root_object();
    yb_bool(root, "active", G.ready);
    yb_int(root, "port", G.port);
    yb_bool(root, "tls", G.tls);
    yb_str(root, "fingerprint", G.ready && G.tls ? wrtc_direct_server_fingerprint(G.srv) : "");
    yb_str(root, "video", G.video);
    yb_str(root, "source", G.use_camera ? "camera" : "file");
    Element* arr = yb_array(root, "sessions");
    if (G.ready)
    {
        thread_mutex_lock_inline(&G.lock);
        for (int i = 0; i < G.n; i++)
        {
            Session* s = &G.s[i];
            WrtcDirectStats st;
            if (wrtc_direct_stats(s->d, &st) != WRTC_OK) continue;
            Element* it = yb_array_object(arr);
            yb_int(it, "id", st.id);
            yb_str(it, "state", wrtc_direct_state_text(st.state));
            yb_str(it, "video", s->video);
            yb_int(it, "frames", s->frames + (s->feed ? s->feed->frames : 0));
            yb_int(it, "bytes", s->bytes + (s->feed ? s->feed->bytes : 0));
            if (s->feed && s->feed->opened) { yb_int(it, "width", s->feed->w); yb_int(it, "height", s->feed->h); yb_int(it, "fps", s->feed->fps); yb_int(it, "mediaRecoveries", s->feed->recoveries); }
            yb_int(it, "loops", s->loops + (s->feed ? s->feed->loops : 0));
            yb_int(it, "failures", s->failures + (s->feed ? s->feed->failures : 0));
            yb_int(it, "rateBps", st.rate_bps);
            yb_int(it, "rttUs", st.rtt_us);
            yb_int(it, "refused", st.refused_count);
        }
        thread_mutex_unlock_inline(&G.lock);
    }
    respond(message, root, HTTP_STATUS_OK);
    return 0;
}
