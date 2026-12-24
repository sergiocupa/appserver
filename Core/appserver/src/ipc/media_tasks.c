//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  The server's side of the tasks (see media_tasks.h).

#include "media_tasks.h"
#include "appserver_log.h"
#include "gw_base.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <string.h>

#define TASK_ID          0x80000000u    /* the streams count from 1 up */
#define UP_US            60000000u      /* for the process to be up (D6: up to 30 s between restarts, plus loading) */
#define CANCEL_US        20000000u      /* for a preparation told to stop */

typedef struct Msg { struct Msg* next; int type; uint32_t n; } Msg;

/* What was asked, however many times it is started: for the incidents. */
typedef struct Op { MediaAffected a; int tell; } Op;

typedef struct Task
{
    struct Task* next;
    uint32_t     id;
    int          sent;                  /* the generation that has it */
    int          fell, excused;
    char         ended[120];            /* why the server ended it ("" = it did not) */
    const Op*    op;
    Msg*         head, * tail;
} Task;

struct MediaTasks
{
    MediaTasksHost host;
    xmutex_t       lock;
    Task*          first;
    uint32_t       last;
    uint64_t       ops;
    int            generation;          /* 0 = no process */
    int            excused;             /* the next fall is not the files' doing */
    int            dying, callers;
    xmutex_t       devices;             /* one listing at a time */
    uint32_t       stuck;               /* a listing nobody waits for any more, still without an end */
    int            stuck_in;            /* and its generation */
};

MediaTasks* media_tasks_create(const MediaTasksHost* host)
{
    MediaTasks* t = (MediaTasks*)GW_CALLOC(1, sizeof *t);
    if (!t) return NULL;
    t->host = *host;
    t->generation = host->Separate ? 0 : 1;
    thread_mutex_init_inline(&t->lock);
    thread_mutex_init_inline(&t->devices);
    return t;
}

void media_tasks_close(MediaTasks* t)
{
    if (!t) return;
    for (int left = 1; left; )
    {
        thread_mutex_lock_inline(&t->lock);
        t->dying = 1;
        left = t->callers;
        thread_mutex_unlock_inline(&t->lock);
        if (left) xsleep_ms(2);
    }
}

void media_tasks_destroy(MediaTasks* t)
{
    if (!t) return;
    media_tasks_close(t);
    thread_mutex_destroy_inline(&t->devices);
    thread_mutex_destroy_inline(&t->lock);
    GW_FREE(t);
}

static int enter(MediaTasks* t)
{
    if (!t) return 0;
    thread_mutex_lock_inline(&t->lock);
    int ok = !t->dying;
    if (ok) t->callers++;
    thread_mutex_unlock_inline(&t->lock);
    return ok;
}

static void leave(MediaTasks* t)
{
    thread_mutex_lock_inline(&t->lock);
    t->callers--;
    thread_mutex_unlock_inline(&t->lock);
}

// ---- what comes ----------------------------------------------------------------------------------

void media_tasks_process(MediaTasks* t, int generation)
{
    thread_mutex_lock_inline(&t->lock);
    t->generation = generation;
    if (!generation)
    {
        for (Task* k = t->first; k; k = k->next) if (k->sent && !k->fell) { k->fell = 1; k->excused = t->excused; media_incident_affected(t->host.Incidents, &k->op->a); }
        t->excused = 0;
    }
    thread_mutex_unlock_inline(&t->lock);
}

void media_tasks_excuse(MediaTasks* t)
{
    thread_mutex_lock_inline(&t->lock);
    t->excused = 1;
    thread_mutex_unlock_inline(&t->lock);
}

void media_tasks_take(MediaTasks* t, int type, uint32_t id, const uint8_t* d, uint32_t n)
{
    Msg* m = (Msg*)GW_ALLOC(sizeof *m + n);
    if (m)
    {
        m->next = NULL; m->type = type; m->n = n;
        if (n) memcpy(m + 1, d, n);
    }
    thread_mutex_lock_inline(&t->lock);
    if (type == LINK_TASK_END && id == t->stuck) t->stuck = 0;
    Task* k = t->first;
    while (k && k->id != id) k = k->next;
    if (k && m)
    {
        if (k->tail) k->tail->next = m; else k->head = m;
        k->tail = m;
        m = NULL;
    }
    thread_mutex_unlock_inline(&t->lock);
    GW_FREE(m);
}

// ---- a task --------------------------------------------------------------------------------------

/* 1 = handed over; 0 = there is no process now (try again). */
static int start(MediaTasks* t, Task* k, const Op* op, int type, const void* data, uint32_t n)
{
    memset(k, 0, sizeof *k);
    thread_mutex_lock_inline(&t->lock);
    if (!t->generation || t->dying) { thread_mutex_unlock_inline(&t->lock); return 0; }
    k->id = TASK_ID | ++t->last;
    k->op = op;
    k->sent = t->generation;
    k->next = t->first;
    t->first = k;
    /* to the process with the lock held: it cannot be replaced by another one in between. Inside the
     * server without it: the work may answer at once, on this thread. */
    int ok = t->host.Separate ? t->host.Deliver(t->host.User, type, k->id, data, n) : 1;
    if (!ok) t->first = k->next;
    thread_mutex_unlock_inline(&t->lock);
    if (ok && op->tell) media_incidents_result(t->host.Incidents, op->a.Key, MEDIA_BACK_YES);
    if (ok && !t->host.Separate) t->host.Deliver(t->host.User, type, k->id, data, n);
    return ok;
}

/* 'tell': started again already means it is back. */
static Op op_new(MediaTasks* t, const char* kind, const char* session, const char* source, const char* codec, int tell)
{
    thread_mutex_lock_inline(&t->lock);
    Op o = { { (1ull << 32) | ++t->ops, kind, session, source, codec, "", "" }, tell };       /* not the key of a stream */
    thread_mutex_unlock_inline(&t->lock);
    return o;
}
static void op_result(MediaTasks* t, const Op* o, MediaBack r) { media_incidents_result(t->host.Incidents, o->a.Key, r); }

static void finish(MediaTasks* t, Task* k)
{
    thread_mutex_lock_inline(&t->lock);
    for (Task** p = &t->first; *p; p = &(*p)->next) if (*p == k) { *p = k->next; break; }
    thread_mutex_unlock_inline(&t->lock);
    while (k->head) { Msg* m = k->head; k->head = m->next; GW_FREE(m); }
}

/* The next message (GW_FREE it), or NULL; *fell only when nothing is left to read. */
static Msg* next_message(MediaTasks* t, Task* k, int* fell, int* dying)
{
    thread_mutex_lock_inline(&t->lock);
    Msg* m = k->head;
    if (m) { k->head = m->next; if (!k->head) k->tail = NULL; }
    *fell = !m && k->fell;
    *dying = t->dying;
    thread_mutex_unlock_inline(&t->lock);
    return m;
}

static int is_dying(MediaTasks* t)
{
    thread_mutex_lock_inline(&t->lock);
    int d = t->dying;
    thread_mutex_unlock_inline(&t->lock);
    return d;
}

/* Ends a preparation or a live HLS: whoever waits for it hears 'why' as the error. */
int media_tasks_end(MediaTasks* t, uint32_t id, const char* why)
{
    int first = 0;
    thread_mutex_lock_inline(&t->lock);
    for (Task* k = t->first; k; k = k->next)
        if (k->id == id && !k->ended[0]) { snprintf(k->ended, sizeof k->ended, "%s", why); first = 1; }
    thread_mutex_unlock_inline(&t->lock);
    if (first) t->host.Deliver(t->host.User, LINK_CLOSE, id, NULL, 0);
    return first;
}

int media_tasks_who(MediaTasks* t, uint32_t id, char* kind, size_t kn, char* session, size_t sn, char* source, size_t cn)
{
    int r = 0;
    thread_mutex_lock_inline(&t->lock);
    for (Task* k = t->first; k && !r; k = k->next)
        if (k->id == id)
        {
            snprintf(kind, kn, "%s", k->op->a.Kind);
            snprintf(session, sn, "%s", k->op->a.Session);
            snprintf(source, cn, "%s", k->op->a.Source);
            r = 1;
        }
    thread_mutex_unlock_inline(&t->lock);
    return r;
}

static void ended_why(MediaTasks* t, const Task* k, char out[120])
{
    thread_mutex_lock_inline(&t->lock);
    snprintf(out, 120, "%s", k->ended);
    thread_mutex_unlock_inline(&t->lock);
}

static int is_cancelled(const Msg* m)
{
    return m->type == LINK_TASK_EVENT && m->n == sizeof(MediaTaskEvent) && ((const MediaTaskEvent*)(m + 1))->Kind == GW_EV_CANCELLED;
}

// ---- preparing a file ------------------------------------------------------------------------------

/* What the page has already heard: a preparation done again does not say it twice. */
typedef struct Heard { int start, warnings; uint32_t begun, done; } Heard;

static void emit(const GwFeedback* fb, const MediaTaskEvent* e)
{
    GwEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.Kind = (GwEventKind)e->Kind;
    ev.TrackIndex = e->TrackIndex; ev.Width = e->Width; ev.Height = e->Height; ev.Bandwidth = e->Bandwidth; ev.Total = e->Total;
    ev.Progress = e->Progress; ev.Duration = e->Duration; ev.Pts = e->Pts;
    ev.Name = e->HasName ? e->Name : NULL;
    ev.Playlist = e->HasPlaylist ? e->Playlist : NULL;
    ev.Message = e->HasMessage ? e->Message : NULL;
    gw_emit(fb, &ev);
}

static int pass_on(const GwFeedback* fb, const MediaTaskEvent* e, Heard* h, int again, int* warning)
{
    uint32_t bit = e->TrackIndex >= 0 && e->TrackIndex < 32 ? 1u << e->TrackIndex : 0;
    int skip = 0;
    switch (e->Kind)
    {
    case GW_EV_START:       skip = h->start; h->start = 1; break;
    case GW_EV_TRACK_START: skip = again && (h->begun & bit); h->begun |= bit; break;
    case GW_EV_TRACK_DONE:  skip = again && (h->done & bit); h->done |= bit; break;
    case GW_EV_WARNING:     skip = ++*warning <= h->warnings; if (!skip) h->warnings = *warning; break;
    default: break;
    }
    if (skip) return 0;
    emit(fb, e);
    return e->Kind == GW_EV_DONE;
}

/* One try. 1 = it ended by itself (*rc); 0 = it was cut; -1 = there was no process. */
static int prepare_once(MediaTasks* t, const Op* op, const FragWork* w, FragWorkInfoFn info, void* info_user, const GwFeedback* fb, GwControl* ctl,
                        Heard* h, int again, int* rc, int* excused, FragWorkMemory* mem)
{
    Task k;
    uint64_t end = wrtc_now_us() + UP_US, stopped = 0;
    while (!start(t, &k, op, LINK_PREPARE, w, sizeof *w))
    {
        if (ctl->Stop) return 0;
        if (is_dying(t)) { ctl->Stop = 2; return 0; }
        if (wrtc_now_us() >= end) return -1;
        xsleep_ms(10);
    }
    int result = 0, published = 0, warning = 0, over = 0;
    char ended[120] = "";
    while (!over)
    {
        int fell, dying;
        Msg* m = next_message(t, &k, &fell, &dying);
        if (dying && !ctl->Stop) ctl->Stop = 2;
        if (ctl->Stop && !stopped)
        {
            stopped = wrtc_now_us();
            t->host.Deliver(t->host.User, LINK_CLOSE, k.id, NULL, 0);
        }
        if (!m)
        {
            if (fell)
            {
                /* published before the fall: nothing was missing but the farewell */
                if (published) { *rc = 0; result = 1; }
                break;
            }
            if (stopped && t->host.Separate && wrtc_now_us() - stopped > CANCEL_US)
            {
                media_tasks_excuse(t);
                t->host.Restart(t->host.User, "a cancelled preparation did not stop");
                stopped = wrtc_now_us();
            }
            xsleep_ms(5);
            continue;
        }
        const void* d = m + 1;
        ended_why(t, &k, ended);
        if (ended[0] && is_cancelled(m)) { GW_FREE(m); continue; }      /* the error, below, says why */
        if (m->type == LINK_TASK_INFO && m->n == sizeof(FragWorkInfo) && info) info(info_user, (const FragWorkInfo*)d);
        if (m->type == LINK_TASK_EVENT && m->n == sizeof(MediaTaskEvent)) published |= pass_on(fb, (const MediaTaskEvent*)d, h, again, &warning);
        if (m->type == LINK_TASK_END && m->n == sizeof(MediaTaskEnd))
        {
            const MediaTaskEnd* e = (const MediaTaskEnd*)d;
            *rc = e->Rc;
            if (t->host.Separate) *mem = e->Memory;      /* inside the server its own balance already has it */
            result = over = 1;
        }
        GW_FREE(m);
    }
    ended_why(t, &k, ended);
    finish(t, &k);
    *excused = k.excused;
    if (ended[0] && !published && !ctl->Stop)
    {
        frag_session_drop_partial(op->a.Session);
        gw_error(fb, ended);
        *rc = -1;
        result = 1;
    }
    return result;
}

int media_tasks_prepare(MediaTasks* t, const char* tag, const FragWork* w, FragWorkInfoFn info, void* info_user,
                        const GwFeedback* fb, GwControl* ctl, int crash_limit, FragWorkMemory* mem)
{
    Heard h;
    memset(&h, 0, sizeof h);
    int rc = -1, falls = 0;
    if (!enter(t)) { gw_error(fb, "the server is shutting down"); return -1; }
    if (crash_limit < 1) crash_limit = 2;
    Op op = op_new(t, "prepare", tag, w->Source, w->Codec[0] ? w->Codec : w->WantCodec, 1);
    for (int again = 0; ; again = 1)
    {
        int excused = 0, r = prepare_once(t, &op, w, info, info_user, fb, ctl, &h, again, &rc, &excused, mem);
        if (r > 0) break;
        rc = -1;
        if (ctl->Stop) { gw_cancelled(fb, "cancelled: nothing was published"); op_result(t, &op, MEDIA_BACK_CLOSED); frag_session_drop_partial(tag); break; }
        if (r < 0) { gw_error(fb, "the media process is not available; try again in a moment"); break; }
        frag_session_drop_partial(tag);
        if (!excused) falls++;
        if (falls >= crash_limit)
        {
            char why[160];
            snprintf(why, sizeof why, "the file made the processing fail %d times; it was not published", falls);
            app_log(APPLOG_ERROR, "media", tag, w->Source, "preparation given up: the media process fell %d times with this file\n", falls);
            gw_error(fb, why);
            rc = FRAG_ERR_CRASHED;
            break;
        }
        app_log(APPLOG_WARN, "media", tag, w->Source, "the media process fell during the preparation (%d of %d): starting it over\n", falls, crash_limit);
        gw_warning(fb, "The processing was interrupted and started over.");
    }
    op_result(t, &op, rc ? MEDIA_BACK_NO : MEDIA_BACK_YES);     /* whatever is still waiting; 0 = published just before the fall */
    leave(t);
    return rc;
}

// ---- live HLS --------------------------------------------------------------------------------------

#define LIVE_QUIET_US  20000000u        /* without a segment for this long it is stuck, or the camera is */
#define LIVE_STOP_US   5000000u
#define LIVE_FALLS     3                /* cut this many times in a row without a segment: given up */
#define LIVE_CAMERA    8                /* the system may take a while to free the camera of a dead process */

int media_tasks_live(MediaTasks* t, const char* tag, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl)
{
    int rc = -1, worked = 0, cuts = 0, refused = 0;
    if (!enter(t)) { gw_error(fb, "the server is shutting down"); return -1; }
    Op op = op_new(t, "live", tag, w->Device[0] ? w->Device : "camera", w->Codec, 0);
    for (;;)
    {
        Task k;
        int sent = 0, fell = 0, dying = 0, ended = 0, stuck = 0;
        char removed[120] = "";
        uint64_t end = wrtc_now_us() + UP_US, closing = 0;
        while (!ctl->Stop && !is_dying(t) && !(sent = start(t, &k, &op, LINK_LIVE, w, sizeof *w)) && wrtc_now_us() < end) xsleep_ms(10);
        if (!sent)
        {
            if (!ctl->Stop && !is_dying(t)) gw_error(fb, "the media process is not available; try again in a moment");
            break;
        }
        for (uint64_t heard = wrtc_now_us(); !ended; )
        {
            Msg* m = next_message(t, &k, &fell, &dying);
            uint64_t now = wrtc_now_us();
            int over = ctl->Stop || dying;
            if (over && !closing) { closing = now; t->host.Deliver(t->host.User, LINK_CLOSE, k.id, NULL, 0); }
            if (!m)
            {
                if (fell) break;
                if (closing && now - closing > LIVE_STOP_US)
                {
                    if (t->host.Separate)
                    {
                        media_tasks_excuse(t);
                        t->host.Restart(t->host.User, "a live stream did not stop");
                        closing = now;
                    }
                    if (over) break;
                }
                if (!closing && t->host.Separate && now - heard > LIVE_QUIET_US)
                {
                    app_log(APPLOG_ERROR, "media", tag, "live", "no segment for %.0f s: starting it over\n", (double)(now - heard) / 1e6);
                    stuck = 1;
                    closing = now;
                    t->host.Deliver(t->host.User, LINK_CLOSE, k.id, NULL, 0);
                }
                xsleep_ms(5);
                continue;
            }
            const uint8_t* d = (const uint8_t*)(m + 1);
            if (m->type == LINK_TASK_LIVE_INIT && m->n > sizeof(MediaLiveInit))
            {
                MediaLiveInit i;
                memcpy(&i, d, sizeof i);
                live_store_set_init(store, d + sizeof i, (int)(m->n - sizeof i), i.Width, i.Height, i.Bitrate);
            }
            if (m->type == LINK_TASK_LIVE_SEGMENT && m->n > sizeof(MediaLiveSegment))
            {
                MediaLiveSegment s;
                memcpy(&s, d, sizeof s);
                live_store_push(store, d + sizeof s, (int)(m->n - sizeof s), s.Duration);
                if (worked && (cuts || refused)) app_log(APPLOG_INFO, "media", tag, "live", "the live stream is back\n");
                worked = 1;
                op_result(t, &op, MEDIA_BACK_YES);
                cuts = refused = 0;
                heard = now;
            }
            /* the camera of a process that has just ended being refused is not the end yet */
            ended_why(t, &k, removed);
            if (m->type == LINK_TASK_EVENT && m->n == sizeof(MediaTaskEvent) && !(removed[0] && is_cancelled(m)) && !(worked && ((const MediaTaskEvent*)d)->Kind == GW_EV_ERROR)) emit(fb, (const MediaTaskEvent*)d);
            if (m->type == LINK_TASK_END && m->n == sizeof(MediaTaskEnd)) { rc = ((const MediaTaskEnd*)d)->Rc; ended = 1; }
            GW_FREE(m);
        }
        ended_why(t, &k, removed);
        finish(t, &k);
        if (ctl->Stop || dying) break;
        if (removed[0])
        {
            app_log(APPLOG_WARN, "media", tag, "live", "%s: the live stream was ended\n", removed);
            gw_error(fb, removed);
            rc = -1;
            break;
        }
        int no_camera = ended && worked && rc == FRAG_LIVE_NO_CAMERA;
        if (ended && !stuck && !no_camera)
        {
            if (rc && worked) gw_error(fb, "the live stream stopped");
            break;
        }
        rc = -1;
        if (no_camera ? ++refused >= LIVE_CAMERA : ++cuts >= LIVE_FALLS)
        {
            app_log(APPLOG_ERROR, "media", tag, "live", "given up: %s\n", no_camera ? "the camera did not open again" : "it was cut again and again without a segment");
            gw_error(fb, no_camera ? "could not open the camera again" : "the live stream was interrupted and did not come back");
            break;
        }
        if (!no_camera)
        {
            app_log(APPLOG_WARN, "media", tag, "live", "%s: starting the live stream over\n", fell ? "the media process fell" : "stuck");
            gw_warning(fb, "interrupted: starting again");
        }
        live_store_restart(store);
        for (int i = 0; no_camera && i < 100 && !ctl->Stop && !is_dying(t); i++) xsleep_ms(10);
    }
    op_result(t, &op, ctl->Stop || is_dying(t) ? MEDIA_BACK_CLOSED : MEDIA_BACK_NO);
    live_store_finish(store);
    leave(t);
    return rc;
}

// ---- reading a file ----------------------------------------------------------------------------------

MediaProbeResult media_tasks_probe(MediaTasks* t, const char* path, int with_id, MediaProbed* out, int crash_limit, int timeout_ms)
{
    MediaProbeParams p;
    memset(out, 0, sizeof *out);
    memset(&p, 0, sizeof p);
    if (!enter(t)) return MEDIA_PROBE_UNAVAILABLE;
    if (crash_limit < 1) crash_limit = 2;
    snprintf(p.Path, sizeof p.Path, "%s", path);
    p.WithId = with_id;
    Op op = op_new(t, "read", "", path, "", 1);
    MediaProbeResult r = MEDIA_PROBE_UNAVAILABLE;
    uint64_t end = wrtc_now_us() + (uint64_t)timeout_ms * 1000u;
    for (int falls = 0, over = 0; !over; )
    {
        Task k;
        int fell = 0, dying = 0, sent = 0;
        while (!(sent = start(t, &k, &op, LINK_PROBE, &p, sizeof p)) && !is_dying(t) && wrtc_now_us() < end) xsleep_ms(10);
        if (!sent) break;
        while (!over && !fell)
        {
            Msg* m = next_message(t, &k, &fell, &dying);
            if (dying) over = 1;
            else if (!m && !fell && wrtc_now_us() >= end)
            {
                /* the reading is in a loop, or the disk is: the thread there cannot be ended by itself */
                app_log(APPLOG_ERROR, "media", NULL, path, "the file was not read in %d ms: given up\n", timeout_ms);
                if (t->host.Separate) { media_tasks_excuse(t); t->host.Restart(t->host.User, "stuck reading a file"); }
                over = 1;
            }
            else if (!m && !fell) xsleep_ms(2);
            if (m && m->type == LINK_TASK_PROBED && m->n == sizeof *out)
            {
                memcpy(out, m + 1, sizeof *out);
                for (int i = 0; i < FRAG_MAX_TRACKS; i++) out->Plan.Tracks[i].Name = out->Names[i];
                r = out->Ok ? MEDIA_PROBE_OK : MEDIA_PROBE_INVALID;
                over = 1;
            }
            else if (m && m->type == LINK_TASK_END) over = 1;
            GW_FREE(m);
        }
        finish(t, &k);
        if (!over && fell)
        {
            if (!k.excused) falls++;
            if (falls < crash_limit) continue;
            app_log(APPLOG_ERROR, "media", NULL, path, "file refused: the media process fell %d times reading it\n", falls);
            r = MEDIA_PROBE_CRASHED;
            over = 1;
        }
    }
    op_result(t, &op, MEDIA_BACK_NO);
    leave(t);
    return r;
}

// ---- the devices ---------------------------------------------------------------------------------------

MediaDevices* media_tasks_devices(MediaTasks* t, int backends, int timeout_ms)
{
    if (!enter(t)) return NULL;
    MediaDevices* d = (MediaDevices*)GW_CALLOC(1, sizeof *d);
    if (d) d->List = device_list_new();
    if (!d || !d->List) { media_devices_free(d); leave(t); return NULL; }
    d->Count = -1;
    Op op = op_new(t, "devices", "", "", "", 1);
    snprintf(d->Why, sizeof d->Why, "the media process is not available");
    uint64_t end = wrtc_now_us() + (uint64_t)timeout_ms * 1000u;
    thread_mutex_lock_inline(&t->devices);
    thread_mutex_lock_inline(&t->lock);
    int stuck = t->stuck && t->stuck_in == t->generation;
    thread_mutex_unlock_inline(&t->lock);
    if (stuck) snprintf(d->Why, sizeof d->Why, "a camera driver is not answering");
    for (int tries = 0, over = stuck; !over && tries < 2; tries++)
    {
        Task k;
        int32_t with = backends;
        int fell = 0, dying = 0, sent = 0;
        d->List->Count = d->Backends = 0;
        while (!(sent = start(t, &k, &op, LINK_DEVICES, &with, sizeof with)) && !is_dying(t) && wrtc_now_us() < end) xsleep_ms(10);
        if (!sent) break;
        while (!over && !fell)
        {
            Msg* m = next_message(t, &k, &fell, &dying);
            if (dying) over = 1;
            else if (!m && !fell && wrtc_now_us() >= end)
            {
                /* the process stays: ending it would cut every session, and the driver would hang the next one too */
                snprintf(d->Why, sizeof d->Why, "a camera driver did not answer in %d ms", timeout_ms);
                app_log(APPLOG_ERROR, "media", NULL, NULL, "listing the devices: %s\n", d->Why);
                thread_mutex_lock_inline(&t->lock);
                t->stuck = k.id;
                t->stuck_in = k.sent;
                thread_mutex_unlock_inline(&t->lock);
                over = 1;
            }
            else if (!m && !fell) xsleep_ms(2);
            if (m && m->type == LINK_TASK_DEVICE && m->n == sizeof(DevInfo) && d->List->Count < DEV_MAX_DEVICE)
                memcpy(&d->List->Items[d->List->Count++], m + 1, sizeof(DevInfo));
            if (m && m->type == LINK_TASK_BACKEND && m->n == sizeof(MediaBackend) && d->Backends < MEDIA_BACKENDS_MAX)
                memcpy(&d->Backend[d->Backends++], m + 1, sizeof(MediaBackend));
            if (m && m->type == LINK_TASK_END && m->n == sizeof(MediaTaskEnd))
            {
                d->Count = ((const MediaTaskEnd*)(m + 1))->Rc;
                d->Why[0] = '\0';
                if (d->Count < 0) snprintf(d->Why, sizeof d->Why, "the system's capture did not start");
                over = 1;
            }
            GW_FREE(m);
        }
        finish(t, &k);
    }
    thread_mutex_unlock_inline(&t->devices);
    op_result(t, &op, MEDIA_BACK_NO);
    leave(t);
    return d;
}

// ---- the codecs ----------------------------------------------------------------------------------------

int media_tasks_codecs(MediaTasks* t, const MediaCodecAsk* ask, MediaCodecModule* out, int max, int* count, int timeout_ms)
{
    int rc = MEDIA_CODECS_NO_ANSWER;
    *count = 0;
    if (!enter(t)) return rc;
    Op op = op_new(t, "codecs", "", ask->Module, "", 1);
    uint64_t end = wrtc_now_us() + (uint64_t)timeout_ms * 1000u;
    for (int over = 0; !over; )
    {
        Task k;
        int fell = 0, dying = 0, sent = 0;
        *count = 0;
        while (!(sent = start(t, &k, &op, LINK_CODECS, ask, sizeof *ask)) && !is_dying(t) && wrtc_now_us() < end) xsleep_ms(10);
        if (!sent) break;
        while (!over && !fell)
        {
            Msg* m = next_message(t, &k, &fell, &dying);
            if (dying || (!m && !fell && wrtc_now_us() >= end)) over = 1;
            else if (!m && !fell) xsleep_ms(2);
            if (m && m->type == LINK_TASK_CODEC && m->n == sizeof *out && *count < max) memcpy(&out[(*count)++], m + 1, sizeof *out);
            if (m && m->type == LINK_TASK_END && m->n == sizeof(MediaTaskEnd)) { rc = ((const MediaTaskEnd*)(m + 1))->Rc; over = 1; }
            GW_FREE(m);
        }
        finish(t, &k);
    }
    op_result(t, &op, MEDIA_BACK_NO);
    leave(t);
    return rc;
}

void media_devices_free(MediaDevices* d)
{
    if (!d) return;
    device_list_free(d->List);
    GW_FREE(d);
}
