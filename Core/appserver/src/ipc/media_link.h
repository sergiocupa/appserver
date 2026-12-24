//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  The server's side of the media work (docs/plano-isolamento-midia.html, step 2.4): the controllers
//  open sources and sinks here and never touch a file, a camera or a codec. The work happens in the
//  media process or, without one (MediaProcess = 0, or the executable missing), on threads of the
//  server; whoever uses this does not see the difference.
//
//  When the media process falls, each source is opened again by itself once it is back: same
//  settings, from the position of the file where it was, with the session time going on. The owner
//  is told (OnState) and only waits. The same when one source alone stops giving signs of life
//  (SessionStallMs): it is opened again beside the stuck one and, if that does not work, the process is
//  restarted, with every session coming back. Without a media process a stuck source stays stuck.
//  A recording goes on too: what it had is published as it was at the fall, and the rest goes to another
//  part, from the next key frame. What the browser sends meanwhile is lost.
//
//  Callbacks: on the thread that brings the messages (one for all the streams with the media
//  process, the stream's own without it). They have to be short, must not wait for a lock held
//  during media_link_close, and must not call it. After media_link_close no callback is running.

#ifndef APPSERVER_MEDIA_LINK_H
#define APPSERVER_MEDIA_LINK_H

#include "media_link_proto.h"
#include "device_enum.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MediaLink MediaLink;
typedef struct MediaStream MediaStream;         /* a source or a sink */

typedef enum MediaLinkState
{
    MEDIA_LINK_DOWN = 0,    /* the media process fell: opened again as soon as it is back */
    MEDIA_LINK_BACK,        /* opened again; the next frame is a key frame */
    MEDIA_LINK_SOURCE,      /* the source changed state: media_link_source_status says to which */
    MEDIA_LINK_LOST         /* it is over: could not be opened again */
} MediaLinkState;

typedef struct MediaStreamEvents
{
    void (*OnVideo)(void* user, const MediaVideoHead* h, const uint8_t* data, uint32_t n);
    void (*OnAudio)(void* user, const MediaAudioHead* h, const uint8_t* data, uint32_t n);
    void (*OnImage)(void* user, const MediaImageHead* h, const uint8_t* i420, uint32_t n);
    void (*OnWantsKey)(void* user);             /* sink: ask the browser for a key frame */
    void (*OnState)(void* user, MediaLinkState state, const char* why);
    void* User;
} MediaStreamEvents;                            /* any of them may be NULL */

/* process = NULL: the work inside the server. OnState, OnMessage and User of it are not used. */
MediaLink* media_link_create(const MediaSupervisorConfig* process);
/* The one the server's controllers share (NULL = none); appmedia creates it and takes it away. */
MediaLink* media_link_server(void);
void media_link_server_set(MediaLink* l);
/* Closes what is still open. No other call may be running. */
void media_link_destroy(MediaLink* l);
int  media_link_separate(MediaLink* l);         /* 1 = there is a media process */
void media_link_info(MediaLink* l, MediaSupervisorInfo* out);
MediaIncidents* media_link_incidents(MediaLink* l);     /* NULL = no media process */
void media_link_fault(MediaLink* l, const char* name);     /* tests: provokes a failure in the media process */

/* Waits for the answer up to timeout_ms (also for the process to come back, if it is starting again).
 * NULL = did not open; 'out' says why. */
MediaStream* media_link_source_open(MediaLink* l, const MediaSourceParams* p, const MediaStreamEvents* ev, MediaOpened* out, int timeout_ms);
MediaStream* media_link_sink_open(MediaLink* l, const MediaSinkParams* p, const MediaStreamEvents* ev, MediaOpened* out, int timeout_ms);

/* Orders to a source. They return at once and also hold for after a restart. */
void media_link_play(MediaStream* s);
void media_link_pause(MediaStream* s);
void media_link_seek(MediaStream* s, int64_t position_us);
void media_link_keyframe(MediaStream* s);
void media_link_rate(MediaStream* s, uint32_t network_bps);
void media_link_resize(MediaStream* s, int width, int height);
void media_link_images(MediaStream* s, int fps);            /* source or sink; 0 = no images */
void media_link_source_status(MediaStream* s, MediaSourceStatus* out);   /* the counters go on through the restarts */

/* What the browser sends. 1 = on its way; 0 = lost (no process now, or its queue is full). */
int  media_link_sink_video(MediaStream* s, const uint8_t* data, uint32_t n, uint32_t ts_90k, int key, int64_t capture_us);
int  media_link_sink_audio(MediaStream* s, const uint8_t* opus, uint32_t n, uint32_t ts_48k, int64_t capture_us);
void media_link_sink_status(MediaStream* s, MediaSinkStatus* out);      /* added up over the falls */

/* Asks it to close and returns: from here on no callback runs. media_link_left = 1 when it has closed
 * (or there is no process any more; a recording cut by the fall waits for the next one, which publishes it); then media_link_close(s, .., 0) frees it. For a thread that must
 * not wait for a slow device or a long recording. */
void media_link_leave(MediaStream* s);
int  media_link_left(MediaStream* s);

/* Closes and waits for it: afterwards the camera is free and the recording published ('sink' may be
 * NULL). 0 = no answer within timeout_ms (stuck, or the process fell). The stream is gone either way. */
int  media_link_close(MediaStream* s, MediaSinkStatus* sink, int timeout_ms);

/* ---- tasks. They wait on the caller's thread. ---- */

/* The work of a preparation (frag_work_run) of the library session 'session_id'; same contract, and the
 * events arrive on this thread. If the process falls it is started over, without telling 'fb' twice the
 * same; after 'crash_limit' falls (0 = 2) it ends in error: FRAG_ERR_CRASHED. */
int  media_link_prepare(MediaLink* l, const char* session_id, const FragWork* w, FragWorkInfoFn info, void* info_user,
                        const GwFeedback* fb, GwControl* ctl, int crash_limit, FragWorkMemory* mem);

/* A live HLS (frag_live_work_run): what it produces goes to 'store', until ctl->Stop. If the process falls,
 * or no segment comes for 20 s, it is started over and the playlist goes on, with a discontinuity. */
int  media_link_live(MediaLink* l, const char* session_id, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl);

typedef enum MediaProbeResult
{
    MEDIA_PROBE_OK = 0,
    MEDIA_PROBE_INVALID,                /* not a video the server can read */
    MEDIA_PROBE_CRASHED,                /* reading it brought the process down twice */
    MEDIA_PROBE_UNAVAILABLE             /* no process, or no answer in time */
} MediaProbeResult;

/* What the file is (frag_plan) and, with_id, which video (frag_video_id). 'out' is large, and must stay
 * where it is while its Plan is used. l = NULL reads it right here. */
MediaProbeResult media_link_probe(MediaLink* l, const char* path, int with_id, MediaProbed* out);

#define MEDIA_BACKENDS_MAX 128
typedef struct MediaDevices
{
    int          Count;                 /* < 0 = could not list; Why says it */
    DevList*     List;
    int          Backends;
    MediaBackend Backend[MEDIA_BACKENDS_MAX];
    char         Why[120];
} MediaDevices;

/* The cameras and, with 'backends', the codecs of the machine. A driver that does not answer in 15 s is
 * given up; the calls after it say so at once. NULL = no memory or shutting down. */
MediaDevices* media_link_devices(MediaLink* l, int backends);
void media_devices_free(MediaDevices* d);

/* ---- the codec modules. They are loaded by whoever does the media work, when a session asks for them. ---- */

#define MEDIA_CODECS_MAX 16
typedef struct MediaCodecUser { char Kind[12], Session[64], Source[260]; } MediaCodecUser;
typedef struct MediaCodecState
{
    CodecModuleInfo Info;               /* "codec_h265" */
    int             Users;
    MediaCodecUser  User[MEDIA_CODEC_USERS];
} MediaCodecState;
typedef struct MediaCodecs { int Count; MediaCodecState Codec[MEDIA_CODECS_MAX]; } MediaCodecs;

/* What there is. load = 1: also takes back what was removed and loads it ('module', or everything in the
 * folder with NULL). NULL = no answer. */
MediaCodecs* media_link_codecs(MediaLink* l, int load, const char* module);

typedef enum MediaCodecResult
{
    MEDIA_CODEC_REMOVED = 0,            /* its file is free. It stays out until media_link_codecs(load) */
    MEDIA_CODEC_IN_USE,                 /* nothing changed: the state says who uses it */
    MEDIA_CODEC_UNKNOWN,                /* no such module */
    MEDIA_CODEC_STUCK,                  /* its sessions were ended, but something still holds it */
    MEDIA_CODEC_NO_ANSWER
} MediaCodecResult;

typedef struct MediaCodecRemoval
{
    MediaCodecResult Result;
    int              Ended, Restarted, Ms;      /* sessions ended; the media process had to be restarted */
    MediaCodecUser   User[MEDIA_CODEC_USERS];   /* the ended ones */
} MediaCodecRemoval;

/* Takes a codec out. In use, it refuses; with 'force' nobody opens it any more, the sessions that use it are
 * ended and it waits for them, up to timeout_ms (0 = 10 s): then the media process is restarted without it,
 * and the sessions of the other codecs come back by themselves. The state as it was left (NULL = no memory). */
MediaCodecs* media_link_codec_unload(MediaLink* l, const char* module, int force, int timeout_ms, MediaCodecRemoval* out);
void media_codecs_free(MediaCodecs* c);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_MEDIA_LINK_H */
