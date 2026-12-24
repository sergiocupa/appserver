//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Real-time video in the appserver: the appserver coordinates rooms, admission, moderation, live
//  WebRTC sessions and the direct session; WebRtc and the MediaGateway are the tools it calls.
//
//  Folder Core/appserver/src/realtime_video/:
//    core/    logic only (rooms, router, admission and moderation, quality, metadata timeline,
//             contracts, capture queue): no transport, no media, no HTTP (architecture rule M11).
//    routes/  HTTP routes and the wiring to WebRtc and the MediaGateway:
//               /api/rooms     rooms with several browsers (room_controller)
//               /api/realtime  server -> browser WebRTC session, recording, composition (realtime_controller)
//               /api/direct    direct session state (direct_controller)
//
//  Usage (whoever hosts the server): rtv_config_default, fill in, rtv_attach(bind, &cfg) before
//  appserver_create; rtv_detach at the end. Configuration comes only from the caller: nothing here
//  reads environment variables.

#ifndef APPSERVER_REALTIME_VIDEO_H
#define APPSERVER_REALTIME_VIDEO_H

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Live video (camera and re-encoded file), for WebRTC and for the direct session. 0 = automatic:
 * the camera mode closest to 1080p30, the bitrate from the size and frame rate that opened, and the
 * congestion control in charge inside [BitrateMin, BitrateMax]. A request (/api/stream,
 * /api/realtime/session) may ask for less than what is set here, never for more. */
typedef struct RtvVideoConfig
{
    int      Width, Height, Fps;        /* what to ask the camera for: the closest mode it has is used */
    unsigned BitrateStart;              /* bits per second; automatic: 4 Mb/s at 1080p30 */
    unsigned BitrateMin, BitrateMax;    /* automatic: 150 kb/s and 9 Mb/s at 1080p30 */
    int      KeyframeSeconds;           /* automatic: 10 s in WebRTC (the rest on request), 2 s in the direct session */
    int      ForwardH264;               /* 1 = a camera that already delivers H.264 is sent without re-encoding.
                                         * Off by default: the bitrate cannot follow the network and a key frame
                                         * cannot be asked for; when one of them is needed, or an AI wants the
                                         * frames, the session goes back to re-encoding by itself. */
} RtvVideoConfig;

typedef struct RtvConfig
{
    const char* LibraryPath;     /* library videos: <LibraryPath>/<id>/source.mp4 (required for realtime/direct) */
    const char* Acceleration;    /* live encoder: "sw", "hw" or NULL/"" (the selector decides) */
    int         EnableRooms;     /* /api/rooms */
    int         EnableRealtime;  /* /api/realtime */
    int         DirectPort;      /* direct session port; 0 = off */
    int         DirectTls;       /* direct session with TLS 1.3 */
    const char* DirectVideo;     /* default video id of the direct session (NULL = the first with source.mp4) */
    RtvVideoConfig Video;        /* size, frame rate, bitrate and key frames of the live video */
} RtvConfig;

/* Rooms and realtime on, direct session off, no library. */
RtvConfig rtv_config_default(void);

/* Registers the routes in 'bind' and starts what the configuration turns on. Returns how many of
 * the three parts started (rooms, realtime, direct); a part that fails to start answers 503. */
int  rtv_attach(FunctionBindList* bind, const RtvConfig* cfg);

/* Stops everything started by rtv_attach: closes sessions and connections and frees memory.
 * Calling it twice is harmless. */
void rtv_detach(void);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_REALTIME_VIDEO_H */
