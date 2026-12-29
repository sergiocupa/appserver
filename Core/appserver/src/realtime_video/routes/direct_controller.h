//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  direct_controller (WebRtc step 6.9): the server role of the direct session (Core/WebRtc/direct,
//  wrtc_client library) inside the appserver. Apps connect to the control channel (TCP, optional
//  TLS) and receive a library video (<library>/<id>/source.mp4) read by the MediaGateway and sent in
//  real time, plus one application object per frame. See direct_controller.c.
//
//    GET /api/direct  -> {"port":5440,"tls":false,"fingerprint":"","video":"<id>","sessions":[...]}
//
//  Control channel commands: "open <id>" switches the session video; the reply is "opened <id>" or
//  "could not open <id>". "open camera [<device>]" switches to the server's camera; the reply is
//  "opened camera WxH@fps" or "could not open camera" (and a session whose camera fails closes).

#pragma once
#include "appserver.h"
#include "appserver_realtime_video.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the direct session server. library_root = the library folder; video = default id (NULL or
 * empty = the first with source.mp4); acceleration = "sw", "hw" or NULL, for the camera. 1 = ok. */
int  rtv_direct_start(const char* library_root, int port, int tls, const char* video, const char* acceleration, const RtvVideoConfig* tuning);
void rtv_direct_stop(void);
Element* rtv_direct_route(Message* message);

/* First use (phase 3): the coordination route (/api/start/direct) reads and sets through these. */
typedef struct RtvDirectInfo
{
    int  active, port, tls, camera, sessions, camera_sessions;
    char fingerprint[128], video[64], device[400];
    int  n_addresses;
    char addresses[8][64];                               /* IPv4 of the active interfaces (no loopback) */
} RtvDirectInfo;
int  rtv_direct_info(RtvDirectInfo* out);                 /* 0 = service off (port/tls still filled) */
int  rtv_direct_set_source(int camera, const char* id);   /* default source of NEW sessions: camera (id = device) or file (id = video) */
void rtv_direct_set_tuning(const RtvVideoConfig* request); /* what NEW camera sessions ask for, inside the server's limits (NULL = the server's) */
int  rtv_direct_has_video(const char* id);                /* the library has <id>/source.mp4 with H.264 */

#ifdef __cplusplus
}
#endif
