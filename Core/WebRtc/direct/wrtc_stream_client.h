//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - level 5 (direct): the native side of "stream by URL" (docs/plano-primeiro-uso-appserver.html,
//  step 8.6). The same contract the page has with StreamPlayer: the application says WHICH source,
//  as a URL, and the server decides HOW it travels.
//
//      StreamClientConfig c = { .on_frame = got_frame, .user = me };
//      StreamClient* s = stream_client_open("http://127.0.0.1:8080", "camera:", &c);
//      while (running) stream_client_poll(s, 50);       // callbacks run here, on this thread
//      stream_client_close(s);
//
//  stream_client_open asks POST <api>/api/stream {"url","client":"native"}; the plan says the RTC
//  direct address, the fingerprint (TLS) and whether the session must ask for the source ("open
//  camera"). The client connects, asks for it, and from then on delivers frames (encoded, with the
//  capture instant), objects tied to a frame and the state. When the session fails or closes, it
//  reads the plan again and reconnects by itself (0.5 s to 8 s between attempts, 'max_attempts').
//
//  Limits: the API address is plain HTTP (an IPv4 address or "localhost"); the media goes by the
//  RTC direct session (TLS in the control channel when the server has a certificate). Rooms and
//  browser: sources are not for a native client: the plan says "unsupported" and open fails with
//  the server's message in stream_client_error().

#ifndef WRTC_STREAM_CLIENT_H
#define WRTC_STREAM_CLIENT_H

#include "direct/wrtc_direct.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct StreamClient StreamClient;

typedef enum StreamClientState
{
    STREAM_CLIENT_OPENING = 1,     /* asking the server, connecting */
    STREAM_CLIENT_PLAYING,         /* the session is active */
    STREAM_CLIENT_RECOVERING,      /* the session dropped: reconnecting by itself */
    STREAM_CLIENT_FAILED,          /* gave up (stream_client_error says why) */
    STREAM_CLIENT_CLOSED
} StreamClientState;

typedef struct StreamClientFrame
{
    int            video;          /* 1 = video, 0 = audio */
    const uint8_t* data;           /* encoded (Annex B for H.264) */
    size_t         n;
    uint32_t       ts;             /* RTP timestamp */
    int            key;
    int64_t        capture_ntp_us; /* capture instant on the server clock; -1 = not known yet */
    uint32_t       format;         /* WRTC_FORMAT_* of the flow */
} StreamClientFrame;

typedef struct StreamClientConfig
{
    void (*on_frame)(void* user, const StreamClientFrame* f);
    /* an object the server tied to a video frame (ts_ref = that frame's RTP timestamp) */
    void (*on_object)(void* user, uint8_t type, uint32_t ts_ref, const uint8_t* data, size_t n);
    void (*on_state)(void* user, StreamClientState state, const char* message);
    void (*on_message)(void* user, const char* text, size_t n);
    void* user;
    const char* latency;           /* "any" (default) or "low" */
    int max_attempts;              /* reconnections before FAILED; 0 = 5 */
    int verbose;                   /* 1 = print each step to stdout */
} StreamClientConfig;

/* Asks the server and connects. NULL only without memory or with an invalid api address;
 * otherwise check stream_client_state (FAILED with the reason in stream_client_error). */
StreamClient*     stream_client_open(const char* api, const char* url, const StreamClientConfig* cfg);
/* Runs the session for up to wait_ms (callbacks run inside). Returns the state. */
StreamClientState stream_client_poll(StreamClient* s, int wait_ms);
StreamClientState stream_client_state(const StreamClient* s);
const char*       stream_client_error(const StreamClient* s);
/* What the server chose: "rtc-direct", and the reason it gave. */
const char*       stream_client_protocol(const StreamClient* s);
const char*       stream_client_reason(const StreamClient* s);
const char*       stream_client_id(const StreamClient* s);
/* The session underneath (stats, messages); NULL while reconnecting. */
WrtcDirect*       stream_client_session(StreamClient* s);
int               stream_client_reconnections(const StreamClient* s);
void              stream_client_close(StreamClient* s);

/* One HTTP request to the API (used by open; exposed for the tools). method "GET"/"POST",
 * body may be NULL. Returns the HTTP status (0 = no answer); the body goes to out (NUL-terminated). */
int stream_client_http(const char* api, const char* method, const char* path, const char* body, char* out, size_t cap);
/* The text value of "key" in a JSON answer, the first one after 'after' (may be NULL). 0 = not found. */
int stream_client_json_text(const char* json, const char* after, const char* key, char* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* WRTC_STREAM_CLIENT_H */
