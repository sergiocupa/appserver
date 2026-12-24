//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Entry point for image-prediction AIs (docs/plano-primeiro-uso-appserver.html, group 11).
//  The AI sees decoded frames (I420) of a source by its stream URL ("camera:", "camera:<dev>");
//  it never sees RTP, SDP, NAL units or segments. Its result (JSON) goes back tied to the frame
//  number and capture instant, and the server delivers it with the video to whoever watches
//  (RTC direct: the "ai" field of the frame object; StreamPlayer: the 'object' event).
//
//  Pace: each subscriber has a bounded queue (default 2 frames). When the AI is slower than the
//  camera, the oldest waiting frame is dropped and counted; the video to viewers never waits.
//
//  Two ways to use it:
//    in process (C):  ai_subscribe("camera:", on_frame, me, 2); ... ai_publish_result(...)
//                     on_frame runs on a thread of the subscription, never on the camera's.
//    local route (Python, any language):
//        GET  /api/ai/frame/camera[/<dev>]  the newest frame: a 32-byte header ("AIF1", u64 frame
//                                            number, i64 capture us, i32 width, i32 height, 4 zero
//                                            bytes) then the I420 bytes (204 = no frame yet: the
//                                            first read asks for frames; open the stream and retry)
//        POST /api/ai/result {"source","frame","capture","result":{...}}
//        GET  /api/ai/stats
//    Example: test/appservertester/ai/example_predict.py

#ifndef APPSERVER_AI_H
#define APPSERVER_AI_H

#include <stdint.h>
#include <stddef.h>
#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AiFrame
{
    const char*    source;
    uint64_t       number;
    int64_t        capture_us;
    int            width, height;
    const uint8_t* y; const uint8_t* u; const uint8_t* v;   /* I420, tightly packed: strides w, w/2, w/2 */
} AiFrame;

typedef void (*AiFrameFn)(void* user, const AiFrame* f);

/* Subscribes to the frames of 'source' ("*" = any). queue 0 = 2. Returns an id (>0) or 0. */
int  ai_subscribe(const char* source, AiFrameFn fn, void* user, int queue);
void ai_unsubscribe(int id);
/* The result of the AI for a frame (any JSON value; an object is expected). */
void ai_publish_result(const char* source, uint64_t number, int64_t capture_us, const char* json);

/* Producer side (the controllers). ai_wants is cheap: call it before copying anything. */
int  ai_wants(const char* source);
void ai_offer_i420(const char* source, uint64_t number, int64_t capture_us, int w, int h,
                   const uint8_t* y, int sy, const uint8_t* u, int su, const uint8_t* v, int sv);
/* The newest result of 'source' not yet older than 2 s: length written to json (0 = none). */
int  ai_result_newest(const char* source, uint64_t* number, int64_t* capture_us, char* json, size_t cap);

/* Route "ai" (registered by appstart_attach). */
Element* ai_route(Message* message);

#ifdef __cplusplus
}
#endif

#endif
