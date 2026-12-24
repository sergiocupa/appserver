//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  live_controller: LIVE camera transmission, fragmented in MEMORY (nothing on disk).
//
//    POST/GET  /api/live/start/<session>   -> opens the camera and starts fragmenting
//    GET       /api/live/stop/<session>    -> stops and frees the memory window
//    GET       /api/live/status/<session>  -> state, resolution, segments in the window
//    GET       /api/live/media/<session>/live.m3u8   -> live HLS playlist (window)
//    GET       /api/live/media/<session>/init.mp4    -> fMP4 init
//    GET       /api/live/media/<session>/seg-<n>.m4s -> segment
//
//  The configuration (camera, output codec, resolution, fps, bitrate) comes from session.json,
//  written by the UI at /api/session/config -- the same INPUT/OUTPUT as file fragmentation, with
//  no second parameter path.

#pragma once
#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

Element* appmedia_live_route(Message* message);

/* Stops every live transmission (called at the end of the process). */
void appmedia_live_shutdown_all(void);

#ifdef __cplusplus
}
#endif
