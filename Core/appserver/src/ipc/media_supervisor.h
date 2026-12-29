//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Supervisor of the media process (docs/plano-isolamento-midia.html, steps 1.3 and 1.4): starts
//  appserver-media, watches it, ends it when it stops answering, starts it again, and tells its
//  owner "down" and "up" so that the sessions are opened again.
//
//  Crash:  the process ended without being told to. Known by its exit, within about 100 ms.
//  Hang:   it did not answer the pings for HangMs. It is ended and handled as a crash.
//  Restart: after BackoffFirstMs, doubling at each failure up to BackoffMaxMs; back to the first
//          value once the process stays up for StableMs.
//  The process never outlives the server: a job object (Windows) or the parent-death signal
//  (Linux) ends it even when the server is killed.

#ifndef APPSERVER_MEDIA_SUPERVISOR_H
#define APPSERVER_MEDIA_SUPERVISOR_H

#include "ipc_channel.h"
#include "media_incident.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MEDIA_IPC_VERSION 10             /* both sides come from the same build; checked in HELLO */

/* Messages of the supervisor itself. The media link uses numbers from MEDIA_MSG_LINK on. */
typedef enum MediaMsg
{
    MEDIA_MSG_HELLO = 1,    /* process -> server: MediaHello, the first message */
    MEDIA_MSG_READY,        /* process -> server: codecs loaded, takes work */
    MEDIA_MSG_PING,         /* server -> process: uint64 number */
    MEDIA_MSG_PONG,         /* process -> server: MediaPong */
    MEDIA_MSG_STOP,         /* server -> process: finish and exit */
    MEDIA_MSG_LOG,          /* process -> server: level byte, module\0 session\0 resource\0 text\0 */
    MEDIA_MSG_FAULT,        /* server -> process: name of the failure, "-name" when it is over (tests only) */
    MEDIA_MSG_NESTED,       /* process -> server: uint32 pid, answer to the "nest" fault (tests only) */
    MEDIA_MSG_LINK = 100
} MediaMsg;

typedef struct MediaHello { uint32_t Version, Pid; char Pool[160]; /* address of its xplatbase instance (appserver_memory.h) */ } MediaHello;
typedef struct MediaPong  { uint64_t Number; int64_t LiveBlocks; uint64_t ReservedBytes; int32_t Instances, Spare; } MediaPong;

typedef enum MediaProcState
{
    MEDIA_PROC_STOPPED = 0,
    MEDIA_PROC_STARTING,    /* started, not ready yet */
    MEDIA_PROC_UP,
    MEDIA_PROC_WAITING      /* fell; waiting to start again */
} MediaProcState;

typedef struct MediaSupervisorConfig
{
    const char* ExePath;          /* NULL = appserver-media next to the executable */
    int HeartbeatMs;              /* between pings (1000) */
    int HangMs;                   /* without an answer (5000) */
    int StartMs;                  /* to become ready (20000: loading the codecs from a cold disk) */
    int StopMs;                   /* to leave when asked, before being ended (3000) */
    int BackoffFirstMs, BackoffMaxMs, StableMs;   /* 500, 30000, 300000 */
    int SessionStallMs;           /* one stream without a sign of life (3000); used by media_link */
    int TestHooks;                /* the process accepts MEDIA_MSG_FAULT */
    const char* IncidentDir;      /* where media_link keeps the incidents (NULL = only in the log) */
    MediaIncidents* Incidents;    /* the supervisor's own records; the caller's, freed after the supervisor (NULL = none) */
    /* On the supervisor's thread, without any lock held: up 1 = ready, 0 = fell. 'generation' grows
     * at each start. Must not call media_supervisor_destroy. */
    void (*OnState)(void* user, int up, int generation);
    /* On the channel's reading thread: the messages that are not the supervisor's. */
    void (*OnMessage)(void* user, int type, uint32_t session, const uint8_t* data, uint32_t size);
    /* On the supervisor's thread, every 50 ms while the process is up; without any lock held. */
    void (*OnTick)(void* user);
    void* User;
} MediaSupervisorConfig;

typedef struct MediaSupervisorInfo
{
    MediaProcState State;
    long      Pid;                /* 0 = none */
    int       Generation;         /* starts so far */
    int       Failures;           /* crashes and hangs so far */
    int       Hangs;              /* of them, how many were hangs */
    int       BackoffMs;          /* wait used by the last restart */
    char      LastCause[160];     /* "" = never fell */
    int64_t   LiveBlocks;         /* xplatbase pool of the process, from the last answer */
    uint64_t  ReservedBytes;
    char      Pool[160];          /* its xplatbase instance ("" = not known yet), and how many it has: 1 is right */
    int       Instances;
    uint64_t  RssBytes;           /* memory of the process, from the system */
    double    UpSeconds;          /* since it got ready; 0 = it is not */
} MediaSupervisorInfo;

typedef struct MediaSupervisor MediaSupervisor;

MediaSupervisorConfig media_supervisor_config_default(void);

/* Starts the process on the supervisor's thread and returns at once. NULL = the executable does
 * not exist (or no memory): the log says so. */
MediaSupervisor* media_supervisor_create(const MediaSupervisorConfig* cfg);

/* Asks the process to leave, ends it after StopMs, and frees. */
void media_supervisor_destroy(MediaSupervisor* s);

/* Queues a message to the process; never waits. 0 = it is not up, or its queue is full. */
int  media_supervisor_send(MediaSupervisor* s, int type, uint32_t session, const void* data, uint32_t size);

/* The same, with the payload in two pieces (ipc_send_parts). */
int  media_supervisor_send_parts(MediaSupervisor* s, int type, uint32_t session, const void* head, uint32_t head_n, const void* data, uint32_t n);

/* Ends the process and starts another one, as if it had stopped answering ('why' goes to the log). */
void media_supervisor_restart(MediaSupervisor* s, const char* why);

/* Only from OnTick: the stacks of the process as it is now, for the next incident (media_dump_of). */
int  media_supervisor_dump(MediaSupervisor* s);

void media_supervisor_info(MediaSupervisor* s, MediaSupervisorInfo* out);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_MEDIA_SUPERVISOR_H */
