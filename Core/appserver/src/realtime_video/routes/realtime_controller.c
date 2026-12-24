//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  realtime_controller: see the header.
//
//  Two sides (docs/plano-isolamento-midia.html, phase 3). Here: the session, its connection and what
//  goes over it. Everything that touches a file, a camera or a codec is asked of the MediaGateway
//  through media_link, and runs in the media process. When that process falls or gets stuck, the
//  connection stays: the source is opened again by media_link, the RTP goes on in the same stream (the
//  same SSRC and numbering; the timestamp comes from the capture instant, on a clock both processes
//  share) and the first new frame is a key frame. The browser sees a pause, not a new negotiation.
//
//  Threads: the HTTP routes call the connection directly (the library has one lock per connection);
//  its events arrive on the loop thread (wrtc_engine_events). The frames arrive on the thread of
//  media_link and are sent from it. The audio arrives before its time and waits here: one thread per
//  session sends it, so that nothing else delays it. The lock here protects the session table and the
//  counters and is never held during a library call. A session is only closed by the loop and when no
//  route is using it (in_use); the loop never waits for a device or a recording to close: it asks, goes
//  on with the other sessions, and frees the session when the answer comes.
//
//  Video (8.3): the library file (<root>/<id>/source.mp4) goes without re-encoding when a browser can
//  take it (H.264 without B frames: Chrome's WebRTC does not reorder); otherwise the session is live.
//  Keyframe request (PLI/FIR): the file cannot produce one; the next IDR solves it (and it is
//  counted). Rate: the file goes at its own rate, so the connection starts at 1.5 x the file's average
//  video rate (not at 1 Mbit/s growing 8%/s, which held the media in the queue). Over the data
//  channel, one object per frame sent: {"q":number,"ts":RTP timestamp,"c":"CRC32c of the
//  NALs","k":keyframe}, so the receiver can check that the frame arrived equal to the file.
//
//  Live (8.4): body "video=<id>&mode=live", or "camera=<device>" (empty = the first): decoded and
//  encoded to H.264 by the media process at the rate of congestion control (EV_RATE); or the camera's
//  own H.264 (RtvVideoConfig.ForwardH264). The periodic IDR is long (10 s): whoever lost a packet asks
//  and gets the keyframe right away, without waiting for the GOP.
//
//  Audio (8.6): a file with AAC gets an Opus audio track, on the session timeline, each packet with
//  its capture instant on the same clock as the video (the SR of each track carries the same NTP): the
//  browser synchronizes both. Camera: no audio (the video device has no microphone).
//
//  Metadata (8.8): a library video can have, next to source.mp4, subtitles.vtt (WebVTT) and
//  objects.txt (one box per instant; see core/file_metadata.h). Each frame says its position in
//  the file and the loop it belongs to (the epoch): the items up to it go to the 8.1 timeline
//  (video_datasync) and what matches the frame (half a frame of tolerance) goes over the channel with
//  its RTP timestamp: {"meta":1,"ts":..,"q":..,"e":epoch,"type":"box","x","y","w","h","label"} or
//  {"meta":1,...,"type":"subtitle","text","dur","end_ts"} (the subtitle lasts from ts to end_ts).
//  File (8.3) and live with a file (8.4).
//
//  Recording (8.5): body "record=<name>" (and "format=mp4|hls", "segment=<ms>"): the connection has
//  a receive-only video track (H.264) and what arrives goes, without re-encoding, to the
//  MediaGateway (frag_recording) in <root>/<name>/. MP4: at the end it becomes <root>/<name>/source.mp4,
//  a library video (it opens through 8.3). HLS: <root>/<name>/hls/master.m3u8; the server asks for a
//  keyframe (PLI) at each segment time, because the browser only sends one when asked. It closes when
//  the session closes; the result is in GET /api/realtime/state ("recordings").
//  If the media process falls, what was recorded until then is published and the recording goes on, on
//  the same connection, in <root>/<name>-parte-0002/ (with "part=<ms>", in the next part of the same
//  folder); "interruptions" and "files" of the recording tell. A resolution that changes in the middle
//  (the browser follows the network) also goes on in another <name>-parte-000N, with no frame lost.
//
//  Composition (8.9): "video=<a>&video2=<b>&mode=live" -- two library sources side by side (the screen
//  is twice the width of <a>, each source fits its half with its own aspect ratio), at the time of <a>.
//
//  Continuous recording (8.9): with "part=<ms>" (MP4), the recording is a sequence of MP4 files
//  (<root>/<name>/parte-0001/source.mp4, ...; partes.txt with each one's time): the server asks for a
//  keyframe at the end of each part and the switch happens on it, with no gap; a resolution that
//  changes in the middle opens a new part instead of stopping the recording.
//
//  Recording audio (8.6): the connection also has a receive-only Opus audio track; each packet goes
//  to frag_recording with its capture instant (the NTP from the browser's SR), and each video frame
//  states its own (frag_recording_clock) -- the MediaGateway puts the audio, as AAC, on the video
//  timeline. A browser without a microphone: the track has no packets and the recording comes out
//  video only, as before.

#include "realtime_controller.h"
#include "appserver_log.h"
#include "appserver_ai.h"
#include "connection/wrtc_connection.h"
#include "media/wrtc_format.h"
#include "base/wrtc_base.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_time.h"
#include "base/wrtc_udp.h"
#include "media_codec.h"
#include "../../ipc/media_link.h"
#include "../core/file_metadata.h"
#include "video_tuning.h"
#include "yason_build.h"
#include "gw_path.h"
#include "thread_handler.h"
#include "../../media/disk_guard.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#define RT_MAX_SESSIONS     16
#define RT_MAX_CANDS        32
#define RT_SDP_CAP          65536
#define RT_UNUSED_US        120000000ull   /* session created and never connected: closed after 2 min */
#define RT_MAX_NALS         256
#define RT_RATE_FRACTION    0.85           /* of what congestion control estimates, how much goes to video */
#define RT_MAX_RECORDED     16             /* results of the last closed recordings */
#define RT_META_QUEUE       256            /* metadata items on the timeline (8.8) */
#define RT_AUDIO_QUEUE      512            /* Opus packets ready, waiting for their time (8.6): 10 s */
#define RT_OPEN_MS          20000          /* for a source to open (a camera may take seconds) */
#define RT_LEAVE_US         15000000u      /* without a media process: for a source to close */

typedef struct Session
{
    int          used;
    int          id;
    WrtcConnection* c;
    int          in_use;          /* routes using the connection right now */
    int          close;
    int          state;           /* WrtcConnectionState of the last event */
    int          connected;
    int          channel, channel_open;
    long long    messages, echoes;
    int          n_cands, cands_end;
    char         cands[RT_MAX_CANDS][256];
    uint64_t     created_us;
    /* video: the source works on the other side of media_link. What follows is written before the
     * connection exists, or belongs to the thread of media_link; the counters, under the lock */
    MediaStream* media;
    MediaOpened  opened;
    int          track, sending, profile;
    char         video[64], video2[64];
    uint32_t     num;
    int          epoch;           /* loops of the file so far */
    long long    frames, keyframes, bytes, failures, plis, objects, forwarded, encoded;
    int          live, camera;
    char         camera_dev[400];   /* Windows symbolic link (device_enum: up to 320) */
    char         source_name[440];  /* for the AIs: "camera:<dev>" or "file:<id>" */
    int          w, h, fps;
    RtvVideoConfig tune;              /* effective live settings (video_tuning.h) */
    uint32_t     target_rate;         /* last EV_RATE (0 = none yet) */
    /* the media process fell or got stuck: the connection stays and the source comes back by itself */
    int          media_down, need_key;
    long long    media_recoveries;
    /* recording (8.5): the sink belongs to the loop thread (events, keyframe request, closing) */
    MediaStream* sink;
    int          sink_leaving, rec_wants_key, rec_lost, rec_down;
    int          rec_held;                                    /* continuations (rec_name-parte-000N) kept from the disk guard's limit */
    uint64_t     sink_left_at;
    int          track_rx, track_arx, rec_hls, rec_seg_ms;   /* track_arx: the incoming audio (8.6) */
    int          rec_part_ms;                                 /* 8.9: MP4 in parts */
    int          receive;                                     /* "receive=1": the browser's camera arrives, nothing is recorded */
    char         rec_name[64];
    int          rec_disk_closed;                             /* closed because the disk was nearly full */
    char         held[2][64];                                 /* library folders kept from the disk guard's limit */
    MediaSinkStatus rec_st;                                   /* once closed */
    long long    rec_requests, rec_failed_requests;
    /* audio (8.6): packets waiting for their time; sent by the thread athr. Under the lock */
    Thread*      athr;
    int          stop_audio, track_audio;
    struct { uint8_t d[1500]; int n; int64_t pts, capture; } aqueue[RT_AUDIO_QUEUE];
    int          a_head, a_n;
    long long    audio_sent, audio_failures, audio_dropped;
    int          audio_queue_max;                    /* largest queue occupancy (diagnostics) */
    int64_t      audio_delay_max;                    /* largest sending delay of a packet, us (diagnostics) */
    /* metadata (8.8): only the thread of media_link; the counters copied under the lock */
    VideoMetaFile         meta;
    VideoDataSyncManager* ds;
    vepoch_t              meta_epoch;
    long long             meta_boxes, meta_subtitles, meta_failures, meta_expired;
    /* log and recovery (groups 9, 10) */
    char                  tag[24];        /* "rt-<id>" in the log */
    int                   recovering;
    char                  recover_reason[200];
    uint64_t              ai_sent;        /* last AI result number sent on the channel (11.2) */
    long long             ai_results;
    int                   ai_on;          /* the images are being asked for */
    uint64_t              ai_number, ai_checked;
    /* closing (loop thread) */
    int                   closing;
    uint64_t              closing_since;
} Session;

typedef struct Recorded
{
    char                   name[64];
    int                    hls, published;
    long long              requests;
    long long              close_us;   /* frag_continuous_close (on the loop thread) */
    int                    part_ms;
    FragContinuousCounters ct;
    MediaSinkStatus        st;         /* interruptions */
} Recorded;

static struct
{
    int        ready, stop, next_id;
    int        accel;                /* MediaAccel of the live encoder */
    RtvVideoConfig video;            /* the server's live settings: the limit of what a session may ask for */
    xmutex_t   lock;
    WrtcEngine* m;
    MediaLink* link;
    int        own_link;             /* without appmedia: the work inside the server */
    Thread*    thr;
    char       root[600];
    Session    s[RT_MAX_SESSIONS];
    Recorded   recorded[RT_MAX_RECORDED];
    int        n_recorded;           /* total (the ring keeps the last RT_MAX_RECORDED) */
} G;

/* ------------------------------------------------------------------ library */

static int valid_id(const char* id)
{
    if (!id || !id[0] || strlen(id) >= 64) return 0;
    for (const char* p = id; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-')) return 0;
    return 1;
}

/* ------------------------------------------------------------------ metadata (8.8) */

static int64_t meta_tolerance(const Session* s) { return 500000 / (s->fps > 0 ? s->fps : 30); }

/* A library video may have metadata next to it. */
static void meta_open(Session* s, const char* id)
{
    char folder[700];
    snprintf(folder, sizeof folder, "%s/%s", G.root, id);
    if (video_meta_load(&s->meta, folder) <= 0) return;
    s->ds = (VideoDataSyncManager*)calloc(1, sizeof *s->ds);
    if (!s->ds || video_datasync_init(s->ds, RT_META_QUEUE, 1) != 0) { free(s->ds); s->ds = NULL; return; }
    video_datasync_set_channel_open(s->ds, true);
    s->meta_epoch = 1;
}

/* The items up to this frame enter the timeline, at the session time and in the epoch of its loop. */
static void meta_follow(Session* s, const MediaVideoHead* h)
{
    vepoch_t ep = (vepoch_t)h->Epoch + 1;
    if (ep != s->meta_epoch)
    {
        s->meta_epoch = ep;
        video_datasync_set_epoch(s->ds, ep);
        video_meta_restart(&s->meta);
    }
    video_meta_push_until(&s->meta, s->ds, h->SourceUs + meta_tolerance(s), h->PtsUs - h->SourceUs, ep);
}

/* The frame with PTS 'pts' (session time) went out with RTP timestamp 'ts': what matches it goes over the channel. */
static void send_meta(Session* s, int channel, int64_t pts, uint64_t capture, uint32_t ts)
{
    VideoTimelineEntry e[4];
    int64_t tol = meta_tolerance(s);
    long long boxes = 0, subtitles = 0, failures = 0;
    for (vepoch_t ep = s->meta_epoch; ep >= 1 && ep + 1 >= s->meta_epoch; ep--)
    {
        uint32_t n = 0;
        video_datasync_match_frame(s->ds, ep, (vtime_us)pts, (vtime_us)tol, e, 4, &n);
        for (uint32_t i = 0; i < n; i++)
        {
            char t[1400];
            int m = snprintf(t, sizeof t, "{\"meta\":1,\"ts\":%u,\"q\":%u,\"e\":%u,%.*s", ts, s->num, (unsigned)ep, (int)e[i].PayloadLen, (const char*)e[i].Payload);
            int subtitle = !strcmp(e[i].ObjectType, "subtitle");
            if (subtitle)
            {
                const char* d = strstr((const char*)e[i].Payload, "\"dur\":");
                long long dur = d ? atoll(d + 6) : 0;
                uint32_t tf = 0;
                if (dur > 0 && wrtc_connection_rtp_ts(s->c, s->track, capture + (uint64_t)dur, &tf) == WRTC_OK)
                    m += snprintf(t + m, sizeof t - (size_t)m, ",\"end_ts\":%u", tf);
            }
            m += snprintf(t + m, sizeof t - (size_t)m, "}");
            if (m < (int)sizeof t && wrtc_connection_channel_send(s->c, (uint16_t)channel, 0, t, (size_t)m) == WRTC_OK) { if (subtitle) subtitles++; else boxes++; }
            else failures++;
        }
    }
    /* the previous epoch stays valid until the current one has its frames; the old and expired ones leave */
    video_datasync_purge_stale(s->ds, s->meta_epoch > 1 ? s->meta_epoch - 1 : 1, (vtime_us)pts);
    thread_mutex_lock_inline(&G.lock);
    s->meta_boxes += boxes; s->meta_subtitles += subtitles; s->meta_failures += failures;
    s->meta_expired = s->ds->TotalExpiredDropped;
    thread_mutex_unlock_inline(&G.lock);
}

/* ------------------------------------------------------------------ audio (8.6) */

/* An Opus packet of the source, before its time. */
static void on_media_audio(void* user, const MediaAudioHead* h, const uint8_t* d, uint32_t n)
{
    Session* s = (Session*)user;
    thread_mutex_lock_inline(&G.lock);
    /* the source started again somewhere: what was waiting from this point on is not to be played */
    if (h->Break) while (s->a_n && s->aqueue[(s->a_head + s->a_n - 1) % RT_AUDIO_QUEUE].pts >= h->PtsUs) s->a_n--;
    if (s->a_n == RT_AUDIO_QUEUE || n > sizeof s->aqueue[0].d) s->audio_dropped++;
    else
    {
        int k = (s->a_head + s->a_n) % RT_AUDIO_QUEUE;
        memcpy(s->aqueue[k].d, d, n);
        s->aqueue[k].n = (int)n;
        s->aqueue[k].pts = h->PtsUs;
        s->aqueue[k].capture = h->CaptureUs;
        s->a_n++;
        if (s->a_n > s->audio_queue_max) s->audio_queue_max = s->a_n;
    }
    thread_mutex_unlock_inline(&G.lock);
}

/* Sends the audio whose time has come. The packet is copied out: the connection has its own lock, and
 * its events take G.lock, so nothing is sent with G.lock held. */
static void send_audio(Session* s, int64_t now)
{
    long long ok = 0, failures = 0;
    for (;;)
    {
        uint8_t d[sizeof s->aqueue[0].d];
        int n = 0;
        int64_t capture = 0;
        thread_mutex_lock_inline(&G.lock);
        int due = s->a_n && s->aqueue[s->a_head].capture <= now;
        if (due)
        {
            n = s->aqueue[s->a_head].n;
            capture = s->aqueue[s->a_head].capture;
            memcpy(d, s->aqueue[s->a_head].d, (size_t)n);
            s->a_head = (s->a_head + 1) % RT_AUDIO_QUEUE;
            s->a_n--;
            if (now - capture > s->audio_delay_max) s->audio_delay_max = now - capture;
        }
        thread_mutex_unlock_inline(&G.lock);
        if (!due) break;
        if (wrtc_connection_send_frame(s->c, s->track_audio, d, (size_t)n, WRTC_INPUT_ANNEX_B, (uint64_t)capture) == WRTC_OK) ok++;
        else failures++;
    }
    if (ok || failures)
    {
        thread_mutex_lock_inline(&G.lock);
        s->audio_sent += ok; s->audio_failures += failures;
        thread_mutex_unlock_inline(&G.lock);
    }
}

#ifdef _WIN32
static DWORD WINAPI audio_worker(void* arg)
#else
static void* audio_worker(void* arg)
#endif
{
    Session* s = (Session*)arg;
    for (;;)
    {
        thread_mutex_lock_inline(&G.lock);
        int stop = s->stop_audio;
        thread_mutex_unlock_inline(&G.lock);
        if (stop) break;
        send_audio(s, (int64_t)wrtc_now_us());
        wrtc_sleep_ms(5);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ video */

static uint32_t crc_nals(const uint8_t* q, size_t n)
{
    WrtcUnit u[RT_MAX_NALS];
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, RT_MAX_NALS);
    uint32_t crc = 0;
    for (int i = 0; i < k; i++) crc = wrtc_crc32c(crc, q + u[i].pos, u[i].n);
    return crc;
}

/* Sends an Annex-B frame and its object over the channel (channel < 0: no channel). Counters in
 * *frames/*keys/*bytes/*failures/*objects; the caller adds them under the lock. */
static void send_frame(Session* s, const uint8_t* q, size_t n, int key, uint64_t capture, int64_t pts, int channel,
                       long long* frames, long long* keys, long long* bytes, long long* failures, long long* objects)
{
    if (wrtc_connection_send_frame(s->c, s->track, q, n, WRTC_INPUT_ANNEX_B, capture) == WRTC_OK)
    {
        (*frames)++;
        *bytes += (long long)n;
        if (key) (*keys)++;
    }
    else (*failures)++;
    uint32_t ts = 0;
    if (channel >= 0 && wrtc_connection_rtp_ts(s->c, s->track, capture, &ts) == WRTC_OK)
    {
        char t[640];
        int m = snprintf(t, sizeof t, "{\"q\":%u,\"ts\":%u,\"c\":\"%08X\",\"k\":%d", s->num, ts, crc_nals(q, n), key ? 1 : 0);
        if (key)
        {
            /* keyframe: the CRC of each NAL, to find which one changed if the frame's does not match */
            WrtcUnit u[8];
            int k8 = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, 8);
            m += snprintf(t + m, sizeof t - (size_t)m, ",\"n\":[");
            for (int j = 0; j < k8 && m < (int)sizeof t - 40; j++)
                m += snprintf(t + m, sizeof t - (size_t)m, "%s[%d,%u,\"%08X\"]", j ? "," : "", q[u[j].pos] & 0x1F, (unsigned)u[j].n, wrtc_crc32c(0, q + u[j].pos, u[j].n));
            m += snprintf(t + m, sizeof t - (size_t)m, "]");
            for (int j = 0; j < k8; j++)
                if ((q[u[j].pos] & 0x1F) == 7 && u[j].n <= 64)
                {
                    m += snprintf(t + m, sizeof t - (size_t)m, ",\"sps\":\"");
                    for (size_t b = 0; b < u[j].n && m < (int)sizeof t - 8; b++) m += snprintf(t + m, sizeof t - (size_t)m, "%02x", q[u[j].pos + b]);
                    m += snprintf(t + m, sizeof t - (size_t)m, "\"");
                    break;
                }
        }
        m += snprintf(t + m, sizeof t - (size_t)m, "}");
        if (wrtc_connection_channel_send(s->c, (uint16_t)channel, 0, t, (size_t)m) == WRTC_OK) (*objects)++;
        if (s->ds) send_meta(s, channel, pts, capture, ts);
    }
    s->num++;
}

static void set_recovering(Session* s, int on, const char* why)
{
    thread_mutex_lock_inline(&G.lock);
    s->recovering = on;
    snprintf(s->recover_reason, sizeof s->recover_reason, "%s", on && why ? why : "");
    thread_mutex_unlock_inline(&G.lock);
}

/* A new AI result for this source goes on the channel, with the frame it refers to (11.2). */
static void send_ai_result(Session* s, int channel)
{
    char air[1900], t[2100];
    uint64_t an = 0;
    int64_t acap = 0;
    if (ai_result_newest(s->source_name, &an, &acap, air, sizeof air) <= 0 || an == s->ai_sent) return;
    int m = snprintf(t, sizeof t, "{\"meta\":1,\"type\":\"ai\",\"frame\":%llu,\"capture\":%lld,\"result\":%s}", (unsigned long long)an, (long long)acap, air);
    if (m < (int)sizeof t && wrtc_connection_channel_send(s->c, (uint16_t)channel, 0, t, (size_t)m) == WRTC_OK) { s->ai_sent = an; s->ai_results++; }
}

/* A frame of the source, at its time. */
static void on_media_video(void* user, const MediaVideoHead* h, const uint8_t* d, uint32_t n)
{
    Session* s = (Session*)user;
    int key = (h->Flags & MEDIA_FRAME_KEY) != 0;
    thread_mutex_lock_inline(&G.lock);
    int ready = s->sending && !(s->need_key && !key), channel = s->channel_open ? s->channel : -1;
    if (ready) { s->need_key = 0; s->epoch = h->Epoch; }
    thread_mutex_unlock_inline(&G.lock);
    if (!ready) return;
    MediaSourceStatus st;
    media_link_source_status(s->media, &st);
    long long frames = 0, keys = 0, bytes = 0, failures = 0, objects = 0;
    if (s->ds) meta_follow(s, h);
    if (s->live && channel >= 0) send_ai_result(s, channel);
    send_frame(s, d, n, key, (uint64_t)h->CaptureUs, h->PtsUs, channel, &frames, &keys, &bytes, &failures, &objects);
    thread_mutex_lock_inline(&G.lock);
    s->frames += frames; s->keyframes += keys; s->bytes += bytes; s->failures += failures; s->objects += objects;
    if (st.Work == MEDIA_WORK_FORWARD) s->forwarded += frames;
    if (st.Work == MEDIA_WORK_ENCODE) s->encoded++;
    thread_mutex_unlock_inline(&G.lock);
}

/* 11.1: a decoded frame for the AIs that want this source (copied into their bounded queues). */
static void on_media_image(void* user, const MediaImageHead* h, const uint8_t* p, uint32_t n)
{
    Session* s = (Session*)user;
    size_t ny = (size_t)h->Width * (size_t)h->Height;
    if (n < ny * 3 / 2) return;
    ai_offer_i420(s->source_name, ++s->ai_number, h->CaptureUs, h->Width, h->Height, p, h->Width, p + ny, h->Width / 2, p + ny + ny / 4, h->Width / 2);
}

static void on_media_state(void* user, MediaLinkState state, const char* why)
{
    Session* s = (Session*)user;
    if (state == MEDIA_LINK_DOWN)
    {
        app_log(APPLOG_WARN, "realtime", s->tag, s->source_name, "the video stopped (%s): the connection stays, waiting for the source to come back", why);
        set_recovering(s, 1, "the video processing stopped: starting it again");
        thread_mutex_lock_inline(&G.lock);
        s->media_down = s->need_key = 1;
        thread_mutex_unlock_inline(&G.lock);
        return;
    }
    if (state == MEDIA_LINK_BACK)
    {
        thread_mutex_lock_inline(&G.lock);
        s->media_down = 0;
        long long times = ++s->media_recoveries;
        thread_mutex_unlock_inline(&G.lock);
        set_recovering(s, 0, NULL);
        app_log(APPLOG_INFO, "realtime", s->tag, s->source_name, "the video is back on the same connection (recovery %lld)", times);
        return;
    }
    MediaSourceStatus st;
    memset(&st, 0, sizeof st);
    if (state == MEDIA_LINK_SOURCE) media_link_source_status(s->media, &st);
    if (state == MEDIA_LINK_SOURCE && st.State == MEDIA_SRC_RECOVERING) { set_recovering(s, 1, st.Reason); return; }
    set_recovering(s, 0, NULL);
    if (state == MEDIA_LINK_LOST || st.State == MEDIA_SRC_FAILED)
    {
        app_log(APPLOG_ERROR, "realtime", s->tag, s->source_name, "closing the session: %s", why && why[0] ? why : "the source is lost");
        thread_mutex_lock_inline(&G.lock);
        s->close = 1;
        thread_mutex_unlock_inline(&G.lock);
    }
}

/* Recording: the keyframe is asked of the browser by the loop thread, which tries until it goes. */
static void on_sink_wants_key(void* user)
{
    Session* s = (Session*)user;
    thread_mutex_lock_inline(&G.lock);
    s->rec_wants_key = 1;
    thread_mutex_unlock_inline(&G.lock);
}

static void on_sink_state(void* user, MediaLinkState state, const char* why)
{
    Session* s = (Session*)user;
    if (state == MEDIA_LINK_DOWN)
    {
        app_log(APPLOG_WARN, "realtime", s->tag, s->rec_name, "the recording stopped (%s): the connection stays, and it goes on in another part", why);
        set_recovering(s, 1, "the recording stopped: it goes on in another part");
        thread_mutex_lock_inline(&G.lock);
        s->rec_down = 1;
        thread_mutex_unlock_inline(&G.lock);
        return;
    }
    set_recovering(s, 0, NULL);
    MediaSinkStatus st;
    media_link_sink_status(s->sink, &st);
    if (state == MEDIA_LINK_BACK) app_log(APPLOG_INFO, "realtime", s->tag, s->rec_name, "the recording goes on in another part (interruption %d)", st.Falls);
    else app_log(APPLOG_ERROR, "realtime", s->tag, s->rec_name, "the recording was cut: %s (the session goes on)", why);
    thread_mutex_lock_inline(&G.lock);
    s->rec_down = 0;
    if (state == MEDIA_LINK_BACK)
    {
        if (!s->media) s->media_recoveries++;
        s->rec_wants_key = 1;
    }
    else s->rec_lost = 1;
    thread_mutex_unlock_inline(&G.lock);
}

/* The folders where the recording went on (a fall, another resolution) are in use, for the library's
 * limit. Loop thread. */
static void hold_pieces(Session* s)
{
    if (s->rec_part_ms) return;
    MediaSinkStatus st;
    char piece[96];
    media_link_sink_status(s->sink, &st);
    while (s->rec_held + 1 < st.Recording.pieces) disk_guard_busy(frag_continuous_piece(piece, sizeof piece, s->rec_name, ++s->rec_held), 1);
}

/* ------------------------------------------------------------------ events (loop thread) */

static void on_event(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    Session* s = (Session*)user;
    int echo = 0, play = 0, key = 0;
    uint32_t rate = 0;
    if (e->type == WRTC_CONNECTION_EV_FRAME)
    {
        if (!s->sink || s->sink_leaving) return;
        if (e->track == s->track_rx) media_link_sink_video(s->sink, e->data, (uint32_t)e->n, e->ts, e->key, e->capture_ntp_us);   /* -1 until the first SR */
        if (e->track == s->track_arx) media_link_sink_audio(s->sink, e->data, (uint32_t)e->n, e->ts, e->capture_ntp_us);
        return;
    }
    thread_mutex_lock_inline(&G.lock);
    switch (e->type)
    {
        case WRTC_CONNECTION_EV_STATE:
            s->state = (int)e->state;
            if (e->state == WRTC_CONNECTION_CONNECTED)
            {
                s->connected = 1;
                /* the connection ready on this side is ready on the other (DTLS ends on both sides first) */
                if (s->track >= 0 && s->media && !s->sending) s->sending = play = 1;
            }
            if (e->state == WRTC_CONNECTION_FAILED || e->state == WRTC_CONNECTION_CLOSED) s->close = 1;
            break;
        case WRTC_CONNECTION_EV_CANDIDATE:
            if (e->text && s->n_cands < RT_MAX_CANDS) snprintf(s->cands[s->n_cands++], sizeof s->cands[0], "%s", e->text);
            break;
        case WRTC_CONNECTION_EV_END_OF_CANDIDATES:
            s->cands_end = 1;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_OPEN:
            s->channel = e->channel;
            s->channel_open = 1;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_CLOSED:
            if (e->channel == s->channel) s->channel_open = 0;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_MESSAGE:
            s->messages++;
            echo = 1;
            break;
        case WRTC_CONNECTION_EV_REQUEST_KEYFRAME:
            s->plis++;                                        /* file: the next IDR solves it */
            key = s->live;
            break;
        case WRTC_CONNECTION_EV_RATE:
            s->target_rate = e->rate_bps;
            if (s->live) rate = e->rate_bps;
            break;
        default:
            break;
    }
    thread_mutex_unlock_inline(&G.lock);
    if (play) media_link_play(s->media);
    if (key) media_link_keyframe(s->media);
    if (rate) media_link_rate(s->media, rate);
    /* echo outside the lock here (the library has its own) */
    if (echo && wrtc_connection_channel_send(c, (uint16_t)e->channel, e->binary, e->data, e->n) == WRTC_OK)
    {
        thread_mutex_lock_inline(&G.lock);
        s->echoes++;
        thread_mutex_unlock_inline(&G.lock);
    }
}

/* The recording closes in two steps (the second when the media side has published it), so that the
 * loop never waits for the disk. */
static void recording_leave(Session* s)
{
    if (!s->sink || s->sink_leaving) return;
    s->sink_leaving = 1;
    s->sink_left_at = wrtc_now_us();
    media_link_leave(s->sink);
}

/* 1 = there is no recording open any more. */
static int recording_left(Session* s, int wait_ms)
{
    if (!s->sink) return 1;
    if (!wait_ms && !media_link_left(s->sink)) return 0;
    MediaStream* k = s->sink;
    MediaSinkStatus st;
    thread_mutex_lock_inline(&G.lock);
    s->sink = NULL;                                          /* the state route reads it under the lock */
    thread_mutex_unlock_inline(&G.lock);
    int closed = media_link_close(k, &st, wait_ms);
    disk_guard_kick();                                       /* the library grew: check its limit */
    thread_mutex_lock_inline(&G.lock);
    Recorded* g = &G.recorded[G.n_recorded++ % RT_MAX_RECORDED];
    snprintf(g->name, sizeof g->name, "%s", s->rec_name);
    g->hls = s->rec_hls;
    g->part_ms = s->rec_part_ms;
    g->published = closed && st.Published;
    g->requests = s->rec_requests;
    g->close_us = (long long)(wrtc_now_us() - s->sink_left_at);
    g->ct = st.Recording;
    g->st = st;
    s->rec_st = st;
    thread_mutex_unlock_inline(&G.lock);
    return 1;
}

static void recording_keyframe(Session* s, WrtcConnection* c)
{
    int rc = wrtc_connection_request_keyframe(c, s->track_rx);
    thread_mutex_lock_inline(&G.lock);
    if (rc == WRTC_OK) { s->rec_requests++; s->rec_wants_key = 0; }
    else s->rec_failed_requests++;
    thread_mutex_unlock_inline(&G.lock);
}

/* First step: nothing of the session runs any more, and the media side was asked to close. */
static void session_leave(Session* s)
{
    if (s->athr)
    {
        thread_mutex_lock_inline(&G.lock);
        s->stop_audio = 1;
        thread_mutex_unlock_inline(&G.lock);
        thread_join(&s->athr);
        s->athr = NULL;
    }
    media_link_leave(s->media);                              /* before the connection: its frames use it */
    if (s->c) wrtc_connection_close(s->c);                   /* once it returns, no event of it is delivered */
    recording_leave(s);
    s->closing = 1;
    s->closing_since = wrtc_now_us();
}

/* Second step: 1 = everything closed and the slot is free again. */
static int session_free(Session* s, int wait_ms)
{
    int late = wrtc_now_us() - s->closing_since > RT_LEAVE_US && !media_link_separate(G.link);
    if (!wait_ms && !late && !media_link_left(s->media)) return 0;
    if (!recording_left(s, wait_ms)) return 0;
    MediaSourceStatus st;
    media_link_source_status(s->media, &st);
    int held = !media_link_close(s->media, NULL, wait_ms) && late;
    {
        /* 9.4 / 10.4: balance of the session; a session nobody connected to is an orphan */
        char note[240];
        snprintf(note, sizeof note, "%s%s; %lld frames, %lld failures, %d camera reopening(s), %lld recovery(ies) of the video process%s%s",
                 s->connected ? "" : "orphan (never connected, released after 2 min), ",
                 s->video[0] ? s->video : "no video", s->frames, s->failures + st.Failures, st.Reopens, s->media_recoveries,
                 st.Software ? ", software encoder" : "", s->rec_name[0] ? ", recording closed" : "");
        AppLogBalance left = { held, 0, 0, note };
        if (!s->connected) app_log(APPLOG_WARN, "realtime", s->tag, NULL, "orphan session released (created, never connected)");
        app_log_session_end("realtime", s->tag, &left);
    }
    thread_mutex_lock_inline(&G.lock);
    for (int k = 0; k < 2; k++) if (s->held[k][0]) disk_guard_busy(s->held[k], 0);
    for (char piece[96]; s->rec_held > 0; s->rec_held--) disk_guard_busy(frag_continuous_piece(piece, sizeof piece, s->rec_name, s->rec_held), 0);
    if (s->ds) { video_datasync_destroy(s->ds); free(s->ds); }
    video_meta_free(&s->meta);
    memset(s, 0, sizeof *s);
    thread_mutex_unlock_inline(&G.lock);
    return 1;
}

/* An AI started or stopped wanting this source: the images are only decoded and brought while it does. */
static void follow_ai(Session* s, uint64_t now)
{
    if (now - s->ai_checked < 100000u) return;
    s->ai_checked = now;
    int wants = ai_wants(s->source_name) != 0;
    if (wants == s->ai_on) return;
    s->ai_on = wants;
    app_log(APPLOG_INFO, "realtime", s->tag, s->source_name, wants ? "an AI wants the frames" : "no AI wants the frames any more");
    media_link_images(s->media, wants ? s->fps : 0);
}

#ifdef _WIN32
static DWORD WINAPI loop(void* arg)
#else
static void* loop(void* arg)
#endif
{
    (void)arg;
    uint64_t disk_checked = 0;
    while (!G.stop)
    {
        wrtc_engine_events(G.m, 2);
        /* the disk nearly full: the recordings close now (what was recorded stays playable) and the
         * sessions go on. The recording belongs to this thread. */
        uint64_t t_disk = wrtc_now_us();
        if (t_disk - disk_checked > 1000000)
        {
            disk_checked = t_disk;
            for (int i = 0; i < RT_MAX_SESSIONS; i++)
                if (G.s[i].used && G.s[i].sink) hold_pieces(&G.s[i]);
            if (disk_guard_critical())
                for (int i = 0; i < RT_MAX_SESSIONS; i++)
                {
                    Session* s = &G.s[i];
                    if (!s->used || !s->sink || s->sink_leaving) continue;
                    recording_leave(s);
                    thread_mutex_lock_inline(&G.lock);
                    s->rec_disk_closed = 1;
                    thread_mutex_unlock_inline(&G.lock);
                    app_log(APPLOG_ERROR, "realtime", s->tag, NULL, "recording %s closed: the disk is nearly full (the session goes on)\n", s->rec_name);
                }
        }
        for (int i = 0; i < RT_MAX_SESSIONS; i++)
        {
            Session* s = &G.s[i];
            /* the clock is read per slot: a session created meanwhile has created_us > an older reading,
             * and the unsigned subtraction would wrap around and close it as "unused" */
            uint64_t now = wrtc_now_us();
            thread_mutex_lock_inline(&G.lock);
            if (s->used && !s->connected && now > s->created_us && now - s->created_us > RT_UNUSED_US) s->close = 1;
            int leave = s->used && s->close && s->in_use == 0 && !s->closing;
            int going = s->used && !s->close && s->c && s->in_use == 0;
            WrtcConnection* recording = s->used && !s->close && s->c && s->sink && s->rec_wants_key ? s->c : NULL;
            thread_mutex_unlock_inline(&G.lock);
            if (recording) recording_keyframe(s, recording);
            if (going && s->live) follow_ai(s, now);
            if (leave) session_leave(s);
            if (s->closing) session_free(s, 0);
            else if (s->used && s->sink_leaving) recording_left(s, 0);
        }
    }
    for (int i = 0; i < RT_MAX_SESSIONS; i++)
        if (G.s[i].used) { if (!G.s[i].closing) session_leave(&G.s[i]); session_free(&G.s[i], 20000); }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ start and stop */

static void drop_link(void)
{
    if (G.own_link) media_link_destroy(G.link);
    G.link = NULL;
    G.own_link = 0;
}

int rtv_realtime_start(const char* library_root, const char* acceleration, const RtvVideoConfig* video)
{
    if (G.ready) return 1;
    memset(&G, 0, sizeof G);
    thread_mutex_init_inline(&G.lock);
    snprintf(G.root, sizeof G.root, "%s", library_root && library_root[0] ? library_root : ".");
    /* "sw" or "hw" chooses the live encoder (default: the selector decides) */
    G.accel = acceleration && !strcmp(acceleration, "sw") ? MEDIA_ACCEL_SOFTWARE
            : acceleration && !strcmp(acceleration, "hw") ? MEDIA_ACCEL_HARDWARE : MEDIA_ACCEL_AUTO;
    if (video) G.video = *video;
    G.link = media_link_server();
    if (!G.link) { G.link = media_link_create(NULL); G.own_link = 1; }
    wrtc_network_init();
    G.m = wrtc_engine_create(NULL);
    if (!G.m) { app_log(APPLOG_WARN, "realtime", NULL, NULL, "could not create the engine\n"); drop_link(); thread_mutex_destroy_inline(&G.lock); return 0; }
    int st = 0;
    G.thr = thread_create(loop, NULL, &st);
    if (!G.thr) { wrtc_engine_destroy(G.m); G.m = NULL; drop_link(); thread_mutex_destroy_inline(&G.lock); return 0; }
    G.next_id = 1;
    G.ready = 1;
    app_log(APPLOG_INFO, "realtime", NULL, NULL, "WebRTC signaling at /api/realtime; videos in %s\n", G.root);
    fflush(stdout);
    return 1;
}

void rtv_realtime_stop(void)
{
    if (!G.ready) return;
    G.stop = 1;
    wrtc_engine_wake(G.m);
    thread_join(&G.thr);
    wrtc_engine_destroy(G.m);
    drop_link();
    thread_mutex_destroy_inline(&G.lock);
    G.ready = 0;
}

const char* rtv_realtime_library(void) { return G.ready ? G.root : NULL; }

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

static void route_part(Message* message, int idx, char* out, size_t cap)
{
    out[0] = 0;
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    size_t n = s->Length < cap - 1 ? (size_t)s->Length : cap - 1;
    memcpy(out, s->Content, n);
    out[n] = 0;
}

/* Body "key=value&key=value" (e.g. "video=<id>&mode=live", "camera="): the value of 'name' in
 * 'out'. 1 if the key came (even empty). */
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

/* Takes the session for a library call (in_use++); give it back with release_use(). */
static Session* take_session(int id)
{
    Session* r = NULL;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < RT_MAX_SESSIONS && !r; i++)
        if (G.s[i].used && !G.s[i].close && G.s[i].id == id) { r = &G.s[i]; r->in_use++; }
    thread_mutex_unlock_inline(&G.lock);
    return r;
}

static void release_use(Session* s)
{
    thread_mutex_lock_inline(&G.lock);
    s->in_use--;
    thread_mutex_unlock_inline(&G.lock);
}

static void route_create(Message* message)
{
    char video[64], video2[64], mode[16], camera[400], record[64], format[16], segment[16], part[16], receive[8];
    read_param(message, "video", video, sizeof video);
    read_param(message, "video2", video2, sizeof video2);
    read_param(message, "mode", mode, sizeof mode);
    int wants_camera = read_param(message, "camera", camera, sizeof camera);
    /* the device id comes URL-encoded (a Windows symbolic link has '\', '#', '&', '{'): %XX -> byte */
    for (char *r = camera, *w = camera; ; r++, w++)
    {
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2]))
        {
            char h[3] = { r[1], r[2], 0 };
            *w = (char)strtol(h, NULL, 16);
            r += 2;
        }
        else if ((*w = *r) == 0) break;
    }
    int wants_record = read_param(message, "record", record, sizeof record);
    read_param(message, "format", format, sizeof format);
    read_param(message, "segment", segment, sizeof segment);
    read_param(message, "part", part, sizeof part);
    /* first use: the browser's camera reaches the server without a recording (receive=1, alone) */
    int wants_receive = read_param(message, "receive", receive, sizeof receive) && !strcmp(receive, "1");
    if (wants_receive && (video[0] || wants_camera || wants_record))
    {
        fail(message, HTTP_STATUS_BAD_REQUEST, "receive=1 goes alone (no video, camera or record)", 0);
        return;
    }
    if (wants_record && (!valid_id(record) || video[0] || wants_camera || (format[0] && strcmp(format, "mp4") && strcmp(format, "hls"))))
    {
        fail(message, HTTP_STATUS_BAD_REQUEST, "record=<name> (letters, digits, _ and -), alone, format=mp4 or hls", 0);
        return;
    }
    char no_space[300];
    if (wants_record && disk_guard_refuses(no_space, sizeof no_space))
    {
        fail(message, HTTP_STATUS_INSUFFICIENT_STORAGE, no_space, 0);
        return;
    }
    Session* s = NULL;
    int id = 0;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < RT_MAX_SESSIONS && !s; i++)
        if (!G.s[i].used)
        {
            s = &G.s[i];
            memset(s, 0, sizeof *s);
            s->used = 1;
            s->id = id = G.next_id++;
            snprintf(s->tag, sizeof s->tag, "rt-%d", s->id);
            app_log_session_begin("realtime", s->tag);
            s->channel = -1;
            s->track = -1;
            s->track_rx = -1;
            s->track_arx = -1;
            s->track_audio = -1;
            s->in_use = 1;                                    /* nobody closes it before the connection exists */
            s->created_us = wrtc_now_us();
        }
    thread_mutex_unlock_inline(&G.lock);
    if (!s) { fail(message, HTTP_STATUS_SERVICE_UNAVAILABLE, "session limit", 0); return; }
    const char* missing = NULL;
    int missing_status = HTTP_STATUS_NOT_FOUND;
    {
        /* the live settings: what the session asks for, inside the server's */
        RtvVideoConfig q;
        char n[16];
        memset(&q, 0, sizeof q);
        if (read_param(message, "width", n, sizeof n))   q.Width = atoi(n);
        if (read_param(message, "height", n, sizeof n))  q.Height = atoi(n);
        if (read_param(message, "fps", n, sizeof n))     q.Fps = atoi(n);
        if (read_param(message, "bitrate", n, sizeof n) && atoi(n) > 0) q.BitrateMax = (unsigned)atoi(n);
        rtv_tuning_merge(&G.video, &q, &s->tune);
    }
    s->receive = wants_receive;
    int has_video = video[0] || wants_camera;
    s->live = wants_camera || !strcmp(mode, "live");
    if (video2[0] && (!video[0] || wants_camera || wants_record)) { missing = "video2 goes with video=<id> (two library sources)"; missing_status = HTTP_STATUS_BAD_REQUEST; }
    else if (video[0] && !wants_camera && !valid_id(video)) missing = "video not found in the library";
    else if (video2[0] && !valid_id(video2)) missing = "video2 not found in the library";
    if (!missing && has_video)
    {
        MediaSourceParams p;
        memset(&p, 0, sizeof p);
        snprintf(p.Tag, sizeof p.Tag, "%s", s->tag);
        p.Paused = 1;                                         /* the timeline starts with the connection ready */
        p.Audio = !wants_camera;
        p.Accel = G.accel;
        p.BitrateMin = s->tune.BitrateMin; p.BitrateStart = s->tune.BitrateStart; p.BitrateMax = s->tune.BitrateMax;
        p.KeyframeSeconds = s->tune.KeyframeSeconds;
        s->camera = wants_camera;
        if (wants_camera)
        {
            snprintf(s->camera_dev, sizeof s->camera_dev, "%s", camera);
            snprintf(p.Device, sizeof p.Device, "%s", camera);
            snprintf(s->video, sizeof s->video, "camera");
            snprintf(s->source_name, sizeof s->source_name, "camera:%s", s->camera_dev);
            p.Camera = 1;
            p.Width = s->tune.Width; p.Height = s->tune.Height; p.Fps = s->tune.Fps;
            p.ForwardH264 = s->tune.ForwardH264;
        }
        else
        {
            snprintf(s->video, sizeof s->video, "%s", video);
            snprintf(s->video2, sizeof s->video2, "%s", video2);
            snprintf(s->source_name, sizeof s->source_name, "file:%s", video);
            snprintf(p.Path, sizeof p.Path, "%s/%s/source.mp4", G.root, video);
            if (video2[0]) snprintf(p.Path2, sizeof p.Path2, "%s/%s/source.mp4", G.root, video2);
            p.Mode = s->live ? MEDIA_SOURCE_ENCODE : MEDIA_SOURCE_AUTO;
            meta_open(s, video);
        }
        MediaStreamEvents ev = { on_media_video, on_media_audio, on_media_image, NULL, on_media_state, s };
        s->media = media_link_source_open(G.link, &p, &ev, &s->opened, RT_OPEN_MS);
        if (!s->media)
        {
            missing = s->opened.Error;
            missing_status = s->opened.Result == MEDIA_OPEN_NOT_FOUND ? HTTP_STATUS_NOT_FOUND
                           : s->opened.Result == MEDIA_OPEN_NO_ANSWER ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_INTERNAL_ERROR;
        }
        else
        {
            s->live = wants_camera || s->opened.Work != MEDIA_WORK_COPY;   /* B frames, or not H.264: re-encoded */
            s->profile = s->opened.Profile;
            s->w = s->opened.Width; s->h = s->opened.Height; s->fps = s->opened.Fps;
            s->tune.BitrateMin = s->opened.BitrateMin; s->tune.BitrateStart = s->opened.BitrateStart; s->tune.BitrateMax = s->opened.BitrateMax;
        }
    }
    if (!missing && wants_record)
    {
        /* the recording exists before the connection: the first frame already finds it */
        MediaSinkParams p;
        MediaOpened o;
        memset(&p, 0, sizeof p);
        snprintf(p.Tag, sizeof p.Tag, "%s", s->tag);
        snprintf(p.Folder, sizeof p.Folder, "%s/%s", G.root, record);
        s->rec_hls = !strcmp(format, "hls");
        p.Format = s->rec_hls ? FRAG_RECORD_HLS : FRAG_RECORD_MP4;
        p.SegmentMs = atoi(segment);
        p.PartMs = s->rec_part_ms = atoi(part);               /* 8.9: MP4 in parts */
        p.AudioChannels = 2;                                  /* 8.6: the browser's Opus becomes AAC in the recording */
        s->rec_seg_ms = p.SegmentMs > 0 ? p.SegmentMs : 2000;
        snprintf(s->rec_name, sizeof s->rec_name, "%s", record);
        MediaStreamEvents ev = { NULL, NULL, NULL, on_sink_wants_key, on_sink_state, s };
        s->sink = media_link_sink_open(G.link, &p, &ev, &o, RT_OPEN_MS);
        if (!s->sink)
        {
            snprintf(s->opened.Error, sizeof s->opened.Error, "%s", o.Error);
            missing = s->opened.Error;
            missing_status = o.Result == MEDIA_OPEN_EXISTS ? HTTP_STATUS_CONFLICT : o.Result == MEDIA_OPEN_NO_ANSWER ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_INTERNAL_ERROR;
        }
    }
    WrtcConnection* c = NULL;
    int rc = WRTC_OK;
    if (!missing)
    {
        WrtcConnectionConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.callback = on_event;
        cfg.user = s;
        cfg.loopback = 1;                                     /* the interfaces and the loopback (client on the same machine) */
        if (s->live)
        {
            /* live, the encoder follows the rate: starts at the configured one (enough for motion at
             * this size); the control need not rise much beyond what the encoder uses */
            cfg.rate_initial = (uint32_t)((double)s->tune.BitrateStart / RT_RATE_FRACTION);
            cfg.keyframe_on_request = 1;                         /* the thread forces the IDR on request */
            uint64_t ceiling = (uint64_t)((double)s->tune.BitrateMax / RT_RATE_FRACTION) * 5 / 4;
            cfg.rate_max = (uint32_t)(ceiling > 200000000u ? 200000000u : ceiling);
        }
        else if (video[0])
        {
            /* the file goes at its own rate: starts at 1.5 x the average video rate (keyframes go above
             * the average), 1 to 50 Mbit/s; control ceiling at least 3 x the average (minimum 20).
             * Without the average, 4 Mbit/s (the library: 1080p at 2-5 Mbit/s) */
            uint64_t avg = s->opened.SourceBps;
            uint64_t start = avg ? avg * 3 / 2 : 4000000u;
            if (start < 1000000u) start = 1000000u;
            if (start > 50000000u) start = 50000000u;
            uint64_t ceiling = avg * 3 > 20000000u ? avg * 3 : 20000000u;
            cfg.rate_initial = (uint32_t)start;
            cfg.rate_max = (uint32_t)(ceiling > 200000000u ? 200000000u : ceiling);
        }
        c = wrtc_connection_create(G.m, &cfg);
        rc = c ? wrtc_connection_data(c) : WRTC_ERROR;
        if (c && rc == WRTC_OK && has_video)
        {
            static const WrtcFormat H264 = WRTC_FMT_H264;
            WrtcTrackConfig t;
            memset(&t, 0, sizeof t);
            t.type = WRTC_SDP_VIDEO;
            t.direction = WRTC_SDP_SENDONLY;
            t.formats = &H264;
            t.n_formats = 1;
            t.id = "video";
            /* the profile of the file's SPS: the SDP announces what actually goes */
            t.h264_profile = (uint8_t)(s->profile == 0x42 || s->profile == 0x4D || s->profile == 0x64 ? s->profile : 0);
            s->track = wrtc_connection_track(c, &t);
            if (s->track < 0) rc = s->track;
            if (rc == WRTC_OK && s->opened.HasAudio)
            {
                /* 8.6: the file's audio, as stereo Opus */
                static const WrtcFormat OPUS = WRTC_FMT_OPUS;
                WrtcTrackConfig a;
                memset(&a, 0, sizeof a);
                a.type = WRTC_SDP_AUDIO;
                a.direction = WRTC_SDP_SENDONLY;
                a.formats = &OPUS;
                a.n_formats = 1;
                a.id = "audio";
                a.opus_stereo = 1;
                s->track_audio = wrtc_connection_track(c, &a);
                if (s->track_audio < 0) rc = s->track_audio;
            }
        }
        if (c && rc == WRTC_OK && (s->sink || s->receive))
        {
            /* receive only; H.264 is recorded without re-encoding (MP4 and HLS here are H.264).
             * receive=1: the same tracks, and what arrives is only counted (rtpReceived in the state) */
            static const WrtcFormat H264R = WRTC_FMT_H264;
            WrtcTrackConfig t;
            memset(&t, 0, sizeof t);
            t.type = WRTC_SDP_VIDEO;
            t.direction = WRTC_SDP_RECVONLY;
            t.formats = &H264R;
            t.n_formats = 1;
            t.id = "camera";
            s->track_rx = wrtc_connection_track(c, &t);
            if (s->track_rx < 0) rc = s->track_rx;
            if (rc == WRTC_OK)
            {
                /* 8.6: the browser's microphone, receive only (Opus) */
                static const WrtcFormat OPUSR = WRTC_FMT_OPUS;
                WrtcTrackConfig a;
                memset(&a, 0, sizeof a);
                a.type = WRTC_SDP_AUDIO;
                a.direction = WRTC_SDP_RECVONLY;
                a.formats = &OPUSR;
                a.n_formats = 1;
                a.id = "microphone";
                s->track_arx = wrtc_connection_track(c, &a);
                if (s->track_arx < 0) rc = s->track_arx;
            }
        }
        if (!c || rc != WRTC_OK) { missing = "could not create the connection"; missing_status = HTTP_STATUS_INTERNAL_ERROR; }
    }
    s->c = c;                                                 /* nothing uses it yet: no frame comes before the play order */
    if (!missing && s->track_audio >= 0)
    {
        int st = 0;
        s->athr = thread_create(audio_worker, s, &st);
        if (!s->athr) { missing = "could not create the audio thread"; missing_status = HTTP_STATUS_INTERNAL_ERROR; }
    }
    char error[200];
    snprintf(error, sizeof error, "%s", missing ? missing : "");   /* the session may be gone when it is used */
    thread_mutex_lock_inline(&G.lock);
    if (missing) s->close = 1;
    else
    {
        /* the library's size limit does not delete what this session reads or records */
        if (video[0]) { snprintf(s->held[0], sizeof s->held[0], "%s", video); disk_guard_busy(video, 1); }
        if (s->rec_name[0] && s->sink) { snprintf(s->held[1], sizeof s->held[1], "%s", s->rec_name); disk_guard_busy(s->rec_name, 1); }
    }
    s->in_use--;
    thread_mutex_unlock_inline(&G.lock);
    if (missing) { fail(message, missing_status, error, rc); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_int(root, "id", id);
    if (has_video)
    {
        yb_str(root, "video", s->video);
        yb_int(root, "profile", s->profile);
        yb_str(root, "mode", s->live ? "live" : "file");
        if (s->live) yb_str(root, "encoder", s->opened.Backend);
        yb_bool(root, "audio", s->opened.HasAudio);
        yb_int(root, "metadata", s->meta.N);
        if (s->video2[0]) { yb_str(root, "video2", s->video2); yb_int(root, "width", s->w); yb_int(root, "height", s->h); }
        if (s->camera)
        {
            /* what the device actually opened with (it may differ from what it announces) */
            yb_str(root, "device", s->camera_dev);
            yb_int(root, "width", s->w);
            yb_int(root, "height", s->h);
            yb_int(root, "fps", s->fps);
            yb_bool(root, "forwarded", s->opened.Work == MEDIA_WORK_FORWARD);
        }
        if (s->live)
        {
            yb_int(root, "bitrateStart", s->tune.BitrateStart);
            yb_int(root, "bitrateMax", s->tune.BitrateMax);
        }
    }
    if (wants_receive) yb_bool(root, "receive", 1);
    if (wants_record)
    {
        yb_str(root, "record", s->rec_name);
        yb_str(root, "format", s->rec_hls ? "hls" : "mp4");
    }
    respond(message, root, HTTP_STATUS_OK);
}

static void route_sdp(Message* message, Session* s, int client_offer, int server_offer)
{
    char* buf = (char*)malloc(RT_SDP_CAP);
    if (!buf) { fail(message, HTTP_STATUS_INTERNAL_ERROR, "memory", 0); return; }
    int rc, t = 0;
    if (client_offer)
    {
        rc = wrtc_connection_remote_offer(s->c, message->Content.Content, (size_t)message->Content.Length);
        if (rc == WRTC_OK) t = wrtc_connection_answer(s->c, buf, RT_SDP_CAP);
    }
    else if (server_offer) { rc = WRTC_OK; t = wrtc_connection_offer(s->c, buf, RT_SDP_CAP); }
    else
    {
        rc = wrtc_connection_remote_answer(s->c, message->Content.Content, (size_t)message->Content.Length);
        Element* root = yb_root_object();
        yb_bool(root, "ok", rc == WRTC_OK);
        if (rc != WRTC_OK) yb_str(root, "code", (char*)wrtc_error_text(rc));
        respond(message, root, rc == WRTC_OK ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST);
        free(buf);
        return;
    }
    if (rc != WRTC_OK || t <= 0) { free(buf); fail(message, HTTP_STATUS_BAD_REQUEST, client_offer ? "offer refused" : "could not produce the offer", rc != WRTC_OK ? rc : t); return; }
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_str(root, "sdp", buf);
    free(buf);
    respond(message, root, HTTP_STATUS_OK);
}

static void route_candidate(Message* message, Session* s)
{
    char line[600];
    size_t n = message->Content.Length < (int)sizeof line - 1 ? (size_t)message->Content.Length : sizeof line - 1;
    memcpy(line, message->Content.Content ? message->Content.Content : "", n);
    line[n] = 0;
    while (n && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' ')) line[--n] = 0;
    int rc = wrtc_connection_remote_candidate(s->c, n ? line : NULL);
    Element* root = yb_root_object();
    /* a candidate the stack does not use (TCP, mDNS) is not a client error */
    yb_bool(root, "ok", rc == WRTC_OK || rc == WRTC_ERROR_SUPPORT);
    if (rc != WRTC_OK) yb_str(root, "code", (char*)wrtc_error_text(rc));
    respond(message, root, rc == WRTC_OK || rc == WRTC_ERROR_SUPPORT ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST);
}

static void route_candidates(Message* message, Session* s)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    Element* arr = yb_array(root, "candidates");
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < s->n_cands; i++) yb_array_str(arr, s->cands[i]);
    yb_bool(root, "end", s->cands_end);
    thread_mutex_unlock_inline(&G.lock);
    respond(message, root, HTTP_STATUS_OK);
}

static void put_counters(Element* o, const FragContinuousCounters* x)
{
    const FragRecordingCounters* c = &x->ct;
    /* 8.9 */
    yb_int(o, "parts", x->parts);
    yb_int(o, "partsPublished", x->parts_published);
    yb_int(o, "parameterChanges", x->param_changes);
    yb_int(o, "queueDropped", x->dropped_queue);
    yb_int(o, "queueMax", x->queue_max);
    yb_int(o, "callMaxUs", x->call_max_us);
    yb_int(o, "received", c->received);
    yb_int(o, "recorded", c->recorded);
    yb_int(o, "beforeKeyframe", c->before_key);
    yb_int(o, "outOfOrder", c->out_of_order);
    yb_int(o, "afterStop", c->after_stop);
    yb_int(o, "keyframes", c->key_count);
    yb_int(o, "segments", c->segment_count);
    yb_int(o, "bytes", c->bytes);
    yb_int(o, "writeMaxUs", c->write_max_us);
    yb_int(o, "width", c->width);
    yb_int(o, "height", c->height);
    yb_num(o, "fps", c->qps, 2);
    yb_int(o, "durationMs", (long long)(c->duration_us / 1000));
    yb_bool(o, "stoppedByParameters", c->stopped_by_params);
    yb_bool(o, "failed", c->failed);
    /* 8.6 */
    yb_int(o, "audioReceived", c->audio_received);
    yb_int(o, "audioRecorded", c->audio_recorded);
    yb_int(o, "audioWithoutReference", c->audio_no_reference);
    yb_int(o, "audioLate", c->audio_late);
    yb_int(o, "audioErrors", c->audio_errors);
    yb_int(o, "audioSilenceMs", c->audio_silence_ms);
    yb_int(o, "audioDurationMs", (long long)(c->audio_duration_us / 1000));
}

/* A recording that went on in other folders: the falls of the media process, and where its pieces are. */
static void put_interruptions(Element* o, const char* name, int part_ms, const MediaSinkStatus* k)
{
    yb_int(o, "interruptions", k->Falls);
    if (!k->Falls && k->Recording.pieces < 2) return;
    if (k->Falls)
    {
        yb_int(o, "recoveredParts", k->Recovered);
        yb_int(o, "recoveredMs", k->RecoveredMs);
        yb_int(o, "framesLost", k->Dropped);
    }
    Element* a = yb_array(o, "files");
    char piece[96], path[1200];
    for (int i = 0; i == 0 || i < k->Recording.pieces; i++)
    {
        frag_continuous_piece(piece, sizeof piece, name, i);
        snprintf(path, sizeof path, "%s/%s", G.root, piece);
        if (gw_dir_exists(path)) yb_array_str(a, piece);             /* a fall before the first frame leaves none */
    }
}

static void route_state(Message* message, Session* s)
{
    WrtcConnectionStats st;
    int has = wrtc_connection_stats(s->c, &st) == WRTC_OK;
    MediaSourceStatus m;
    media_link_source_status(s->media, &m);
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_int(root, "id", s->id);
    yb_str(root, "state", (char*)wrtc_connection_state_text(wrtc_connection_state(s->c)));
    thread_mutex_lock_inline(&G.lock);
    yb_bool(root, "connected", s->connected);
    yb_bool(root, "channelOpen", s->channel_open);
    yb_int(root, "messages", s->messages);
    yb_bool(root, "recovering", s->recovering);
    yb_str(root, "recoverReason", s->recover_reason);
    yb_str(root, "media", s->media_down || s->rec_down ? "recovering" : "ok");
    yb_int(root, "mediaRecoveries", s->media_recoveries);
    yb_int(root, "cameraReopens", m.Reopens);
    yb_bool(root, "softwareEncoder", m.Software);
    yb_int(root, "aiResults", s->ai_results);
    yb_int(root, "echoes", s->echoes);
    if (s->track >= 0)
    {
        Element* v = yb_object(root, "video");
        yb_str(v, "id", s->video);
        yb_int(v, "profile", s->profile);
        yb_int(v, "fileRateBps", s->opened.SourceBps);
        yb_bool(v, "sending", s->sending);
        yb_int(v, "frames", s->frames);
        yb_int(v, "keyframes", s->keyframes);
        yb_int(v, "bytes", s->bytes);
        yb_int(v, "objects", s->objects);
        yb_int(v, "loops", s->epoch);
        yb_int(v, "failures", s->failures + m.Failures);
        yb_int(v, "keyframeRequests", s->plis);
        yb_str(v, "mode", s->live ? "live" : "file");
        if (s->live)
        {
            Element* a = yb_object(v, "live");
            yb_str(a, "encoder", m.Backend[0] ? m.Backend : s->opened.Backend);
            yb_int(a, "width", s->w);
            yb_int(a, "height", s->h);
            yb_int(a, "fps", s->fps);
            yb_bool(a, "camera", s->camera);
            yb_int(a, "encoded", s->encoded);
            yb_bool(a, "forwarding", (m.Backend[0] ? m.Work : s->opened.Work) == MEDIA_WORK_FORWARD);
            yb_int(a, "forwarded", s->forwarded);
            yb_int(a, "encoderRateBps", m.EncoderBps);
            yb_int(a, "encoderCeilingBps", s->tune.BitrateMax);
            yb_int(a, "connectionRateBps", s->target_rate);
            yb_int(a, "rateChanges", m.RateChanges);
            yb_int(a, "rateFailures", m.RateFailures);
            yb_int(a, "requestsServed", m.KeysServed);
            yb_int(a, "keyLatencyMaxUs", (long long)m.KeyLatencyMaxUs);
            yb_int(a, "keyLatencyAvgUs", m.KeysServed ? (long long)(m.KeyLatencySumUs / m.KeysServed) : 0);
            yb_int(a, "periodicKeyframes", m.KeysPeriodic);
        }
    }
    if (s->meta.N > 0)
    {
        Element* mt = yb_object(root, "metadata");
        yb_int(mt, "subtitles", s->meta.Subtitles);
        yb_int(mt, "objects", s->meta.Objects);
        yb_int(mt, "badLines", s->meta.BadLines);
        yb_int(mt, "subtitlesSent", s->meta_subtitles);
        yb_int(mt, "boxesSent", s->meta_boxes);
        yb_int(mt, "failures", s->meta_failures);
        yb_int(mt, "expired", s->meta_expired);
        yb_int(mt, "epoch", (long long)s->meta_epoch);
    }
    if (s->track_audio >= 0)
    {
        Element* a = yb_object(root, "audio");
        yb_int(a, "sent", s->audio_sent);
        yb_int(a, "failures", s->audio_failures);
        yb_int(a, "dropped", s->audio_dropped);
        yb_int(a, "queueMax", s->audio_queue_max);
        yb_int(a, "delayMaxMs", s->audio_delay_max / 1000);
        yb_int(a, "opus", m.AudioPackets);
        yb_int(a, "errors", m.AudioErrors);
        yb_int(a, "gapsMs", m.AudioGapsMs);
    }
    if (s->receive) yb_bool(root, "receiving", 1);
    if (s->track_rx >= 0 && s->rec_name[0])
    {
        Element* g = yb_object(root, "recording");
        yb_str(g, "name", s->rec_name);
        yb_str(g, "format", s->rec_hls ? "hls" : "mp4");
        if (s->rec_disk_closed) yb_str(g, "closedBy", "disk-full");
        else if (s->rec_lost) yb_str(g, "closedBy", "media-process");
        yb_int(g, "keyframeRequests", s->rec_requests);
        yb_int(g, "failedRequests", s->rec_failed_requests);
        MediaSinkStatus k = s->rec_st;
        if (s->sink) media_link_sink_status(s->sink, &k);
        put_interruptions(g, s->rec_name, s->rec_part_ms, &k);
        put_counters(g, &k.Recording);
    }
    thread_mutex_unlock_inline(&G.lock);
    if (has)
    {
        yb_int(root, "dtls", st.dtls_state);
        yb_bool(root, "dtlsClient", st.dtls_client);
        yb_bool(root, "controlling", st.controlando);
        yb_int(root, "rttUs", st.rtt_us);
        yb_int(root, "rateBps", st.rate_bps);
        yb_int(root, "datagramsReceived", st.datagrams_received);
        yb_int(root, "datagramsSent", st.datagrams_sent);
        yb_int(root, "remotesIgnored", st.ice.remotes_ignored);
        if (s->track >= 0 && s->track < st.n_tracks)
        {
            const WrtcTrackStats* t = &st.tracks[s->track];
            Element* v = yb_object(root, "rtp");
            yb_str(v, "codec", t->codec);
            yb_int(v, "packets", t->packets_sent);
            yb_int(v, "retransmissions", t->resends);
            yb_int(v, "nacks", t->nacks_received);
            yb_int(v, "plis", t->plis_received);
        }
        if (s->track_rx >= 0 && s->track_rx < st.n_tracks)
        {
            const WrtcTrackStats* t = &st.tracks[s->track_rx];
            Element* v = yb_object(root, "rtpReceived");
            yb_str(v, "codec", t->codec);
            yb_int(v, "packets", t->packets_received);
            yb_int(v, "frames", t->frames_received);
            yb_int(v, "lost", t->lost_count);
            yb_int(v, "nacks", t->nacks_sent);
            yb_int(v, "plis", t->plis_sent);
        }
    }
    respond(message, root, HTTP_STATUS_OK);
}

static void route_overview(Message* message)
{
    int open = 0;
    const WrtcCounter* alive = wrtc_counter_find("WrtcConnection");
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_bool(root, "active", G.ready);
    yb_int(root, "liveConnections", alive ? (int)wrtc_counter_live(alive) : 0);
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < RT_MAX_SESSIONS; i++) open += G.s[i].used;
    yb_int(root, "sessions", open);
    /* the closed recordings, from the oldest kept to the newest */
    Element* arr = yb_array(root, "recordings");
    int start = G.n_recorded > RT_MAX_RECORDED ? G.n_recorded - RT_MAX_RECORDED : 0;
    for (int i = start; i < G.n_recorded; i++)
    {
        const Recorded* g = &G.recorded[i % RT_MAX_RECORDED];
        Element* o = yb_array_object(arr);
        yb_str(o, "name", g->name);
        yb_str(o, "format", g->hls ? "hls" : "mp4");
        yb_bool(o, "published", g->published);
        yb_int(o, "keyframeRequests", g->requests);
        yb_int(o, "closeUs", g->close_us);
        put_interruptions(o, g->name, g->part_ms, &g->st);
        put_counters(o, &g->ct);
    }
    thread_mutex_unlock_inline(&G.lock);
    respond(message, root, HTTP_STATUS_OK);
}

Element* rtv_realtime_route(Message* message)
{
    if (!message) return 0;
    if (!G.ready) { fail(message, HTTP_STATUS_SERVICE_UNAVAILABLE, "realtime is off", 0); return 0; }
    int base = -1;
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 8 && memcmp(s->Content, "realtime", 8) == 0) { base = i; break; }
    }
    char action[32], ids[16];
    route_part(message, base + 1, action, sizeof action);
    route_part(message, base + 2, ids, sizeof ids);
    if (base < 0 || !action[0]) { fail(message, HTTP_STATUS_BAD_REQUEST, "invalid route", 0); return 0; }
    if (!strcmp(action, "session")) { route_create(message); return 0; }
    if (!strcmp(action, "state") && !ids[0]) { route_overview(message); return 0; }
    int id = atoi(ids);
    Session* s = id > 0 ? take_session(id) : NULL;
    if (!s) { fail(message, HTTP_STATUS_NOT_FOUND, "unknown session", 0); return 0; }
    if (!strcmp(action, "offer")) route_sdp(message, s, 1, 0);
    else if (!strcmp(action, "server-offer")) route_sdp(message, s, 0, 1);
    else if (!strcmp(action, "answer")) route_sdp(message, s, 0, 0);
    else if (!strcmp(action, "candidate")) route_candidate(message, s);
    else if (!strcmp(action, "candidates")) route_candidates(message, s);
    else if (!strcmp(action, "state")) route_state(message, s);
    else if (!strcmp(action, "close"))
    {
        thread_mutex_lock_inline(&G.lock);
        s->close = 1;
        thread_mutex_unlock_inline(&G.lock);
        Element* root = yb_root_object();
        yb_bool(root, "ok", 1);
        respond(message, root, HTTP_STATUS_OK);
    }
    else fail(message, HTTP_STATUS_BAD_REQUEST, "unknown action", 0);
    release_use(s);
    return 0;
}
