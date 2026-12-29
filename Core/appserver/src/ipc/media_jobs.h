//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  The media work (docs/plano-isolamento-midia.html, steps 2.1 to 2.3): sources that produce encoded
//  frames (file or camera) and sinks that record and decode what a browser sends. It runs in
//  appserver-media, or inside the server when there is one process only, always behind the messages
//  of media_link_proto.h.
//
//  Each stream has its own thread, which owns its source, decoder and encoder from opening to
//  closing. media_jobs_handle never does media work: a stream stuck in a driver does not stop the
//  others, nor the answers to the supervisor.

#ifndef APPSERVER_MEDIA_JOBS_H
#define APPSERVER_MEDIA_JOBS_H

#include "media_link_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MediaJobs MediaJobs;

/* Delivers a message in two pieces (either may be empty). Called by the threads of the streams; must
 * not wait. pending_max: refuse if more than this is still waiting to be delivered (0 = no limit
 * besides the channel's own). 1 = taken; 0 = refused. */
typedef int (*MediaJobsSend)(void* user, int type, uint32_t stream, const void* head, uint32_t head_n,
                             const void* data, uint32_t n, uint32_t pending_max);

MediaJobs* media_jobs_create(MediaJobsSend send, void* user);
/* A message of the server. 1 = known type. */
int  media_jobs_handle(MediaJobs* j, int type, uint32_t stream, const uint8_t* data, uint32_t n);
int  media_jobs_count(MediaJobs* j);
/* Each source, recording, preparation and live stream gets the memory balance of a session in the log
 * (app_log_session_begin). For the media process: in a single process the server's sessions already have it. */
void media_jobs_balance(MediaJobs* j);
/* Test hook: the newest source stops for good, as if stuck in a driver. openings: and the ones that
 * are to be opened from here on do not answer. */
void media_jobs_stall(MediaJobs* j, int openings);
/* Closes every stream (the recordings are published) and waits for their threads. */
void media_jobs_destroy(MediaJobs* j);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_MEDIA_JOBS_H */
