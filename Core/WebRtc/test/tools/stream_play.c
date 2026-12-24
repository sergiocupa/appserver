//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  stream_play (T8.4): the native contract in use. Opens a source by URL with stream_client_open,
//  runs it for some seconds and prints what came: frames, key frames, objects (and those with an
//  AI result), states and reconnections. Last line: RESULT {json}. Exit 0 if video arrived.
//
//  usage: stream_play --api http://127.0.0.1:1234 --url camera:|file:<id> [--seconds 10] [--verbose]

#include "direct/wrtc_stream_client.h"
#include "base/wrtc_time.h"
#include "xplatbase.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Seen { long long video, keys, audio, objects, ai, recovering, failed; char last_error[300]; } Seen;

static void on_frame(void* u, const StreamClientFrame* f)
{
    Seen* s = (Seen*)u;
    if (f->video) { s->video++; if (f->key) s->keys++; } else s->audio++;
}

static void on_object(void* u, uint8_t type, uint32_t ts_ref, const uint8_t* data, size_t n)
{
    (void)type; (void)ts_ref;
    Seen* s = (Seen*)u;
    s->objects++;
    for (size_t i = 0; i + 5 < n; i++) if (!memcmp(data + i, "\"ai\":", 5)) { s->ai++; break; }
}

static void on_state(void* u, StreamClientState st, const char* msg)
{
    Seen* s = (Seen*)u;
    if (st == STREAM_CLIENT_RECOVERING) s->recovering++;
    if (st == STREAM_CLIENT_FAILED) { s->failed++; snprintf(s->last_error, sizeof s->last_error, "%s", msg); }
}

int main(int argc, char** argv)
{
    const char* api = "http://127.0.0.1:1234", * url = "camera:";
    double seconds = 10;
    int verbose = 0;
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--verbose")) verbose = 1;
        else if (i + 1 < argc && !strcmp(argv[i], "--api")) api = argv[++i];
        else if (i + 1 < argc && !strcmp(argv[i], "--url")) url = argv[++i];
        else if (i + 1 < argc && !strcmp(argv[i], "--seconds")) seconds = atof(argv[++i]);
        else { fprintf(stderr, "usage: stream_play --api http://host:port --url camera:|file:<id> [--seconds s] [--verbose]\n"); return 2; }
    }
    platform_init();
    setvbuf(stdout, NULL, _IONBF, 0);
    Seen s;
    memset(&s, 0, sizeof s);
    StreamClientConfig c;
    memset(&c, 0, sizeof c);
    c.on_frame = on_frame; c.on_object = on_object; c.on_state = on_state; c.user = &s; c.verbose = verbose;
    StreamClient* sc = stream_client_open(api, url, &c);
    if (!sc) { printf("RESULT {\"ok\":0,\"error\":\"invalid api address\"}\n"); return 1; }
    uint64_t end = wrtc_now_us() + (uint64_t)(seconds * 1e6);
    while (wrtc_now_us() < end && stream_client_poll(sc, 20) != STREAM_CLIENT_FAILED) {}
    StreamClientState st = stream_client_state(sc);
    char err[300];
    snprintf(err, sizeof err, "%s", s.last_error[0] ? s.last_error : stream_client_error(sc));
    for (char* p = err; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    printf("RESULT {\"ok\":%d,\"protocol\":\"%s\",\"state\":%d,\"video\":%lld,\"keys\":%lld,\"audio\":%lld,\"objects\":%lld,\"ai\":%lld,"
           "\"recovering\":%lld,\"reconnections\":%d,\"error\":\"%s\"}\n",
           s.video > 0 && st != STREAM_CLIENT_FAILED, stream_client_protocol(sc), (int)st, s.video, s.keys, s.audio, s.objects, s.ai,
           s.recovering, stream_client_reconnections(sc), s.video ? "" : err);
    int ok = s.video > 0;
    stream_client_close(sc);
    return ok ? 0 : 1;
}
