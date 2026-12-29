//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Public API of the media routes (see appserver_media.h).

#include "appserver_media.h"
#include "video_controller.h"
#include "session_controller.h"
#include "device_controller.h"
#include "live_controller.h"
#include "frag_session.h"
#include "frag_process.h"
#include "frag_live.h"
#include "disk_guard.h"
#include "appserver_log.h"
#include "../ipc/media_link.h"
#include "yason_build.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int        g_crash_limit;

/* The preparation asked by the routes: the session stays here, the file goes to the media process. */
static int run_prepare(void* user, const char* session_id, const FragWork* w, FragWorkInfoFn info, void* info_user,
                       const GwFeedback* fb, GwControl* ctl, FragWorkMemory* mem)
{
    return media_link_prepare((MediaLink*)user, session_id, w, info, info_user, fb, ctl, g_crash_limit, mem);
}

static int run_live(void* user, const char* session_id, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl)
{
    return media_link_live((MediaLink*)user, session_id, w, store, fb, ctl);
}

static MediaLink* g_media;            /* the media work: in its own process or, without one, in this one */

AppMediaConfig appmedia_config_default(void)
{
    AppMediaConfig c;
    memset(&c, 0, sizeof c);
    c.PublicPrefix = "/hls";
    c.MinFreeMB = 1024;
    c.MediaProcess = 1;
    c.MediaHeartbeatMs = 1000;
    c.MediaStallMs = 5000;
    c.SessionStallMs = 3000;
    c.PrepareCrashLimit = 2;
    return c;
}

// GET /api/media/disk: what the disk guard sees.
static Element* disk_route(Message* message)
{
    DiskGuardState s;
    disk_guard_state(&s);
    Element* root = yb_root_object();
    yb_str(root, "state", s.Critical ? "critical" : s.Low ? "low" : "ok");
    yb_int(root, "freeBytes", s.FreeBytes);
    yb_int(root, "totalBytes", s.TotalBytes);
    yb_int(root, "minFreeBytes", s.MinFreeBytes);
    yb_int(root, "libraryBytes", s.LibraryBytes);
    yb_int(root, "libraryMaxBytes", s.LibraryMaxBytes);
    yb_int(root, "removed", s.Removed);
    yb_int(root, "removedBytes", s.RemovedBytes);
    StringX* t = yb_render(root);
    yb_free(root);
    message->Response = t ? message_response_create_content(HTTP_STATUS_OK, APPLICATION_JSON, t->Content, (int)t->Length)
                          : message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    if (t) yb_free_render(t);
    return 0;
}

// The "media" block of GET /api/health: the media process and its last incident.
static int health_part(void* user, char* out, size_t cap)
{
    static const char* const STATE[] = { "stopped", "starting", "up", "waiting" };
    MediaLink* l = (MediaLink*)user;
    MediaSupervisorInfo f;
    MediaIncidentSummary last;
    int separate = media_link_separate(l);
    media_link_info(l, &f);
    Element* root = yb_root_object();
    yb_str(root, "mode", separate ? "separate" : "single");
    if (separate)
    {
        yb_str(root, "state", STATE[f.State]);
        yb_int(root, "pid", f.Pid);
        yb_num(root, "upSeconds", f.UpSeconds, 1);
        yb_int(root, "rssBytes", (long long)f.RssBytes);
        yb_int(root, "poolLiveBlocks", f.LiveBlocks);
        yb_int(root, "poolReservedBytes", (long long)f.ReservedBytes);
        if (f.Pool[0]) { yb_str(root, "poolInstance", f.Pool); yb_int(root, "poolInstances", f.Instances); }
        yb_int(root, "starts", f.Generation);
        yb_int(root, "failures", f.Failures);
        yb_int(root, "hangs", f.Hangs);
        if (f.LastCause[0]) yb_str(root, "lastCause", f.LastCause);
        if (media_incidents_last(media_link_incidents(l), &last))
        {
            Element* e = yb_object(root, "lastIncident");
            yb_str(e, "id", last.Id);
            yb_str(e, "kind", last.Kind);
            yb_str(e, "cause", last.Cause);
            if (last.RestartMs >= 0) yb_int(e, "restartMs", last.RestartMs);
            yb_int(e, "sessions", last.Sessions);
            yb_int(e, "back", last.Back);
            yb_int(e, "lost", last.Lost);
        }
    }
    StringX* t = yb_render(root);
    yb_free(root);
    int n = t && (size_t)t->Length < cap ? (int)t->Length : 0;
    if (n) memcpy(out, t->Content, (size_t)n + 1);
    yb_free_render(t);
    return n;
}

// GET /api/media/incidents: the last failures of the media process, newest first (media_incident.h). It has
// paths and stacks: same rule as /api/health.
static Element* incidents_route(Message* message)
{
    if (!appserver_health_allowed(message)) return 0;
    StringX* t = media_incidents_json(media_link_incidents(g_media));
    const char* none = "{\"folder\":\"\",\"incidents\":[]}";
    message->Response = message_response_create_content(HTTP_STATUS_OK, APPLICATION_JSON, t ? t->Content : (char*)none, t ? (int)t->Length : (int)strlen(none));
    yb_free_render(t);
    return 0;
}

// ---- codecs: GET /api/media/codecs, POST /api/media/codecs/load[?name=h265], POST /api/media/codecs/unload?name=h265[&force=1]
// They are plugins: one copied to the folder is found by the next session that asks for it, with no command.
// Same rule as /api/health for who may call.

static void codec_user(Element* list, const MediaCodecUser* u)
{
    Element* e = yb_array_object(list);
    yb_str(e, "kind", u->Kind);
    yb_str(e, "session", u->Session);
    yb_str(e, "source", u->Source);
}

static void codec_list(Element* root, const MediaCodecs* c)
{
    Element* list = yb_array(root, "codecs");
    for (int i = 0; c && i < c->Count; i++)
    {
        const MediaCodecState* m = &c->Codec[i];
        Element* e = yb_array_object(list);
        yb_str(e, "name", !strncmp(m->Info.Name, "codec_", 6) ? m->Info.Name + 6 : m->Info.Name);
        yb_str(e, "state", m->Info.Blocked ? "removed" : m->Info.Loaded ? "loaded" : m->Info.Error[0] ? "failed" : "available");
        yb_bool(e, "installed", m->Info.Installed);
        if (m->Info.Error[0]) yb_str(e, "error", m->Info.Error);
        Element* users = yb_array(e, "users");
        for (int k = 0; k < m->Users; k++) codec_user(users, &m->User[k]);
    }
}

static void respond_json(Message* message, Element* root, int status)
{
    StringX* t = yb_render(root);
    yb_free(root);
    message->Response = t ? message_response_create_content(status, APPLICATION_JSON, t->Content, (int)t->Length)
                          : message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    if (t) yb_free_render(t);
}

/* ?name=h265 -> "codec_h265". 0 = missing or not a name. */
static int codec_param(Message* message, char* out, size_t cap)
{
    const char* v = message_query_get(message, "name");
    if (!v || !v[0] || strlen(v) > 20) return 0;
    for (const char* p = v; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'))) return 0;
    snprintf(out, cap, "codec_%s", v);
    return 1;
}

static Element* codecs_route(Message* message)
{
    if (!appserver_health_allowed(message)) return 0;
    char action[16] = "", name[32] = "";
    for (int i = 0; i + 1 < message->Route.Count; i++)
    {
        StringX* a = (StringX*)message->Route.Items[i], * b = (StringX*)message->Route.Items[i + 1];
        if (a->Length == 6 && !memcmp(a->Content, "codecs", 6)) { snprintf(action, sizeof action, "%.*s", (int)b->Length, b->Content); break; }
    }
    int load = !strcmp(action, "load"), unload = !strcmp(action, "unload"), named = codec_param(message, name, sizeof name);
    Element* root = yb_root_object();
    if ((action[0] && !load && !unload) || (unload && !named) || (load && !named && message_query_get(message, "name")))
    {
        yb_bool(root, "ok", 0);
        yb_str(root, "error", action[0] && !load && !unload ? "unknown action: load or unload" : "name: the codec, as in name=h265");
        respond_json(message, root, HTTP_STATUS_BAD_REQUEST);
        return 0;
    }
    if ((message->Cmd == CMD_POST) != (load || unload))
    {
        yb_bool(root, "ok", 0);
        yb_str(root, "error", load || unload ? "use POST" : "use GET");
        respond_json(message, root, HTTP_STATUS_METHOD_NOT_ALLOWED);
        return 0;
    }
    if (!unload)
    {
        MediaCodecs* c = media_link_codecs(g_media, load, named ? name : NULL);
        yb_bool(root, "ok", c != NULL);
        if (c) codec_list(root, c); else yb_str(root, "error", "the media process did not answer");
        media_codecs_free(c);
        respond_json(message, root, c ? HTTP_STATUS_OK : HTTP_STATUS_SERVICE_UNAVAILABLE);
        return 0;
    }
    static const char* const RESULT[] = { "removed", "in-use", "unknown", "stuck", "no-answer" };
    static const char* const SAYS[] = { NULL, "the codec is in use; force=1 ends the sessions that use it", "there is no such codec here",
                                        "something still holds the codec; its sessions were ended", "the media process did not answer" };
    static const int STATUS[] = { HTTP_STATUS_OK, HTTP_STATUS_CONFLICT, HTTP_STATUS_NOT_FOUND, HTTP_STATUS_CONFLICT, HTTP_STATUS_SERVICE_UNAVAILABLE };
    const char* force = message_query_get(message, "force");
    MediaCodecRemoval* r = (MediaCodecRemoval*)calloc(1, sizeof *r);
    if (!r) { yb_free(root); message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "out of memory"); return 0; }
    MediaCodecs* c = media_link_codec_unload(g_media, name, force && (!strcmp(force, "1") || !strcmp(force, "true")), 0, r);
    yb_bool(root, "ok", r->Result == MEDIA_CODEC_REMOVED);
    yb_str(root, "result", RESULT[r->Result]);
    if (SAYS[r->Result]) yb_str(root, "error", SAYS[r->Result]);
    yb_int(root, "ms", r->Ms);
    yb_bool(root, "mediaRestarted", r->Restarted);
    Element* ended = yb_array(root, "ended");
    for (int i = 0; i < r->Ended; i++) codec_user(ended, &r->User[i]);
    codec_list(root, c);
    respond_json(message, root, STATUS[r->Result]);
    media_codecs_free(c);
    free(r);
    return 0;
}

// Next to the server's log.
static void incident_dir(char* out, size_t cap)
{
    snprintf(out, cap, "%s", app_log_path());
    gw_path_normalize(out);
    char* cut = strrchr(out, '/');
    size_t n = cut ? (size_t)(cut + 1 - out) : 0;
    snprintf(out + n, cap - n, "incidents");
}

int appmedia_attach(FunctionBindList* bind, const AppMediaConfig* cfg)
{
    AppMediaConfig c = cfg ? *cfg : appmedia_config_default();
    int result = 1;
    if (!c.LibraryPath || !c.LibraryPath[0] || !frag_session_init(c.LibraryPath)) result = 0;
    frag_set_public_prefix(c.PublicPrefix && c.PublicPrefix[0] ? c.PublicPrefix : "/hls");
    if (c.DefaultCutMode && c.DefaultCutMode[0] && !frag_set_default_cut_mode(c.DefaultCutMode) && result) result = 2;
    if (c.LeakScan) frag_session_set_leak_scan(1);
    if (result) disk_guard_start(c.LibraryPath, c.MinFreeMB, c.LibraryMaxMB);
    if (result && !g_media)
    {
        MediaSupervisorConfig m = media_supervisor_config_default();
        m.ExePath = c.MediaProcessPath;
        m.HeartbeatMs = c.MediaHeartbeatMs;
        m.HangMs = c.MediaStallMs;
        m.TestHooks = app_test_hooks();
        m.SessionStallMs = c.SessionStallMs;
        char dir[1100];
        incident_dir(dir, sizeof dir);
        m.IncidentDir = dir;
        g_media = media_link_create(c.MediaProcess ? &m : NULL);
        media_link_server_set(g_media);
        g_crash_limit = c.PrepareCrashLimit;
        if (g_media) appserver_health_part("media", health_part, g_media);
        if (g_media) { frag_set_runner(run_prepare, g_media); frag_live_set_runner(run_live, g_media); }
    }
    if (bind)
    {
        // Long routes run on the long lane, outside the workers that serve the short routes:
        //   video/prepare  : writes the upload and parses the MP4 before answering
        //   media/devices  : enumerates hardware (may take seconds on Windows)
        // The streams (prepare-stream, prepare-dash, convert) are SHORT: they start a job and subscribe
        // to its topic; the minutes of work run in the job, not in the handler.
        app_add_receiver_long(bind, "video/prepare", appmedia_video_prepare);
        app_add_receiver(bind, "video/prepare-stream", appmedia_video_hls, true);
        app_add_receiver(bind, "video/prepare-dash", appmedia_video_dash, true);
        app_add_receiver(bind, "video/convert", appmedia_video_convert, true);
        app_add_receiver(bind, "session", appmedia_session_route, true);
        app_add_receiver_long(bind, "media/devices", appmedia_device_route);
        app_add_receiver(bind, "media/disk", disk_route, true);
        app_add_receiver(bind, "media/incidents", incidents_route, true);
        app_add_receiver_long(bind, "media/codecs", codecs_route);          // a removal waits for the sessions to close
        app_add_receiver(bind, "live", appmedia_live_route, true);
    }
    return result;
}

int appmedia_detach(int timeout_ms)
{
    appmedia_live_shutdown_all();
    int left = frag_session_cancel_all(timeout_ms);   // each session being prepared becomes "cancelled"
    frag_set_runner(NULL, NULL);
    frag_live_set_runner(NULL, NULL);
    media_link_server_set(NULL);
    appserver_health_part(NULL, NULL, NULL);
    media_link_destroy(g_media);
    g_media = NULL;
    disk_guard_stop();
    return left;
}
