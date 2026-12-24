//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Stream by URL (docs/plano-primeiro-uso-appserver.html, step 8): whoever uses the server says
//  WHICH source; the server decides HOW it travels. One call opens any source, and the answer
//  (the "plan") says the protocol chosen and why, the effective values, the state, the next action
//  and how the client connects. The page side is the StreamPlayer class
//  (web/components/stream/stream-player.js); the native side is stream_client (RTC direct).
//
//  Source URLs:
//    file:<library id>  or  file:<path on the server>   a recorded video (a path is copied into the library)
//    camera:  or  camera:<device id>                    the server's camera
//    browser:                                           a browser's camera sent to the server
//    room:<id>                                          the publisher of a room (/api/start/room)
//    rtsp://, http(s)://                                extension point: answered "unsupported"
//  A text without a scheme is taken as file:.
//
//  Decision (one place, appstream.c):
//    recorded source, latency "any"   -> DASH (browser)       | RTC direct (native)
//    recorded source, latency "low"   -> WebRTC from the file (browser) | RTC direct (native)
//    camera                           -> WebRTC (browser)     | RTC direct (native)
//    browser camera                   -> WebRTC, the browser sends (receive only, or "record")
//    room                             -> WebRTC room subscription (browser only)
//
//  HTTP (stream_route):  POST /api/stream {"url","client":"browser|native","latency":"any|low","record":false}
//                        optional, live sources: "width","height","fps","bitrate" (bits per second)
//                        GET  /api/stream/<id>          state (the plan read again)
//                        POST /api/stream/<id>/close
//                        GET  /api/stream               open streams

#ifndef APPSERVER_STREAM_H
#define APPSERVER_STREAM_H

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AppStreamOptions
{
    const char* Client;      /* "browser" (default) or "native" */
    const char* Latency;     /* "any" (default) or "low": only a hint, the plan says what was chosen */
    int         Record;      /* browser: keep a recording of what the browser sends */
    const char* Host;        /* Host header the client used (addresses in the plan); may be NULL */
    const char* ApiPrefix;   /* "/api" by default */
    int         Width, Height, Fps;   /* live source: the closest mode the camera has; 0 = automatic */
    int         Bitrate;              /* bits per second; 0 = automatic. Both inside RtvConfig.Video */
} AppStreamOptions;

typedef struct AppStream
{
    char     Id[40];
    char     Protocol[24];   /* dash, webrtc, rtc-direct, none */
    char     State[32];
    char     Next[32];
    int      Status;         /* HTTP status of the plan */
    Element* Plan;           /* the whole plan as JSON; free with appstream_free */
} AppStream;

/* Opens (or validates and prepares) the source and returns the plan. 1 = a stream was registered
 * (even when its state still asks for an action, e.g. "preparing"); 0 = refused (out->Plan says why). */
int  appstream_open(AppServerInfo* server, const char* url, const AppStreamOptions* opt, AppStream* out);
/* The plan of an open stream, read again (state, next action). 0 = unknown id. */
int  appstream_state(AppServerInfo* server, const char* id, AppStream* out);
/* Forgets the stream. What lives on a connection (WebRTC, RTC direct) ends with the connection;
 * the client closes it (StreamPlayer.close does). 0 = unknown id. */
int  appstream_close(const char* id);
void appstream_free(AppStream* s);

/* Route "stream" (registered by appstart_attach). */
Element* appstream_route(Message* message);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_STREAM_H */
