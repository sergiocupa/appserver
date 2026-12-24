//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  realtime_controller: real signaling of our own WebRTC (phase 8.2 of docs/webrtc.html). One
//  connection (wrtc_connection) per client, in an engine of its own; the DataChannel is negotiated from
//  the start: it echoes what arrives and, with video (8.3), carries one object per frame sent.
//
//    POST /api/realtime/session                body: "video=<id>" or empty -> {"id"}: creates the connection
//                                              (with video: an H.264 track sending the library file)
//    POST /api/realtime/offer/<id>             body: client's SDP offer  -> {"sdp"}: the answer
//    GET  /api/realtime/server-offer/<id>      -> {"sdp"}: the server's offer (the client answers)
//    POST /api/realtime/answer/<id>            body: client's SDP answer
//    POST /api/realtime/candidate/<id>         body: client's "candidate:..." (empty = end)
//    GET  /api/realtime/candidates/<id>        -> {"candidates":[...],"end"}: the server's
//    GET  /api/realtime/state/<id>             -> connection, channel and message state
//    POST /api/realtime/close/<id>
//    GET  /api/realtime/state                  -> open sessions and live connections in the library
//
//  Session body: "video=<id>", "video2=<id>" (composition), "mode=live", "camera=<device>",
//  "record=<name>" with "format=mp4|hls", "segment=<ms>", "part=<ms>". Live: "width=", "height=",
//  "fps=", "bitrate=" (bits per second), inside the limits of RtvConfig.Video.

#pragma once
#include "appserver.h"
#include "appserver_realtime_video.h"

#ifdef __cplusplus
extern "C" {
#endif

Element* rtv_realtime_route(Message* message);
/* library_root: the video folder (<root>/<id>/source.mp4). acceleration: "sw", "hw" or NULL/"" (the
 * selector decides) for the live encoder. */
int      rtv_realtime_start(const char* library_root, const char* acceleration, const RtvVideoConfig* video);
void     rtv_realtime_stop(void);
/* The library folder in use (for tests and diagnostics). */
const char* rtv_realtime_library(void);

#ifdef __cplusplus
}
#endif
