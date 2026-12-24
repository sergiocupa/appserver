//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Internal to media_link: the pieces of work with a beginning and an end (preparing a file, reading
//  one, listing the devices, a live HLS). Whoever asks waits on its own thread; what the work says is queued and
//  handed over there. docs/plano-isolamento-midia.html, phase 5.

#ifndef APPSERVER_MEDIA_TASKS_H
#define APPSERVER_MEDIA_TASKS_H

#include "media_link.h"

typedef struct MediaTasks MediaTasks;

typedef struct MediaTasksHost
{
    int  (*Deliver)(void* user, int type, uint32_t id, const void* data, uint32_t n);
    void (*Restart)(void* user, const char* why);   /* ends the media process; not called without one */
    int  Separate;                                  /* 1 = the work is in the media process */
    void* User;
    MediaIncidents* Incidents;                      /* NULL = none */
} MediaTasksHost;

MediaTasks* media_tasks_create(const MediaTasksHost* host);
/* Whoever is still waiting is told to give up, and is waited for. What the media process or the jobs still
 * send can come until they are stopped: close, stop them, and only then destroy. */
void media_tasks_close(MediaTasks* t);
void media_tasks_destroy(MediaTasks* t);

void media_tasks_process(MediaTasks* t, int generation);        /* 0 = it fell */
void media_tasks_take(MediaTasks* t, int type, uint32_t id, const uint8_t* d, uint32_t n);
/* The process is about to be ended for another reason: the fall is not held against the files in hand. */
void media_tasks_excuse(MediaTasks* t);

int media_tasks_prepare(MediaTasks* t, const char* tag, const FragWork* w, FragWorkInfoFn info, void* info_user,
                        const GwFeedback* fb, GwControl* ctl, int crash_limit, FragWorkMemory* mem);
MediaProbeResult media_tasks_probe(MediaTasks* t, const char* path, int with_id, MediaProbed* out, int crash_limit, int timeout_ms);
int media_tasks_live(MediaTasks* t, const char* tag, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl);
MediaDevices* media_tasks_devices(MediaTasks* t, int backends, int timeout_ms);

#define MEDIA_CODECS_NO_ANSWER (-100)
/* LINK_CODECS: the modules, and codec_plugin_unload's answer. */
int media_tasks_codecs(MediaTasks* t, const MediaCodecAsk* ask, MediaCodecModule* out, int max, int* count, int timeout_ms);
/* Ends the work of a task that is running; its owner hears 'why' as the error. 1 = the first time. */
int media_tasks_end(MediaTasks* t, uint32_t id, const char* why);
int media_tasks_who(MediaTasks* t, uint32_t id, char* kind, size_t kn, char* session, size_t sn, char* source, size_t cn);

#endif /* APPSERVER_MEDIA_TASKS_H */
