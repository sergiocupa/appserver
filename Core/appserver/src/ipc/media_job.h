//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Internal to media_jobs: what a stream (source or sink) has in common.

#ifndef APPSERVER_MEDIA_JOB_H
#define APPSERVER_MEDIA_JOB_H

#include "media_jobs.h"
#include "xplatbase.h"
#include "atomics.h"
#include "thread_handler.h"

#define JOB_PENDING_MAX (8u << 20)      /* images and unpaced frames wait for the receiver over this */

typedef struct MediaJob MediaJob;
struct MediaJob
{
    MediaJob*     next;
    uint32_t      id;
    MediaJobsSend send;
    void*         user;
    Thread*       thr;
    char          name[48];             /* its balance in the log (media_jobs_balance); "" = none */
    int           source;               /* 1 = source, 0 = sink */
    xatomic_int   stall;                /* test hook: the thread stops where it is, for good */
    xatomic_int   done;                 /* the thread is about to end: nothing else will be sent */
    /* on the thread that delivers the messages: only notes what was asked */
    void (*command)(MediaJob* j, int type, const uint8_t* data, uint32_t n);
    void (*release)(MediaJob* j);       /* after the thread ended */
};

MediaJob* media_source_job_start(uint32_t id, const MediaSourceParams* p, MediaJobsSend send, void* user);
MediaJob* media_sink_job_start(uint32_t id, const MediaSinkParams* p, MediaJobsSend send, void* user);

/* LINK_PREPARE, LINK_PROBE, LINK_DEVICES, LINK_LIVE, LINK_CODECS */
MediaJob* media_task_job_start(uint32_t id, int type, const uint8_t* data, uint32_t n, MediaJobsSend send, void* user);

static inline int job_send(MediaJob* j, int type, const void* head, uint32_t hn, const void* data, uint32_t n, uint32_t max)
{
    return j->send(j->user, type, j->id, head, hn, data, n, max);
}

/* The next NAL of an Annex-B buffer from *at on: its position, and *at after it. 0 = no more. */
static inline uint32_t annexb_next(const uint8_t* d, uint32_t n, uint32_t* at)
{
    for (uint32_t i = *at; i + 3 < n; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { *at = i + 3; return i + 3; }
    return 0;
}

/* H.264: 1 = the frame has an IDR; *profile (may be NULL) gets the profile_idc of its SPS, if any. */
static inline int h264_look(const uint8_t* d, uint32_t n, int* profile)
{
    int key = 0;
    for (uint32_t at = 0, p; (p = annexb_next(d, n, &at)) != 0; )
    {
        int t = d[p] & 0x1F;
        if (t == 5) key = 1;
        if (t == 7 && p + 1 < n && profile) *profile = d[p + 1];
        if (t == 1 || t == 5) break;        /* the parameters come before the image */
    }
    return key;
}

#endif /* APPSERVER_MEDIA_JOB_H */
