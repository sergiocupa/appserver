//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  The server's side of the media work (see media_link.h).

#include "media_link.h"
#include "media_jobs.h"
#include "media_tasks.h"
#include "appserver_log.h"
#include "gw_base.h"
#include "gw_path.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <string.h>

struct MediaStream
{
    MediaStream*      next;
    MediaLink*        link;
    uint32_t          id;
    uint32_t          key;              /* the first id: the same all along (incidents) */
    int               sink;
    MediaStreamEvents ev;
    MediaSourceParams sp;               /* kept up to date: what to open again */
    MediaSinkParams   kp;
    int               sent;             /* the generation of the process that got the opening (0 = none) */
    int               opened, was_open; /* in this generation; ever */
    int               closed, lost, leaving;
    int               calling;          /* callbacks running */
    MediaOpened       info;
    int64_t           last_pts, last_source, last_capture;
    int               has_last;
    MediaSourceStatus source, before;   /* before: counters of the lives that ended */
    MediaSinkStatus   recording, kept;  /* kept: like 'before' */
    int               unfinished;       /* a recording cut by a fall: only the next process publishes it */
    uint64_t          heard;            /* last message, or the opening order */
    uint64_t          left_at;          /* asked to close */
    int               retry, tries;     /* opened again alone, waiting for the answer; camera refused so far */
    uint64_t          again_at;         /* open again at (0 = no) */
};

struct MediaLink
{
    MediaSupervisor* proc;              /* NULL = the work is here, in 'jobs' */
    MediaJobs*       jobs;
    MediaTasks*      tasks;
    MediaIncidents*  incidents;
    xmutex_t         lock;              /* the streams; never held during a callback */
    MediaStream*     first;
    uint32_t         last_id;
    int              generation;        /* of the process that is up; 0 = none */
    uint64_t         stall_us;
    xmutex_t         removing;          /* one removal of a codec at a time */
    char             blocked[16][32];   /* codec modules taken out: each new process is told first. With 'lock' */
    int              n_blocked;
};

#define REOPEN_US       2000000u        /* for a stuck source opened again to answer (a camera: three times this) */
#define SLOW_US         15000000u       /* camera being opened again, or the openings after a restart */
#define LEAVE_US        5000000u        /* for a source to close */
#define CAMERA_AGAIN_US 1000000u        /* the system may take a while to free the camera of a dead process */
#define CAMERA_AGAIN    8
#define UNFINISHED_US   40000000u       /* for a process to come back and publish a recording that is closing (D6: up to 30 s) */

static MediaLink* g_server;
MediaLink* media_link_server(void) { return g_server; }
void media_link_server_set(MediaLink* l) { g_server = l; }

// ---- sending -----------------------------------------------------------------------------------

static int deliver(MediaLink* l, int type, uint32_t id, const void* data, uint32_t n)
{
    return l->proc ? media_supervisor_send(l->proc, type, id, data, n) : media_jobs_handle(l->jobs, type, id, (const uint8_t*)data, n);
}

static void tell_blocked(MediaLink* l, const char* module, int on)
{
    MediaCodecAsk a;
    memset(&a, 0, sizeof a);
    a.On = on;
    snprintf(a.Module, sizeof a.Module, "%s", module);
    deliver(l, LINK_CODEC_BLOCK, 0, &a, sizeof a);
}

/* What everything uses when no codec is named: H.264, and for the sound AAC (files) and Opus (real time).
 * Loaded from the start, and again each time the process starts, unless it was removed. The others wait for
 * the first request. With the lock. */
static void load_default(MediaLink* l)
{
    static const struct { int Codec; const char* Module; } D[] = {
        { MEDIA_CODEC_H264, "codec_h264" }, { MEDIA_CODEC_AAC, "codec_aac" }, { MEDIA_CODEC_OPUS, "codec_opus" } };
    for (int d = 0; d < (int)(sizeof D / sizeof D[0]); d++)
    {
        int out = 0;
        for (int i = 0; i < l->n_blocked; i++) out |= !strcmp(l->blocked[i], D[d].Module);
        if (!out) deliver(l, LINK_CODEC_DEFAULT, 0, &D[d].Codec, sizeof D[d].Codec);
    }
}

/* A session is stuck: the process ends for it, and not for the files being prepared. */
static void restart_process(MediaLink* l, const char* why)
{
    media_tasks_excuse(l->tasks);
    media_supervisor_restart(l->proc, why);
}

static int  task_deliver(void* user, int type, uint32_t id, const void* data, uint32_t n) { return deliver((MediaLink*)user, type, id, data, n); }
static void task_restart(void* user, const char* why) { media_supervisor_restart(((MediaLink*)user)->proc, why); }

/* With the lock. Each process gets the opening once. */
static int send_open(MediaLink* l, MediaStream* s)
{
    if (!l->generation || s->sent == l->generation || (s->leaving && !s->unfinished) || s->lost) return 0;
    s->kp.RecoverOnly = s->leaving;
    if (s->was_open && !s->sink)
    {
        s->sp.Silent = 1;
        if (s->has_last)
        {
            int64_t gone = (int64_t)wrtc_now_us() - s->last_capture;
            s->sp.StartUs = s->last_source;
            s->sp.BaseUs = s->last_pts + (gone > 0 ? gone : 0) + 1000;
        }
    }
    s->opened = 0;
    s->closed = 0;
    if (!deliver(l, s->sink ? LINK_SINK_OPEN : LINK_SOURCE_OPEN, s->id, s->sink ? (void*)&s->kp : (void*)&s->sp, s->sink ? sizeof s->kp : sizeof s->sp)) return 0;
    s->sent = l->generation;
    s->heard = wrtc_now_us();
    s->again_at = 0;
    return 1;
}

static void add_sink(MediaSinkStatus* a, const MediaSinkStatus* b)
{
    FragRecordingCounters* x = &a->Recording.ct;
    const FragRecordingCounters* y = &b->Recording.ct;
#define SUM(f) a->f += b->f
    SUM(Recovered); SUM(RecoveredFrames); SUM(RecoveredMs); SUM(Dropped); SUM(KeyRequests); SUM(Images); SUM(ImagesDropped); SUM(DecodeErrors);
    SUM(Recording.parts); SUM(Recording.parts_published); SUM(Recording.param_changes); SUM(Recording.dropped_queue);
#undef SUM
#define SUM(f) x->f += y->f
    SUM(received); SUM(recorded); SUM(before_key); SUM(out_of_order); SUM(after_stop); SUM(key_count); SUM(segment_count); SUM(bytes); SUM(duration_us);
    SUM(audio_received); SUM(audio_recorded); SUM(audio_no_reference); SUM(audio_late); SUM(audio_errors); SUM(audio_silence_ms); SUM(audio_duration_us);
#undef SUM
#define MAX(f) if (b->f > a->f) a->f = b->f
    MAX(Falls); MAX(CloseUs); MAX(Recording.pieces); MAX(Recording.queue_max); MAX(Recording.call_max_us); MAX(Recording.ct.write_max_us);
#undef MAX
    a->Published |= b->Published;
    x->failed |= y->failed;
    x->stopped_by_params |= y->stopped_by_params;
    if (y->width) { x->width = y->width; x->height = y->height; x->qps = y->qps; }
}

/* With the lock. */
static void sink_total(const MediaStream* s, MediaSinkStatus* out)
{
    *out = s->kept;
    add_sink(out, &s->recording);
    out->Published |= out->Recovered > 0;
}

/* With the lock: the work starts its counters from zero; what they had is kept. */
static void carry(MediaStream* s)
{
    MediaSinkStatus* c = &s->kept;
    add_sink(c, &s->recording);
    memset(&s->recording, 0, sizeof s->recording);
    MediaSourceStatus* a = &s->before, * b = &s->source;
    a->Reopens += b->Reopens;           b->Reopens = 0;
#define SUM(f) a->f += b->f; b->f = 0
    SUM(Frames); SUM(KeyFrames); SUM(Bytes); SUM(Failures); SUM(Dropped); SUM(Loops); SUM(RateChanges); SUM(RateFailures);
    SUM(KeysServed); SUM(KeysPeriodic); SUM(KeyLatencySumUs); SUM(AudioPackets); SUM(AudioErrors); SUM(AudioGapsMs); SUM(Images); SUM(ImagesDropped);
#undef SUM
    if (b->KeyLatencyMaxUs > a->KeyLatencyMaxUs) a->KeyLatencyMaxUs = b->KeyLatencyMaxUs;
    b->KeyLatencyMaxUs = 0;
}

static void affected(MediaLink* l, const MediaStream* s)
{
    const char* backend = s->source.Backend[0] ? s->source.Backend : s->info.Backend;
    int source = !s->sink, encodes = source && s->was_open && s->info.Work == MEDIA_WORK_ENCODE;
    MediaAffected a = { s->key, source ? "source" : "recording", source ? s->sp.Tag : s->kp.Tag,
                        !source ? s->kp.Folder : s->sp.Path[0] ? s->sp.Path : s->sp.Device[0] ? s->sp.Device : "camera",
                        media_codec_name((MediaCodec)(source ? s->sp.Codec ? s->sp.Codec : MEDIA_CODEC_H264 : s->kp.Codec ? s->kp.Codec : MEDIA_CODEC_H264)),
                        !source ? "" : !s->was_open ? "opening" : encodes ? "encode" : s->info.Work == MEDIA_WORK_COPY ? "copy" : "forward",
                        encodes ? backend : "" };
    media_incident_affected(l->incidents, &a);
    if (!s->was_open) media_incidents_result(l->incidents, s->key, MEDIA_BACK_NO);      /* the opening is not tried again */
}

static void order(MediaStream* s, int type, const void* data, uint32_t n)
{
    if (s->sent && s->sent == s->link->generation) deliver(s->link, type, s->id, data, n);
}

// ---- what comes --------------------------------------------------------------------------------

static MediaStream* hold(MediaLink* l, uint32_t id)
{
    for (MediaStream* s = l->first; s; s = s->next) if (s->id == id) { s->calling++; return s; }
    return NULL;
}

static void let_go(MediaLink* l, MediaStream* s)
{
    thread_mutex_lock_inline(&l->lock);
    s->calling--;
    thread_mutex_unlock_inline(&l->lock);
}

static void take(MediaLink* l, int type, uint32_t id, const uint8_t* head, uint32_t hn, const uint8_t* data, uint32_t n)
{
    MediaLinkState told = MEDIA_LINK_SOURCE;
    char why[200] = "";
    int tell = 0, restart = 0;
    if (type >= LINK_TASK_INFO) { media_tasks_take(l->tasks, type, id, head, hn); return; }
    thread_mutex_lock_inline(&l->lock);
    MediaStream* s = hold(l, id);
    if (!s) { thread_mutex_unlock_inline(&l->lock); return; }
    s->heard = wrtc_now_us();
    int quiet = s->leaving;
    switch (type)
    {
    case LINK_OPENED:
        if (hn != sizeof s->info) break;
        memcpy(&s->info, head, hn);
        if (s->was_open && s->info.Result != MEDIA_OPEN_OK && !s->sink && s->sp.Camera && s->tries < CAMERA_AGAIN)
        {
            /* held by the stuck stream: only the end of the process frees it. By a process that has just
             * ended: a matter of time */
            s->tries++;
            if (s->retry) restart = 1; else s->again_at = s->heard + CAMERA_AGAIN_US;
            snprintf(why, sizeof why, "session %s is stuck and holds the camera", s->sp.Tag);
            break;
        }
        s->opened = 1;
        s->retry = 0;
        s->unfinished = 0;
        if (s->was_open)
        {
            tell = 1;
            told = s->info.Result == MEDIA_OPEN_OK ? MEDIA_LINK_BACK : MEDIA_LINK_LOST;
            s->lost = told == MEDIA_LINK_LOST;
            media_incidents_result(l->incidents, s->key, s->lost ? MEDIA_BACK_NO : MEDIA_BACK_YES);
            if (!s->lost) s->tries = 0;
            snprintf(why, sizeof why, "%s", s->info.Error);
        }
        else if (s->info.Result == MEDIA_OPEN_OK) s->was_open = 1;
        break;
    case LINK_VIDEO:
        if (hn == sizeof(MediaVideoHead))
        {
            MediaVideoHead h;
            memcpy(&h, head, hn);
            /* with B frames the last one to arrive is not the furthest */
            if (s->has_last && s->sp.Mode == MEDIA_SOURCE_COPY && h.PtsUs < s->last_pts) break;
            s->has_last = 1;
            s->last_pts = h.PtsUs;
            s->last_source = h.SourceUs;
            s->last_capture = h.CaptureUs;
            s->sp.Epoch = h.Epoch;
        }
        break;
    case LINK_SOURCE_STATUS:
        if (hn == sizeof s->source)
        {
            int before = s->source.State;
            memcpy(&s->source, head, hn);
            tell = before != s->source.State;
            snprintf(why, sizeof why, "%s", s->source.Reason);
        }
        break;
    case LINK_SINK_STATUS:
        if (hn == sizeof s->recording) memcpy(&s->recording, head, hn);
        break;
    case LINK_CLOSED:
        if (hn == sizeof s->recording) memcpy(&s->recording, head, hn);
        s->closed = 1;
        break;
    default: break;
    }
    thread_mutex_unlock_inline(&l->lock);

    if (!quiet)
    {
        if (type == LINK_VIDEO && hn == sizeof(MediaVideoHead) && s->ev.OnVideo)
        { MediaVideoHead h; memcpy(&h, head, hn); s->ev.OnVideo(s->ev.User, &h, data, n); }
        if (type == LINK_AUDIO && hn == sizeof(MediaAudioHead) && s->ev.OnAudio)
        { MediaAudioHead h; memcpy(&h, head, hn); s->ev.OnAudio(s->ev.User, &h, data, n); }
        if (type == LINK_IMAGE && hn == sizeof(MediaImageHead) && s->ev.OnImage)
        { MediaImageHead h; memcpy(&h, head, hn); s->ev.OnImage(s->ev.User, &h, data, n); }
        if (type == LINK_WANTS_KEY && s->ev.OnWantsKey) s->ev.OnWantsKey(s->ev.User);
        if (tell && s->ev.OnState) s->ev.OnState(s->ev.User, told, why);
    }
    let_go(l, s);
    if (restart) restart_process(l, why);
}

/* Through the channel a message comes in one piece: its type says how much of it is the head. */
static void on_message(void* user, int type, uint32_t id, const uint8_t* d, uint32_t n)
{
    uint32_t head = type == LINK_VIDEO ? sizeof(MediaVideoHead) : type == LINK_AUDIO ? sizeof(MediaAudioHead) : type == LINK_IMAGE ? sizeof(MediaImageHead) : n;
    if (n >= head) take((MediaLink*)user, type, id, d, head, d + head, n - head);
}

static int from_jobs(void* user, int type, uint32_t id, const void* head, uint32_t hn, const void* data, uint32_t n, uint32_t pending_max)
{
    (void)pending_max;
    take((MediaLink*)user, type, id, (const uint8_t*)head, hn, (const uint8_t*)data, n);
    return 1;
}

static void on_process(void* user, int up, int generation)
{
    MediaLink* l = (MediaLink*)user;
    if (up)                             /* before any work gets there */
    {
        thread_mutex_lock_inline(&l->lock);
        for (int i = 0; i < l->n_blocked; i++) tell_blocked(l, l->blocked[i], 1);
        load_default(l);
        thread_mutex_unlock_inline(&l->lock);
    }
    media_tasks_process(l->tasks, up ? generation : 0);
    thread_mutex_lock_inline(&l->lock);
    l->generation = up ? generation : 0;
    for (MediaStream* s = l->first; s; s = s->next)
    {
        if (up) { send_open(l, s); continue; }
        if (s->sent && !s->closed && !s->lost && !s->leaving) affected(l, s);
        s->opened = s->retry = 0;
        s->again_at = 0;
        if (s->sink && s->kp.Folder[0] && s->was_open && !s->closed && !s->lost)
        {
            s->unfinished = 1;
            s->kp.Falls++;
        }
        carry(s);
        if (s->sink) s->kp.Pieces = s->kept.Recording.pieces;
    }
    thread_mutex_unlock_inline(&l->lock);
    if (up) return;
    /* tells one at a time, without the lock. The list may change meanwhile: by id, from the newest down */
    for (uint32_t below = UINT32_MAX; ; )
    {
        MediaStream* s = NULL;
        thread_mutex_lock_inline(&l->lock);
        for (MediaStream* k = l->first; k; k = k->next)
            if (k->id < below && k->was_open && !k->leaving && !k->lost && (!s || k->id > s->id)) s = k;
        if (s)
        {
            below = s->id;
            s->calling++;
        }
        thread_mutex_unlock_inline(&l->lock);
        if (!s) return;
        if (s->ev.OnState) s->ev.OnState(s->ev.User, MEDIA_LINK_DOWN, "the media process fell");
        let_go(l, s);
    }
}

/* The sources that stopped giving signs of life. Supervisor's thread. */
static void on_tick(void* user)
{
    MediaLink* l = (MediaLink*)user;
    char why[160] = "";
    for (;;)
    {
        MediaStream* stuck = NULL;
        uint32_t old = 0;
        double quiet_s = 0;
        thread_mutex_lock_inline(&l->lock);
        uint64_t now = wrtc_now_us();
        for (MediaStream* s = l->first; s && !stuck && !why[0]; s = s->next)
        {
            if (s->sink || s->lost || !s->sent || s->sent != l->generation) continue;
            int64_t quiet = (int64_t)(now - s->heard);
            if (s->leaving)
            {
                if (!s->closed && s->left_at && (int64_t)(now - s->left_at) > (int64_t)LEAVE_US) snprintf(why, sizeof why, "session %s did not close", s->sp.Tag);
            }
            else if (!s->was_open) continue;                /* being opened: whoever opens it has a time limit */
            else if (s->again_at)
            {
                if ((int64_t)(now - s->again_at) >= 0) { s->sent = 0; send_open(l, s); }
            }
            else if (!s->opened)
            {
                if (quiet > (int64_t)(s->retry ? (s->sp.Camera ? 3 * REOPEN_US : REOPEN_US) : SLOW_US)) snprintf(why, sizeof why, "session %s could not be opened again", s->sp.Tag);
            }
            else if (quiet > (int64_t)(s->source.State == MEDIA_SRC_RECOVERING && l->stall_us < SLOW_US ? SLOW_US : l->stall_us))
            {
                /* the thread cannot be ended from outside: another one takes its place, with another id */
                old = s->id;
                s->id = ++l->last_id;
                s->retry = 1;
                s->sent = 0;
                carry(s);
                s->calling++;
                stuck = s;
                deliver(l, LINK_CLOSE, old, NULL, 0);
                app_log(APPLOG_ERROR, "media", s->sp.Tag, s->sp.Camera ? "camera" : s->sp.Path, "stuck: no sign of life for %.1f s; opening it again\n", (double)quiet / 1e6);
                quiet_s = (double)quiet / 1e6;
            }
        }
        thread_mutex_unlock_inline(&l->lock);
        if (!stuck) break;
        char text[160], incident[32];
        MediaSupervisorInfo f;
        media_supervisor_info(l->proc, &f);
        media_supervisor_dump(l->proc);
        snprintf(text, sizeof text, "session %s gave no sign of life for %.1f s", stuck->sp.Tag, quiet_s);
        MediaIncidentCause c = { "session", text, f.Pid, f.Generation, f.Failures, 0, f.UpSeconds, f.Pool, f.Instances };
        media_incident_begin(l->incidents, &c, incident);
        affected(l, stuck);
        if (incident[0]) app_log(APPLOG_ERROR, "media", stuck->sp.Tag, NULL, "incident %s: %s\n", incident, text);
        if (stuck->ev.OnState) stuck->ev.OnState(stuck->ev.User, MEDIA_LINK_DOWN, "the session stopped");
        thread_mutex_lock_inline(&l->lock);
        send_open(l, stuck);
        stuck->calling--;
        thread_mutex_unlock_inline(&l->lock);
    }
    if (why[0]) restart_process(l, why);
}

// ---- link --------------------------------------------------------------------------------------

MediaLink* media_link_create(const MediaSupervisorConfig* process)
{
    MediaLink* l = (MediaLink*)GW_CALLOC(1, sizeof *l);
    if (!l) return NULL;
    thread_mutex_init_inline(&l->lock);
    thread_mutex_init_inline(&l->removing);
    if (process) l->incidents = media_incidents_create(process->IncidentDir);
    MediaTasksHost th = { task_deliver, task_restart, process != NULL, l, l->incidents };
    l->tasks = media_tasks_create(&th);
    if (!l->tasks) { media_incidents_destroy(l->incidents); thread_mutex_destroy_inline(&l->removing); thread_mutex_destroy_inline(&l->lock); GW_FREE(l); return NULL; }
    if (process)
    {
        MediaSupervisorConfig c = *process;
        c.OnState = on_process;
        c.OnMessage = on_message;
        c.OnTick = on_tick;
        l->stall_us = (uint64_t)(c.SessionStallMs > 0 ? c.SessionStallMs : media_supervisor_config_default().SessionStallMs) * 1000u;
        c.User = l;
        c.Incidents = l->incidents;
        l->proc = media_supervisor_create(&c);
    }
    if (!l->proc)
    {
        l->jobs = media_jobs_create(from_jobs, l);
        l->generation = 1;
        if (process)                    /* the executable is missing: everything here */
        {
            media_tasks_destroy(l->tasks);
            th.Separate = 0;
            th.Incidents = NULL;
            media_incidents_destroy(l->incidents);
            l->incidents = NULL;
            l->tasks = media_tasks_create(&th);
        }
        if (!l->jobs || !l->tasks) { media_jobs_destroy(l->jobs); media_tasks_destroy(l->tasks); thread_mutex_destroy_inline(&l->removing); thread_mutex_destroy_inline(&l->lock); GW_FREE(l); return NULL; }
        load_default(l);
    }
    return l;
}

void media_link_destroy(MediaLink* l)
{
    if (!l) return;
    while (l->first) media_link_close(l->first, NULL, 3000);
    media_tasks_close(l->tasks);
    media_supervisor_destroy(l->proc);          /* these two still deliver to the tasks until they stop */
    media_jobs_destroy(l->jobs);
    media_tasks_destroy(l->tasks);
    media_incidents_destroy(l->incidents);
    thread_mutex_destroy_inline(&l->removing); thread_mutex_destroy_inline(&l->lock);
    GW_FREE(l);
}

MediaIncidents* media_link_incidents(MediaLink* l) { return l ? l->incidents : NULL; }
int media_link_separate(MediaLink* l) { return l && l->proc; }
void media_link_fault(MediaLink* l, const char* name) { if (l && l->proc) media_supervisor_send(l->proc, MEDIA_MSG_FAULT, 0, name, (uint32_t)strlen(name) + 1); }
void media_link_info(MediaLink* l, MediaSupervisorInfo* out) { media_supervisor_info(l ? l->proc : NULL, out); }

// ---- streams -----------------------------------------------------------------------------------

static MediaStream* open_stream(MediaLink* l, const MediaSourceParams* sp, const MediaSinkParams* kp, const MediaStreamEvents* ev, MediaOpened* out, int timeout_ms)
{
    MediaOpened o;
    memset(&o, 0, sizeof o);
    o.Result = MEDIA_OPEN_NO_ANSWER;
    snprintf(o.Error, sizeof o.Error, "the media process is not available");
    MediaStream* s = l ? (MediaStream*)GW_CALLOC(1, sizeof *s) : NULL;
    if (s)
    {
        s->link = l;
        s->sink = kp != NULL;
        if (kp) s->kp = *kp; else s->sp = *sp;
        if (ev) s->ev = *ev;
        thread_mutex_lock_inline(&l->lock);
        s->id = s->key = ++l->last_id;
        s->next = l->first;
        l->first = s;
        send_open(l, s);
        thread_mutex_unlock_inline(&l->lock);
        int ok = 0, over = 0;
        for (uint64_t end = wrtc_now_us() + (uint64_t)timeout_ms * 1000u; !over; )
        {
            thread_mutex_lock_inline(&l->lock);
            if (s->opened) { o = s->info; ok = o.Result == MEDIA_OPEN_OK; over = 1; }
            else if (s->sent && s->sent != l->generation)
            {
                /* it fell with this in hand: not tried again, or a file that kills it would do so for ever */
                s->leaving = 1;
                snprintf(o.Error, sizeof o.Error, "the media process fell while opening");
                over = 1;
            }
            else if (wrtc_now_us() >= end)
            {
                if (s->sent) snprintf(o.Error, sizeof o.Error, "the media process did not answer in %d ms", timeout_ms);
                over = 1;
            }
            thread_mutex_unlock_inline(&l->lock);
            if (!over) xsleep_ms(2);
        }
        if (!ok) { media_link_close(s, NULL, o.Result == MEDIA_OPEN_NO_ANSWER ? 0 : 1000); s = NULL; }
    }
    if (out) *out = o;
    return s;
}

MediaStream* media_link_source_open(MediaLink* l, const MediaSourceParams* p, const MediaStreamEvents* ev, MediaOpened* out, int timeout_ms)
{
    return open_stream(l, p, NULL, ev, out, timeout_ms);
}

MediaStream* media_link_sink_open(MediaLink* l, const MediaSinkParams* p, const MediaStreamEvents* ev, MediaOpened* out, int timeout_ms)
{
    return open_stream(l, NULL, p, ev, out, timeout_ms);
}

#define WITH(s, code) do { if (!(s)) break; thread_mutex_lock_inline(&(s)->link->lock); { code } thread_mutex_unlock_inline(&(s)->link->lock); } while (0)

void media_link_play(MediaStream* s)     { WITH(s, s->sp.Paused = 0; order(s, LINK_PLAY, NULL, 0);); }
void media_link_pause(MediaStream* s)    { WITH(s, s->sp.Paused = 1; order(s, LINK_PAUSE, NULL, 0);); }
void media_link_keyframe(MediaStream* s) { WITH(s, order(s, LINK_KEYFRAME, NULL, 0);); }
void media_link_rate(MediaStream* s, uint32_t bps) { WITH(s, s->sp.NetworkBps = bps; order(s, LINK_RATE, &bps, sizeof bps);); }
void media_link_seek(MediaStream* s, int64_t us)   { WITH(s, s->last_source = us; s->sp.StartUs = us; order(s, LINK_SEEK, &us, sizeof us);); }
void media_link_resize(MediaStream* s, int w, int h)
{
    int32_t v[2] = { w, h };
    WITH(s, s->sp.OutWidth = w; s->sp.OutHeight = h; order(s, LINK_RESIZE, v, sizeof v););
}
void media_link_images(MediaStream* s, int fps)
{
    int32_t v = fps;
    WITH(s, s->sp.ImageFps = s->kp.ImageFps = fps; order(s, LINK_IMAGES, &v, sizeof v););
}
static void totals(MediaSourceStatus* o, const MediaSourceStatus* b)
{
    o->Reopens += b->Reopens;
#define SUM(f) o->f += b->f
    SUM(Frames); SUM(KeyFrames); SUM(Bytes); SUM(Failures); SUM(Dropped); SUM(Loops); SUM(RateChanges); SUM(RateFailures);
    SUM(KeysServed); SUM(KeysPeriodic); SUM(KeyLatencySumUs); SUM(AudioPackets); SUM(AudioErrors); SUM(AudioGapsMs); SUM(Images); SUM(ImagesDropped);
#undef SUM
    if (b->KeyLatencyMaxUs > o->KeyLatencyMaxUs) o->KeyLatencyMaxUs = b->KeyLatencyMaxUs;
}

void media_link_source_status(MediaStream* s, MediaSourceStatus* out) { memset(out, 0, sizeof *out); WITH(s, *out = s->source; totals(out, &s->before);); }
void media_link_sink_status(MediaStream* s, MediaSinkStatus* out)     { memset(out, 0, sizeof *out); WITH(s, sink_total(s, out);); }

static int sink_send(MediaStream* s, int type, const uint8_t* data, uint32_t n, uint32_t ts, int key, int64_t capture_us)
{
    if (!s || !data || !n) return 0;
    MediaLink* l = s->link;
    MediaSinkHead h = { ts, key, capture_us };
    thread_mutex_lock_inline(&l->lock);
    int up = s->sent && s->sent == l->generation && !s->lost;
    if (!up && type == LINK_SINK_VIDEO) s->kept.Dropped++;
    thread_mutex_unlock_inline(&l->lock);
    if (!up) return 0;
    if (l->proc) return media_supervisor_send_parts(l->proc, type, s->id, &h, sizeof h, data, n);
    uint8_t* b = (uint8_t*)GW_ALLOC(sizeof h + n);
    if (!b) return 0;
    memcpy(b, &h, sizeof h);
    memcpy(b + sizeof h, data, n);
    media_jobs_handle(l->jobs, type, s->id, b, (uint32_t)sizeof h + n);
    GW_FREE(b);
    return 1;
}

int media_link_sink_video(MediaStream* s, const uint8_t* data, uint32_t n, uint32_t ts, int key, int64_t capture_us)
{
    return sink_send(s, LINK_SINK_VIDEO, data, n, ts, key, capture_us);
}

int media_link_sink_audio(MediaStream* s, const uint8_t* opus, uint32_t n, uint32_t ts, int64_t capture_us)
{
    return sink_send(s, LINK_SINK_AUDIO, opus, n, ts, 0, capture_us);
}

/* With the lock: 1 = closing, and what it recorded still depends on a process that is not up. */
static int awaited(const MediaStream* s)
{
    return s->unfinished && s->left_at && wrtc_now_us() - s->left_at < UNFINISHED_US;
}

void media_link_leave(MediaStream* s)
{
    if (!s) return;
    thread_mutex_lock_inline(&s->link->lock);
    s->leaving = 1;
    if (!s->left_at) { s->left_at = wrtc_now_us(); order(s, LINK_CLOSE, NULL, 0); }
    while (s->calling)
    {
        thread_mutex_unlock_inline(&s->link->lock);
        xsleep_ms(1);
        thread_mutex_lock_inline(&s->link->lock);
    }
    thread_mutex_unlock_inline(&s->link->lock);
}

int media_link_left(MediaStream* s)
{
    int r = 1;
    WITH(s, r = s->closed || ((!s->sent || s->sent != s->link->generation) && !awaited(s)););
    return r;
}

int media_link_close(MediaStream* s, MediaSinkStatus* sink, int timeout_ms)
{
    if (sink) memset(sink, 0, sizeof *sink);
    if (!s) return 1;
    MediaLink* l = s->link;
    thread_mutex_lock_inline(&l->lock);
    s->leaving = 1;
    if (!s->left_at) { s->left_at = wrtc_now_us(); order(s, LINK_CLOSE, NULL, 0); }
    thread_mutex_unlock_inline(&l->lock);
    int closed = 0;
    for (uint64_t end = wrtc_now_us() + (uint64_t)timeout_ms * 1000u; ; xsleep_ms(2))
    {
        thread_mutex_lock_inline(&l->lock);
        closed = s->closed;
        int waiting = !closed && ((s->sent && s->sent == l->generation) || awaited(s)) && wrtc_now_us() < end;
        if (!waiting && !s->calling)
        {
            for (MediaStream** p = &l->first; *p; p = &(*p)->next) if (*p == s) { *p = s->next; break; }
            if (sink) sink_total(s, sink);
            thread_mutex_unlock_inline(&l->lock);
            break;
        }
        thread_mutex_unlock_inline(&l->lock);
    }
    media_incidents_result(l->incidents, s->key, MEDIA_BACK_CLOSED);
    GW_FREE(s);
    return closed;
}

// ---- tasks ---------------------------------------------------------------------------------------

#define DEVICES_MS 15000

int media_link_prepare(MediaLink* l, const char* session_id, const FragWork* w, FragWorkInfoFn info, void* info_user,
                       const GwFeedback* fb, GwControl* ctl, int crash_limit, FragWorkMemory* mem)
{
    return media_tasks_prepare(l ? l->tasks : NULL, session_id, w, info, info_user, fb, ctl, crash_limit, mem);
}

int media_link_live(MediaLink* l, const char* session_id, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl)
{
    return media_tasks_live(l ? l->tasks : NULL, session_id, w, store, fb, ctl);
}

static long long size_of(const char* path)
{
    FILE* f = gw_fopen_rb(path);
    long long n = 0;
    if (f) { if (gw_fseek64(f, 0, SEEK_END) == 0) n = gw_ftell64(f); fclose(f); }
    return n > 0 ? n : 0;
}

MediaProbeResult media_link_probe(MediaLink* l, const char* path, int with_id, MediaProbed* out)
{
    if (l)
    {
        /* without descriptive metadata the whole content is hashed: a second for each 20 MB, on a slow disk */
        return media_tasks_probe(l->tasks, path, with_id, out, 2, 30000 + (int)(size_of(path) / 20000));
    }
    memset(out, 0, sizeof *out);
    out->Ok = frag_plan(path, &out->Plan);
    if (out->Ok && with_id) out->HasId = frag_video_id(path, out->Id, sizeof out->Id, &out->ByMetadata, &out->Meta);
    return out->Ok ? MEDIA_PROBE_OK : MEDIA_PROBE_INVALID;
}

MediaDevices* media_link_devices(MediaLink* l, int backends) { return media_tasks_devices(l ? l->tasks : NULL, backends, DEVICES_MS); }

// ---- codecs --------------------------------------------------------------------------------------

#define CODECS_MS   8000                /* for a listing */
#define REMOVED_MS  30000               /* for the process to be back without the codec */

static void codec_users(MediaLink* l, const MediaCodecModule* m, MediaCodecState* o)
{
    o->Info = m->Info;
    o->Users = 0;
    for (int i = 0; i < m->Users; i++)
    {
        MediaCodecUser* u = &o->User[o->Users];
        memset(u, 0, sizeof *u);
        int known = media_tasks_who(l->tasks, m->User[i], u->Kind, sizeof u->Kind, u->Session, sizeof u->Session, u->Source, sizeof u->Source);
        thread_mutex_lock_inline(&l->lock);
        for (MediaStream* s = l->first; s && !known; s = s->next)
        {
            if (s->id != m->User[i]) continue;
            snprintf(u->Kind, sizeof u->Kind, "%s", s->sink ? "recording" : "source");
            snprintf(u->Session, sizeof u->Session, "%s", s->sink ? s->kp.Tag : s->sp.Tag);
            snprintf(u->Source, sizeof u->Source, "%s", s->sink ? s->kp.Folder : s->sp.Path[0] ? s->sp.Path : s->sp.Device[0] ? s->sp.Device : "camera");
            known = 1;
        }
        thread_mutex_unlock_inline(&l->lock);
        if (!known) snprintf(u->Kind, sizeof u->Kind, "closing");       /* its owner is gone already, or it is stuck */
        o->Users++;
    }
}

static int codecs_ask(MediaLink* l, int action, const char* module, MediaCodecs* out, MediaCodecModule* m, int timeout_ms)
{
    MediaCodecAsk a;
    memset(&a, 0, sizeof a);
    a.Action = action;
    if (module) snprintf(a.Module, sizeof a.Module, "%s", module);
    int rc = media_tasks_codecs(l->tasks, &a, m, MEDIA_CODECS_MAX, &out->Count, timeout_ms);
    for (int i = 0; i < out->Count; i++) codec_users(l, &m[i], &out->Codec[i]);
    return rc;
}

static void block(MediaLink* l, const char* module, int on)
{
    thread_mutex_lock_inline(&l->lock);
    int at = 0;
    while (at < l->n_blocked && strcmp(l->blocked[at], module)) at++;
    if (on && at == l->n_blocked && at < 16) snprintf(l->blocked[l->n_blocked++], sizeof l->blocked[0], "%s", module);
    if (!on && at < l->n_blocked) memmove(l->blocked[at], l->blocked[--l->n_blocked], sizeof l->blocked[0]);
    if (l->generation) tell_blocked(l, module, on);
    thread_mutex_unlock_inline(&l->lock);
}

/* The session loses its source, or its recording, for good. 1 = the first time. */
static int end_user(MediaLink* l, uint32_t id, const char* why)
{
    if (media_tasks_end(l->tasks, id, why)) return 1;
    thread_mutex_lock_inline(&l->lock);
    MediaStream* s = l->first;
    while (s && s->id != id) s = s->next;
    if (s && (s->lost || s->leaving)) s = NULL;
    if (s) { s->lost = 1; s->calling++; order(s, LINK_CLOSE, NULL, 0); }
    thread_mutex_unlock_inline(&l->lock);
    if (!s) return 0;
    if (s->ev.OnState) s->ev.OnState(s->ev.User, MEDIA_LINK_LOST, why);
    let_go(l, s);
    return 1;
}

static MediaCodecState* codec_of(MediaCodecs* c, const char* module)
{
    for (int i = 0; i < c->Count; i++) if (!strcmp(c->Codec[i].Info.Name, module)) return &c->Codec[i];
    return NULL;
}

static MediaCodecs* codecs_new(MediaCodecModule** m)
{
    MediaCodecs* c = (MediaCodecs*)GW_CALLOC(1, sizeof *c);
    *m = (MediaCodecModule*)GW_CALLOC(MEDIA_CODECS_MAX, sizeof **m);
    if (c && *m) return c;
    GW_FREE(c);
    GW_FREE(*m);
    return NULL;
}

MediaCodecs* media_link_codecs(MediaLink* l, int load, const char* module)
{
    MediaCodecModule* m = NULL;
    MediaCodecs* c = l ? codecs_new(&m) : NULL;
    if (!c) return NULL;
    if (load && module) block(l, module, 0);
    if (load && !module)
        for (;;)
        {
            char first[32] = "";
            thread_mutex_lock_inline(&l->lock);
            if (l->n_blocked) snprintf(first, sizeof first, "%s", l->blocked[0]);
            thread_mutex_unlock_inline(&l->lock);
            if (!first[0]) break;
            block(l, first, 0);
        }
    if (codecs_ask(l, load ? MEDIA_CODECS_LOAD : MEDIA_CODECS_LIST, load ? module : NULL, c, m, CODECS_MS) == MEDIA_CODECS_NO_ANSWER) { GW_FREE(c); c = NULL; }
    GW_FREE(m);
    return c;
}

MediaCodecs* media_link_codec_unload(MediaLink* l, const char* module, int force, int timeout_ms, MediaCodecRemoval* out)
{
    memset(out, 0, sizeof *out);
    out->Result = MEDIA_CODEC_NO_ANSWER;
    MediaCodecModule* m = NULL;
    MediaCodecs* c = l ? codecs_new(&m) : NULL;
    if (!c) return NULL;
    uint64_t t0 = wrtc_now_us(), end = t0 + (uint64_t)(timeout_ms > 0 ? timeout_ms : 10000) * 1000u;
    char why[120];
    snprintf(why, sizeof why, "the codec %s was removed from the server", !strncmp(module, "codec_", 6) ? module + 6 : module);
    thread_mutex_lock_inline(&l->removing);
    MediaCodecState* it = NULL;
    if (codecs_ask(l, MEDIA_CODECS_LIST, NULL, c, m, CODECS_MS) != MEDIA_CODECS_NO_ANSWER)
    {
        it = codec_of(c, module);
        out->Result = !it ? MEDIA_CODEC_UNKNOWN : it->Info.Uses && !force ? MEDIA_CODEC_IN_USE : MEDIA_CODEC_NO_ANSWER;
    }
    if (it && out->Result == MEDIA_CODEC_NO_ANSWER)
    {
        int was = it->Info.Blocked, over = 0;
        block(l, module, 1);
        while (!over)
        {
            int rc = codecs_ask(l, MEDIA_CODECS_UNLOAD, module, c, m, CODECS_MS);
            it = codec_of(c, module);
            if (rc == 0 || rc == 1) { out->Result = MEDIA_CODEC_REMOVED; break; }
            if (!force)
            {
                if (!was) block(l, module, 0);
                out->Result = rc == MEDIA_CODECS_NO_ANSWER ? MEDIA_CODEC_NO_ANSWER : MEDIA_CODEC_IN_USE;
                break;
            }
            for (int i = 0; it && i < c->Count; i++)
                if (!strcmp(m[i].Info.Name, module))
                    for (int k = 0; k < m[i].Users; k++)
                        if (end_user(l, m[i].User[k], why))
                        {
                            if (out->Ended < MEDIA_CODEC_USERS) out->User[out->Ended++] = it->User[k];
                            app_log(APPLOG_WARN, "media", it->User[k].Session, it->User[k].Source, "%s: %s ended\n", why, it->User[k].Kind);
                        }
            if (wrtc_now_us() < end) { xsleep_ms(50); continue; }
            over = 1;
            out->Result = MEDIA_CODEC_STUCK;
            if (!l->proc) break;
            /* what holds it does not close: the process ends, and the next one starts without the codec */
            app_log(APPLOG_ERROR, "media", NULL, module, "still in use after %.0f s: restarting the media process\n", (double)(wrtc_now_us() - t0) / 1e6);
            thread_mutex_lock_inline(&l->lock);
            int generation = l->generation;
            thread_mutex_unlock_inline(&l->lock);
            restart_process(l, "a removed codec was still in use");
            out->Restarted = 1;
            for (uint64_t up = wrtc_now_us() + (uint64_t)REMOVED_MS * 1000u; wrtc_now_us() < up; xsleep_ms(20))
            {
                thread_mutex_lock_inline(&l->lock);
                int now = l->generation;
                thread_mutex_unlock_inline(&l->lock);
                if (!now || now == generation) continue;
                if (codecs_ask(l, MEDIA_CODECS_UNLOAD, module, c, m, CODECS_MS) >= 0) out->Result = MEDIA_CODEC_REMOVED;
                break;
            }
        }
        if (out->Result == MEDIA_CODEC_REMOVED)
            app_log(APPLOG_INFO, "media", NULL, module, "codec removed in %.1f s: %d session(s) ended%s\n", (double)(wrtc_now_us() - t0) / 1e6, out->Ended, out->Restarted ? ", media process restarted" : "");
    }
    thread_mutex_unlock_inline(&l->removing);
    out->Ms = (int)((wrtc_now_us() - t0) / 1000);
    GW_FREE(m);
    return c;
}

void media_codecs_free(MediaCodecs* c) { GW_FREE(c); }
