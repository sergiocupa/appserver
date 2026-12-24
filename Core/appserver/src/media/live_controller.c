//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  live_controller: see live_controller.h.
//
//  HTTP only (item 3.5, 16/11): the transmission -- the session, the camera, the profile, the thread
//  and the memory window -- belongs to the media library (Core/MediaGateway/fragmenter/frag_live). This
//  file used to build the profile and call the core directly (the exception to rule M6).
//
//  Two differences from file fragmentation, now inside frag_live:
//   1) fragmentation runs on a thread of its OWN, not inside the request: live has no end, so
//      holding the HTTP connection until it finished would never return the page;
//   2) the output goes to a MEMORY WINDOW, not to the session folder. Reads return copies, so the
//      capture never waits for a slow socket.

#include "live_controller.h"
#include "frag_live.h"
#include "memory_pool.h"
#include "yason_build.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// ---- route/response helpers -------------------------------------------------

static void route_at(Message* message, int idx, char* out, size_t out_size)
{
    if (out_size > 0) out[0] = '\0';
    if (!message || idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int len = (int)s->Length;
    int n = len < (int)out_size - 1 ? len : (int)out_size - 1;
    memcpy(out, s->Content, (size_t)n);
    out[n] = '\0';
}

static void respond_element(Message* message, Element* root, int status)
{
    StringX* s = yb_render(root);
    if (s)
    {
        message->Response = message_response_create_content(status, APPLICATION_JSON, s->Content, (int)s->Length);
        yb_free_render(s);
    }
    else message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    yb_free(root);
}

static void respond_error(Message* message, int status, const char* msg)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 0);
    yb_str(root, "error", (char*)msg);
    respond_element(message, root, status);
}

static void playlist_url(const char* id, char* url, size_t n) { snprintf(url, n, "/api/live/media/%s/live.m3u8", id); }

// ---- actions ------------------------------------------------------------------

static void live_start(Message* message, const char* id)
{
    FragLiveState e; char err[160];
    if (!frag_live_start(id, &e, err, sizeof(err)))
    {
        // a wrong request (session that does not exist or is not a camera one) is 400; the rest, the server's
        // (the messages are the MediaGateway's: "session not found", "is not a camera")
        int bad_request = strcmp(err, "session not found") == 0 || strstr(err, "is not a camera") != 0;
        respond_error(message, bad_request ? HTTP_STATUS_BAD_REQUEST : HTTP_STATUS_INTERNAL_ERROR, err);
        return;
    }
    Element* root = yb_root_object();
    char url[256]; playlist_url(id, url, sizeof(url));
    yb_bool(root, "ok", 1);
    yb_str (root, "id", (char*)id);
    yb_int (root, "width",  e.width);
    yb_int (root, "height", e.height);
    yb_int (root, "fps",    e.qps);
    yb_str (root, "playlist", url);
    respond_element(message, root, HTTP_STATUS_OK);
}

static void live_stop(Message* message, const char* id)
{
    int was_running = frag_live_stop(id);
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_bool(root, "wasRunning", was_running ? 1 : 0);
    respond_element(message, root, HTTP_STATUS_OK);
}

static void live_status(Message* message, const char* id)
{
    FragLiveState e;
    Element* root = yb_root_object();
    if (frag_live_state(id, &e))
    {
        char url[256]; playlist_url(id, url, sizeof(url));
        yb_bool(root, "live",     e.is_live ? 1 : 0);
        yb_int (root, "width",    e.width);
        yb_int (root, "height",   e.height);
        yb_int (root, "fps",      e.qps);
        yb_int (root, "segments", e.segment_count);
        yb_int (root, "lastSeq",  e.last_seq);
        yb_str (root, "encoder",  e.encoder);
        yb_str (root, "error",    e.error);
        yb_str (root, "notice",   e.notice);          // interrupted and starting again: not the end
        yb_str (root, "playlist", url);
    }
    else yb_bool(root, "live", 0);
    respond_element(message, root, HTTP_STATUS_OK);
}

// Reading the window: the library returns a copy, and sending happens without any lock.
static void live_media(Message* message, const char* id, const char* file)
{
    char play[4096]; uint8_t* data = 0; int size = 0, play_len = 0;
    if (strcmp(file, "live.m3u8") == 0)    play_len = frag_live_playlist(id, play, sizeof(play));
    else if (strcmp(file, "init.mp4") == 0) frag_live_init_part(id, 0, &data, &size);
    else if (strncmp(file, "init-", 5) == 0 && atoi(file + 5) > 0) frag_live_init_part(id, atoi(file + 5), &data, &size);
    else if (strncmp(file, "seg-", 4) == 0) frag_live_segment(id, atoll(file + 4), &data, &size);

    if (play_len > 0)
    {
        message->Response = message_response_create_content(HTTP_STATUS_OK, APPLICATION_MPEGURL, play, play_len);
        return;
    }
    if (data && size > 0)
    {
        message->Response = message_response_create_content(HTTP_STATUS_OK, VIDEO_MP4, (char*)data, size);
        memop_free_raw(data);   // the response copied the content
        return;
    }
    // No transmission, or a segment that already left the window: 404 is what the player expects.
    message->Response = message_response_create_text(HTTP_STATUS_NOT_FOUND, "not available");
}

Element* appmedia_live_route(Message* message)
{
    if (!message) return 0;

    // Anchored on "live" so it does not depend on the prefix configured in appserver_create.
    int base = -1;
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 4 && memcmp(s->Content, "live", 4) == 0) { base = i; break; }
    }
    if (base < 0) { respond_error(message, HTTP_STATUS_BAD_REQUEST, "invalid route"); return 0; }

    char action[32], id[80], file[64];
    route_at(message, base + 1, action, sizeof(action));
    route_at(message, base + 2, id,     sizeof(id));
    route_at(message, base + 3, file,   sizeof(file));

    if (strcmp(action, "media") == 0)  { live_media(message, id, file); return 0; }
    if (strcmp(action, "start") == 0)  { live_start(message, id);  return 0; }
    if (strcmp(action, "stop") == 0)   { live_stop(message, id);   return 0; }
    if (strcmp(action, "status") == 0) { live_status(message, id); return 0; }

    respond_error(message, HTTP_STATUS_BAD_REQUEST, "invalid action (start|stop|status|media)");
    return 0;
}

void appmedia_live_shutdown_all(void) { frag_live_stop_all(); }
