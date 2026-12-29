//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Record of each failure of the media process, for diagnosis afterwards
//  (docs/plano-isolamento-midia.html, step 7.2). One incident = the process fell or was ended, or one
//  session got stuck alone. In <dir>, the last 10:
//      <id>.json   cause, last lines of its log, the stack, the sessions that were going on and
//                  whether each one came back
//      <id>.dmp    minidump (Windows)
//      <id>.txt    the stack of the thread that fell or, when stuck on Linux, of all of them
//  The id is the local time: 20261222-231501-123.
//
//  Any thread. Only media_incidents_flush (the supervisor's thread) and media_incidents_destroy write to
//  the disk, and media_incident_begin. Every function takes NULL and does nothing.

#ifndef APPSERVER_MEDIA_INCIDENT_H
#define APPSERVER_MEDIA_INCIDENT_H

#include "string_handler.h"
#include "yason.h"
#include "yason_element.h"
#include <stddef.h>
#include <stdint.h>

#define MEDIA_INCIDENTS_KEEP 10

typedef struct MediaIncidents MediaIncidents;

typedef enum { MEDIA_BACK_PENDING = 0, MEDIA_BACK_YES, MEDIA_BACK_NO, MEDIA_BACK_CLOSED /* closed before it came back */ } MediaBack;

/* What was going on. Key: the same for the whole life of the session or of the task. */
typedef struct MediaAffected
{
    uint64_t    Key;
    const char* Kind;               /* "source", "recording", "prepare", "live", "read", "devices" */
    const char* Session, * Source, * Codec, * Work, * Encoder;     /* NULL or "" = does not apply */
} MediaAffected;

typedef struct MediaIncidentCause
{
    const char* Kind;               /* "crash", "exit", "hang", "session" */
    const char* Text;
    long        Pid;
    int         Start, Failure, WaitMs;     /* which start of the process; how many failures so far; wait before the next */
    double      UpSeconds;
    const char* Pool;               /* its xplatbase instance (NULL = not known), and how many it had */
    int         Instances;
} MediaIncidentCause;

typedef struct MediaIncidentSummary
{
    char Id[32], Kind[12], Cause[160];
    int  RestartMs;                 /* -1 = not back yet; 0 for a session alone */
    int  Sessions, Back, Lost;
} MediaIncidentSummary;

MediaIncidents* media_incidents_create(const char* dir);        /* NULL = only in memory */
void            media_incidents_destroy(MediaIncidents* m);
const char*     media_incidents_dir(MediaIncidents* m);         /* "" = none */

/* A line of the process's log: the last ones go to the next incident. */
void media_incidents_line(MediaIncidents* m, int level, const char* module, const char* session, const char* text);

/* Takes the files pid-<pid>.* of media_dump. Writes the first version at once. 'id' gets the name ("" without m). */
void media_incident_begin(MediaIncidents* m, const MediaIncidentCause* c, char id[32]);
/* To the newest incident. */
void media_incident_affected(MediaIncidents* m, const MediaAffected* a);
/* The process is up again. */
void media_incidents_up(MediaIncidents* m);
/* In every incident where 'key' is still pending. */
void media_incidents_result(MediaIncidents* m, uint64_t key, MediaBack r);
/* Writes what changed, and one line in the log when an incident is over. */
void media_incidents_flush(MediaIncidents* m);

int  media_incidents_last(MediaIncidents* m, MediaIncidentSummary* out);        /* 0 = none since the server started */
/* { "folder", "incidents": [ newest first ] }, from the disk: those of before the server started too. */
StringX* media_incidents_json(MediaIncidents* m);               /* yb_free_render */

#endif /* APPSERVER_MEDIA_INCIDENT_H */
