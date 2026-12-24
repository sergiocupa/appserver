//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  The streams of the media work and who gets each message (see media_jobs.h).

#include "media_job.h"
#include "gw_base.h"
#include "appserver_log.h"
#include <string.h>

struct MediaJobs
{
    MediaJobsSend send;
    void*         user;
    xmutex_t      lock;
    MediaJob*     first;
    int           mute;             /* test hook: openings go without an answer */
};

MediaJobs* media_jobs_create(MediaJobsSend send, void* user)
{
    MediaJobs* j = (MediaJobs*)GW_CALLOC(1, sizeof *j);
    if (!j) return NULL;
    j->send = send;
    j->user = user;
    thread_mutex_init_inline(&j->lock);
    return j;
}

static void job_free(MediaJob* k)
{
    thread_join(&k->thr);
    k->release(k);
}

/* Takes out the streams whose thread ended. */
static void reap(MediaJobs* j)
{
    MediaJob* over = NULL;
    thread_mutex_lock_inline(&j->lock);
    for (MediaJob** p = &j->first; *p; )
    {
        MediaJob* k = *p;
        if (!atomic_get_inline(&k->done)) { p = &k->next; continue; }
        *p = k->next;
        k->next = over;
        over = k;
    }
    thread_mutex_unlock_inline(&j->lock);
    while (over) { MediaJob* k = over; over = k->next; job_free(k); }
}

static void open_failed(MediaJobs* j, uint32_t stream, const char* why)
{
    MediaOpened o;
    memset(&o, 0, sizeof o);
    o.Result = MEDIA_OPEN_FAILED;
    snprintf(o.Error, sizeof o.Error, "%s", why);
    j->send(j->user, LINK_OPENED, stream, &o, sizeof o, NULL, 0, 0);
}

int media_jobs_handle(MediaJobs* j, int type, uint32_t stream, const uint8_t* data, uint32_t n)
{
    if (!j || type < LINK_SOURCE_OPEN || type > LINK_CLOSE) return 0;
    if (type == LINK_CODEC_BLOCK)       /* here: it holds for the next message already */
    {
        MediaCodecAsk a;
        if (n != sizeof a) return 1;
        memcpy(&a, data, sizeof a);
        a.Module[sizeof a.Module - 1] = '\0';
        codec_plugin_block(a.Module, a.On);
        return 1;
    }
    if (type == LINK_CODEC_DEFAULT)
    {
        int codec;
        if (n != sizeof codec) return 1;
        memcpy(&codec, data, sizeof codec);
        const char* why = media_codec_missing((MediaCodec)codec);      /* loads it, if it is in the folder */
        /* without the sound modules it is a package made that way (package.ps1 -NoAudio) */
        if (why[0]) app_log(codec == MEDIA_CODEC_H264 ? APPLOG_WARN : APPLOG_INFO, "media", NULL, NULL, "the default codec was not loaded: %s", why);
        else app_log(APPLOG_INFO, "media", NULL, NULL, "%s codec loaded (default)", media_codec_name((MediaCodec)codec));
        return 1;
    }
    int task = type == LINK_PREPARE || type == LINK_PROBE || type == LINK_DEVICES || type == LINK_LIVE || type == LINK_CODECS;
    if (type == LINK_SOURCE_OPEN || type == LINK_SINK_OPEN || task)
    {
        reap(j);
        if (j->mute && !task) return 1;
        MediaJob* k = task ? media_task_job_start(stream, type, data, n, j->send, j->user) : NULL;
        if (type == LINK_SOURCE_OPEN && n == sizeof(MediaSourceParams))
        {
            MediaSourceParams p;
            memcpy(&p, data, sizeof p);
            k = media_source_job_start(stream, &p, j->send, j->user);
        }
        if (type == LINK_SINK_OPEN && n == sizeof(MediaSinkParams))
        {
            MediaSinkParams p;
            memcpy(&p, data, sizeof p);
            k = media_sink_job_start(stream, &p, j->send, j->user);
        }
        if (!k && task)
        {
            MediaTaskEnd e;
            memset(&e, 0, sizeof e);
            e.Rc = -1;
            j->send(j->user, LINK_TASK_END, stream, &e, sizeof e, NULL, 0, 0);
            return 1;
        }
        if (!k) { open_failed(j, stream, "no memory or no thread for the stream"); return 1; }
        thread_mutex_lock_inline(&j->lock);
        k->next = j->first;
        j->first = k;
        thread_mutex_unlock_inline(&j->lock);
        return 1;
    }
    thread_mutex_lock_inline(&j->lock);
    for (MediaJob* k = j->first; k; k = k->next)
        if (k->id == stream) { k->command(k, type, data, n); break; }
    thread_mutex_unlock_inline(&j->lock);
    return 1;
}

int media_jobs_count(MediaJobs* j)
{
    if (!j) return 0;
    reap(j);
    int n = 0;
    thread_mutex_lock_inline(&j->lock);
    for (MediaJob* k = j->first; k; k = k->next) n++;
    thread_mutex_unlock_inline(&j->lock);
    return n;
}

void media_jobs_stall(MediaJobs* j, int openings)
{
    MediaJob* newest = NULL;
    if (!j) return;
    thread_mutex_lock_inline(&j->lock);
    for (MediaJob* k = j->first; k; k = k->next) if (k->source && !atomic_get_inline(&k->done) && (!newest || k->id > newest->id)) newest = k;
    j->mute = openings;
    if (newest) atomic_set_inline(&newest->stall, 1);
    thread_mutex_unlock_inline(&j->lock);
}

void media_jobs_destroy(MediaJobs* j)
{
    if (!j) return;
    thread_mutex_lock_inline(&j->lock);
    for (MediaJob* k = j->first; k; k = k->next) k->command(k, LINK_CLOSE, NULL, 0);
    MediaJob* all = j->first;
    j->first = NULL;
    thread_mutex_unlock_inline(&j->lock);
    while (all) { MediaJob* k = all; all = k->next; job_free(k); }
    thread_mutex_destroy_inline(&j->lock);
    GW_FREE(j);
}
