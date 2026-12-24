//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Media routes of the appserver: the appserver coordinates the video library (upload,
//  preparation into HLS/DASH/file, sessions), the input devices and the live HLS; the MediaGateway
//  is the tool it calls.
//
//  Folder Core/appserver/src/media/:
//    /api/video/*          upload and preparation with progress over SSE (video_controller, sse_json)
//    /api/session/*        fragmentation sessions (session_controller)
//    /api/media/devices    cameras, encoders and decoders of the machine (device_controller)
//    /api/live/*           live HLS from a camera, in memory (live_controller)
//    /api/media/disk       free space, library size and limits (disk_guard)
//    /api/media/incidents  the last failures of the media process (media_incident); this machine only,
//                          as /api/health. Files in incidents/, next to the server's log
//    /api/media/codecs     the codec modules and who uses each one; POST .../load[?name=h265] and
//                          .../unload?name=h265[&force=1] (same rule of access as /api/health)
//
//  Usage: appmedia_config_default, fill in, appmedia_attach(bind, &cfg) before appserver_create;
//  appmedia_detach at the end. Configuration comes only from the caller.

#ifndef APPSERVER_MEDIA_H
#define APPSERVER_MEDIA_H

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AppMediaConfig
{
    const char* LibraryPath;     /* sessions root (one subfolder per session); required */
    const char* PublicPrefix;    /* how LibraryPath appears in URLs (default "/hls") */
    const char* DefaultCutMode;  /* cut file: "recode", "smart" or "copy"; NULL = recode */
    int         LeakScan;        /* reachability scan at the end of each session (mem_leak_watch.log) */
    /* Disk of the library (GET /api/media/disk shows it):
     *   MinFreeMB    below it, uploads, copies, preparations and recordings are refused (507, state
     *                "no-space", next "free-space"); below half of it, recordings in progress close.
     *                appmedia_config_default: 1024. 0 = no minimum.
     *   LibraryMaxMB over it, the library folders used least recently are deleted until it fits;
     *                never one being prepared, recorded or played, nor one written in the last
     *                minute. 0 = no limit (the default). */
    long long   MinFreeMB;
    long long   LibraryMaxMB;
    /* Media process: the video and audio work runs in appserver-media, a second process, so that a
     * failure there does not take the server down (docs/plano-isolamento-midia.html).
     *   MediaProcess      1 = on (the default); 0 = everything inside the server. When the executable
     *                     is not found, the log warns and the server goes on without it.
     *   MediaProcessPath  NULL = appserver-media next to the server's executable.
     *   MediaHeartbeatMs  between the questions the server asks it (0 = 1000).
     *   MediaStallMs      without an answer for this long, it is ended and started again (0 = 5000).
     *   SessionStallMs    a session whose source gives no sign of life for this long is opened again
     *                     (0 = 3000).
     *   PrepareCrashLimit a file whose preparation brought the process down this many times ends in
     *                     error instead of being tried again (0 = 2). */
    int         MediaProcess;
    const char* MediaProcessPath;
    int         MediaHeartbeatMs;
    int         MediaStallMs;
    int         SessionStallMs;
    int         PrepareCrashLimit;
} AppMediaConfig;

AppMediaConfig appmedia_config_default(void);

/* Initializes the library and registers the routes in 'bind'. 1 = ok; 2 = ok, but DefaultCutMode
 * was unknown (recode stays); 0 = the library root could not be initialized. */
int  appmedia_attach(FunctionBindList* bind, const AppMediaConfig* cfg);

/* Stops the live transmissions and cancels the preparations in progress, waiting up to
 * 'timeout_ms' for them to leave. Returns how many did not leave in time. */
int  appmedia_detach(int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_MEDIA_H */
