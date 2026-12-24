//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  First use, "Open file" mode. The coordination only: the session state lives in session.json
//  (frag_session), the preparation is the same DASH job as /api/video/prepare-dash (one per
//  folder and codec), and the upload is written by the video controller. What this file adds is
//  the decision -- reuse, join or start -- and one answer with the mode, the effective
//  configuration, the state and the next action.
//
//  States (field "state") and the next action (field "next") the page runs:
//    not-found     the session does not exist                         select-file
//    no-source     the session exists, without the source video       select-file
//    not-prepared  source present, no DASH output yet                 prepare
//    preparing     the DASH job is running ("progress" = its SSE)     wait
//    busy          another preparation runs in this session           wait
//    ready         manifest published ("play" = its URL)             play
//    failed        the last preparation failed                        retry
//    cancelled     the last preparation was cancelled                 retry
//    invalid       the uploaded file is not a readable video          select-file

#include "start_controller.h"
#include "appserver_log.h"
#include "../media/video_controller.h"
#include "../media/disk_guard.h"
#include "frag_session.h"
#include "frag_process.h"
#include "../ipc/media_link.h"   // the file and the drivers are read in the media process
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>


// The decision (look at the video's folder, adopt the upload, start the job) runs under one lock.
// Without it, two uploads of the same new video both saw "no folder yet", and the second adopt
// replaced the source the first job was about to read. The upload and the MP4 parse stay outside.
static xmutex_t g_decide;
static int      g_decide_ready;

void appstart_controller_init(void)
{
    if (!g_decide_ready) { thread_mutex_init_inline(&g_decide); g_decide_ready = 1; }
}

// ---- small helpers -------------------------------------------------------------------------------

static void route_at(Message* message, int idx, char* out, size_t out_size)
{
    if (out_size > 0) out[0] = '\0';
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int n = (int)(s->Length < (int)out_size - 1 ? s->Length : (int)out_size - 1);
    memcpy(out, s->Content, n);
    out[n] = '\0';
}

// Index of the "start" segment; the segments before it are the API prefix (e.g. "/api").
static int route_base(Message* message, char* prefix, size_t prefix_size)
{
    prefix[0] = '\0';
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 5 && memcmp(s->Content, "start", 5) == 0)
        {
            size_t o = 0;
            for (int k = 0; k < i && o + 2 < prefix_size; k++)
            {
                StringX* p = (StringX*)message->Route.Items[k];
                o += (size_t)snprintf(prefix + o, prefix_size - o, "/%.*s", (int)p->Length, p->Content);
            }
            return i;
        }
    }
    return -1;
}

static int read_header(Message* message, const char* name, char* out, size_t out_size)
{
    size_t name_len = strlen(name);
    out[0] = '\0';
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* f = message->Fields.Items[i];
        if (!f || f->Name.Length != (int)name_len) continue;
        int equal = 1;
        for (int c = 0; c < f->Name.Length && equal; c++)
            equal = tolower((unsigned char)f->Name.Content[c]) == tolower((unsigned char)name[c]);
        if (!equal) continue;
        const char* v = f->Param.Value.Content;
        int len = (int)f->Param.Value.Length, s = 0, o = 0;
        while (s < len && (v[s] == ' ' || v[s] == '\t')) s++;
        for (int k = s; k < len && o < (int)out_size - 1; k++) out[o++] = v[k];
        out[o] = '\0';
        return o;
    }
    return 0;
}

static void url_decode(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o + 1 < cap; i++)
    {
        if (in[i] == '%' && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2]))
        {
            char h[3] = { in[i + 1], in[i + 2], 0 };
            out[o++] = (char)strtol(h, 0, 16); i += 2;
        }
        else out[o++] = in[i];
    }
    out[o] = '\0';
}

static int file_exists(const char* path)
{
    FILE* f = 0;
    if (fopen_s(&f, path, "rb") != 0 || !f) return 0;
    fclose(f);
    return 1;
}

// Direct child by name (yason_find_element searches the whole tree: "width" is in media, input
// and output).
static Element* child(Element* e, const char* name)
{
    if (!e) return 0;
    for (int i = 0; i < e->Children.Count; i++)
    {
        Element* c = (Element*)e->Children.Items[i];
        if (c && c->Name.Content && strcmp(c->Name.Content, name) == 0) return c;
    }
    return 0;
}

static const char* text_of(Element* e) { return e && e->Value.Content ? e->Value.Content : ""; }
static double num_of(Element* e) { return e && e->Value.Content ? atof(e->Value.Content) : 0.0; }

static void respond(Message* message, Element* root, int status)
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

static Element* simple_element(const char* mode, const char* state, const char* text, const char* next, const char* detail)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 0);
    yb_str(root, "mode", mode);
    yb_str(root, "state", state);
    yb_str(root, "message", text);
    yb_str(root, "next", next);
    if (detail && detail[0]) yb_str(root, "detail", detail);
    return root;
}

static void respond_simple(Message* message, int status, const char* state, const char* text, const char* next, const char* detail)
{
    respond(message, simple_element("file", state, text, next, detail), status);
}

// ---- state -----------------------------------------------------------------------------------------

typedef struct
{
    const char* state;
    const char* next;
    const char* text;        // plain language, for the page
    const char* codec;       // h264, or vp9 when the library already has that one
    char detail[256];        // the server's own message (failures), for whoever investigates
    char play[512];          // manifest URL when ready
    char progress[512];      // SSE of the running preparation
    double width, height, fps, duration;
    char title[256], file_name[512];
} FileState;

// Reads the state of 'id'. Only reads: starts nothing.
static void file_state(AppServerInfo* server, const char* id, const char* api_prefix, FileState* st)
{
    memset(st, 0, sizeof(*st));
    Element* js = frag_session_read(id);
    if (!js)
    {
        st->state = "not-found"; st->next = "select-file";
        st->text = "This session does not exist. Select a video to start a new one.";
        return;
    }

    Element* media = child(js, "media");
    Element* input = child(js, "input");
    st->width = num_of(child(media, "width"));
    st->height = num_of(child(media, "height"));
    st->duration = num_of(child(media, "duration"));
    st->fps = num_of(child(input, "fps"));
    if (st->width <= 0) st->width = num_of(child(input, "width"));
    if (st->height <= 0) st->height = num_of(child(input, "height"));
    snprintf(st->title, sizeof(st->title), "%s", text_of(child(media, "title")));
    snprintf(st->file_name, sizeof(st->file_name), "%s", text_of(child(media, "fileName")));

    char topic[192];
    appmedia_video_h264_topic(id, topic, sizeof(topic));
    int h264_running = server && app_job_running(server, topic);
    appmedia_video_dash_topic(id, 0, topic, sizeof(topic));
    int vp9_running = !h264_running && server && app_job_running(server, topic);
    int dash_running = h264_running || vp9_running;
    int any_running = frag_session_running(id);

    char source[900];
    int has_source = frag_session_source_path(id, source, sizeof(source)) && file_exists(source);

    // Ready: a DASH format was published and its manifest is on disk. H.264 is what the first use
    // prepares (any browser, hardware encoder and decoder); a library prepared earlier in VP9 is used as it is.
    static const char* const FORMAT[2][2] = { { "dash", "h264" }, { "dash-vp9", "vp9" } };
    const char* url = "";
    int ready = 0;
    st->codec = vp9_running ? "vp9" : "h264";
    for (int k = 0; k < 2 && !ready && !dash_running; k++)
    {
        url = text_of(child(child(js, "formats"), FORMAT[k][0]));
        if (!url[0]) continue;
        char dir[768], manifest[1024];
        const char* name = strrchr(url, '/');
        if (frag_session_dir(id, dir, sizeof(dir)))
        {
            snprintf(manifest, sizeof(manifest), "%s/%s", dir, name ? name + 1 : url);
            char* anchor = strchr(manifest + strlen(dir), '#');   // "#t=": where a cut file starts
            if (anchor) *anchor = '\0';
            ready = file_exists(manifest);
            if (ready) st->codec = FORMAT[k][1];
        }
    }

    const char* disk = text_of(child(js, "state"));
    snprintf(st->detail, sizeof(st->detail), "%s", text_of(child(js, "message")));

    if (dash_running)
    {
        st->state = "preparing"; st->next = "wait"; st->text = "Preparing the video.";
        if (vp9_running) snprintf(st->progress, sizeof(st->progress), "%s/video/prepare-dash/%s/vp9", api_prefix, id);
        else             snprintf(st->progress, sizeof(st->progress), "%s/video/prepare-stream/%s", api_prefix, id);
    }
    else if (ready)
    {
        st->state = "ready"; st->next = "play"; st->text = "The video is ready.";
        snprintf(st->play, sizeof(st->play), "%s", url);
    }
    else if (!has_source)
    {
        st->state = "no-source"; st->next = "select-file";
        st->text = "Add the source video to prepare this session.";
    }
    else if (any_running)
    {
        st->state = "busy"; st->next = "wait";
        st->text = "Another preparation is running in this session. Wait for it to finish.";
    }
    else if (strcmp(disk, "error") == 0)
    {
        st->state = "failed"; st->next = "retry";
        st->text = "The video could not be prepared. Try again; if it fails again, check the source file.";
    }
    else if (strcmp(disk, "cancelled") == 0)
    {
        st->state = "cancelled"; st->next = "retry";
        st->text = strstr(st->detail, "shut down") ? "The server stopped during the preparation. Prepare it again."
                                                   : "The preparation was cancelled. Prepare it again when you want.";
    }
    else
    {
        st->state = "not-prepared"; st->next = "prepare";
        st->text = "The video has not been prepared yet.";
    }
    if (strcmp(st->state, "failed") != 0 && strcmp(st->state, "cancelled") != 0) st->detail[0] = '\0';
    yb_free(js);
}

static Element* state_element(const char* id, const FileState* st, int reused, int* status)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", strcmp(st->state, "no-space") != 0);
    yb_str(root, "mode", "file");
    yb_str(root, "id", id);
    yb_str(root, "state", st->state);
    yb_str(root, "message", st->text);
    yb_str(root, "next", st->next);
    if (st->detail[0]) yb_str(root, "detail", st->detail);
    if (st->play[0]) yb_str(root, "play", st->play);
    if (st->progress[0]) yb_str(root, "progress", st->progress);
    yb_bool(root, "reused", reused);
    // What the server will use (or used): the defaults of the mode filled with the source's data.
    Element* eff = yb_object(root, "effective");
    yb_str(eff, "protocol", "dash");
    yb_str(eff, "codec", st->codec ? st->codec : "h264");
    yb_int(eff, "width", (long long)st->width);
    yb_int(eff, "height", (long long)st->height);
    yb_num(eff, "fps", st->fps, 3);
    yb_num(eff, "duration", st->duration, 3);
    yb_int(eff, "segmentSeconds", 2);
    Element* media = yb_object(root, "media");
    yb_str(media, "title", st->title);
    yb_str(media, "fileName", st->file_name);
    *status = strcmp(st->state, "not-found") == 0 ? HTTP_STATUS_NOT_FOUND
            : strcmp(st->state, "no-space") == 0 ? HTTP_STATUS_INSUFFICIENT_STORAGE : HTTP_STATUS_OK;
    return root;
}

static void respond_state(Message* message, const char* id, const FileState* st, int reused)
{
    int status;
    Element* root = state_element(id, st, reused, &status);
    respond(message, root, status);
}

// The page's text when the disk is nearly full (per thread: each request reads its own).
#ifdef _MSC_VER
static __declspec(thread) char g_no_space[300];
#else
static _Thread_local char g_no_space[300];
#endif

// Starts the preparation when the state asks for it; anything else (ready, running, no source) is
// left as it is; a nearly full disk gives "no-space". Returns the state after the decision.

static void prepare_if_needed(AppServerInfo* server, const char* id, const char* api_prefix, FileState* st)
{
    file_state(server, id, api_prefix, st);
    if (strcmp(st->state, "not-prepared") && strcmp(st->state, "failed") && strcmp(st->state, "cancelled")) return;
    if (disk_guard_refuses(g_no_space, sizeof g_no_space))
    {
        st->state = "no-space"; st->next = "free-space"; st->text = g_no_space;
        return;
    }
    int r = appmedia_video_h264_start(server, id);
    if (r < 0) app_log(APPLOG_ERROR, "start", NULL, NULL, "%s: out of memory starting the preparation\n", id);
    else app_log(APPLOG_INFO, "start", NULL, NULL, "%s: preparation %s\n", id, r ? "started" : "already running");
    file_state(server, id, api_prefix, st);
}

// ---- POST /api/start/file ------------------------------------------------------------------------

// The upload (or the copied file) is in session 'tmp' at 'source': which video it is decides
// whether it opens a new session or reuses the one that already has it. Consumes 'tmp'.
static Element* file_decide(AppServerInfo* server, const char* tmp, const char* source, const char* file_name, const char* prefix, int* status)
{
    MediaProbed* file = (MediaProbed*)calloc(1, sizeof(MediaProbed));
    MediaProbeResult read = file ? media_link_probe(media_link_server(), source, 1, file) : MEDIA_PROBE_UNAVAILABLE;
    if (read != MEDIA_PROBE_OK || !file->HasId)
    {
        free(file);
        frag_session_delete(tmp);
        if (read == MEDIA_PROBE_UNAVAILABLE)
        {
            *status = HTTP_STATUS_SERVICE_UNAVAILABLE;
            return simple_element("file", "unavailable", "The server could not read the file now. Try again in a moment.", "retry", "media process");
        }
        *status = HTTP_STATUS_BAD_REQUEST;
        if (read == MEDIA_PROBE_CRASHED)
            return simple_element("file", "invalid", "This file makes the reading fail and was not accepted. Select another file.", "select-file", "the media process fell reading it");
        return simple_element("file", "invalid", "This file is not a video the server can read. Select an MP4 file.", "select-file", "built-in MP4 parse refused the file");
    }

    char vid[32];
    snprintf(vid, sizeof(vid), "%s", file->Id);
    FileState st;
    int reused = 0, failed = 0;
    thread_mutex_lock_inline(&g_decide);
    // The same video was opened before: reuse its output, or follow the preparation in progress.
    if (frag_session_exists(vid))
    {
        file_state(server, vid, prefix, &st);
        reused = !strcmp(st.state, "ready") || !strcmp(st.state, "preparing") || !strcmp(st.state, "busy");
    }
    if (!reused)
    {
        int r = frag_session_adopt(tmp, vid);   // new folder: rename; existing one: the fresh source goes in
        if (r < 0) { reused = 1; file_state(server, vid, prefix, &st); }
        else if (r == 0) failed = 1;
        else
        {
            const FragPlan* plan = &file->Plan;
            frag_session_set_media(vid, &file->Meta, file_name, file->ByMetadata, plan->Duration, plan->Width, plan->Height);
            frag_session_set_input(vid, "file", "file:source.mp4", plan->VideoCodec, plan->Width, plan->Height, plan->Fps, plan->Duration);
            prepare_if_needed(server, vid, prefix, &st);
        }
    }
    thread_mutex_unlock_inline(&g_decide);
    free(file);

    if (reused || failed)
    {
        frag_session_delete(tmp);
        if (reused) app_log(APPLOG_INFO, "start", NULL, NULL, "%s: same video as session %s (%s); upload discarded\n", tmp, vid, st.state);
    }
    if (failed)
    {
        *status = HTTP_STATUS_INTERNAL_ERROR;
        return simple_element("file", "failed", "The server could not register the video. Try again.", "retry", "frag_session_adopt");
    }
    return state_element(vid, &st, reused, status);
}

static int copy_file(const char* from, const char* to)
{
    FILE* a = 0, * b = 0;
    if (fopen_s(&a, from, "rb") != 0 || !a) return 0;
    if (fopen_s(&b, to, "wb") != 0 || !b) { fclose(a); return 0; }
    static const size_t N = 1 << 20;
    char* buf = (char*)malloc(N);
    int ok = buf != 0;
    size_t n;
    while (ok && (n = fread(buf, 1, N, a)) > 0) ok = fwrite(buf, 1, n, b) == n;
    if (ok && ferror(a)) ok = 0;
    free(buf);
    fclose(a);
    if (fclose(b) != 0) ok = 0;
    return ok;
}

static int valid_session_id(const char* id)
{
    if (!id || !id[0] || strlen(id) >= 64) return 0;
    for (const char* p = id; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '-' || *p == '_')) return 0;
    return 1;
}

Element* appstart_file_plan(AppServerInfo* server, const char* ref, const char* prefix, int prepare, int* status)
{
    *status = HTTP_STATUS_OK;
    if (!ref || !ref[0]) { *status = HTTP_STATUS_BAD_REQUEST; return simple_element("file", "invalid", "Say which video: a library id or a file path.", "select-file", 0); }
    // a session of the library
    if (valid_session_id(ref) && frag_session_exists(ref))
    {
        FileState st;
        if (prepare)
        {
            thread_mutex_lock_inline(&g_decide);
            prepare_if_needed(server, ref, prefix, &st);
            thread_mutex_unlock_inline(&g_decide);
        }
        else file_state(server, ref, prefix, &st);
        return state_element(ref, &st, 1, status);
    }
    // a file on the server's disk: copied into a new session, then the same decision as the upload
    if (!file_exists(ref))
    {
        *status = HTTP_STATUS_NOT_FOUND;
        return simple_element("file", "not-found", "No video with this id in the library, and no file at this path on the server.", "select-file", ref);
    }
    if (disk_guard_refuses(g_no_space, sizeof g_no_space))
    { *status = HTTP_STATUS_INSUFFICIENT_STORAGE; return simple_element("file", "no-space", g_no_space, "free-space", 0); }
    char tmp[80], source[900];
    if (!frag_session_create("first-use", tmp, sizeof(tmp)))
    { *status = HTTP_STATUS_INTERNAL_ERROR; return simple_element("file", "failed", "The server could not create the session. Check the storage and try again.", "retry", "frag_session_create"); }
    if (frag_session_prepare_dir(tmp) != FRAG_DIR_OK || !frag_session_source_path(tmp, source, sizeof(source)) || !copy_file(ref, source))
    {
        frag_session_delete(tmp);
        *status = HTTP_STATUS_INTERNAL_ERROR;
        return simple_element("file", "failed", "The server could not copy the file into the library. Check the storage and try again.", "retry", ref);
    }
    const char* base = ref;
    for (const char* p = ref; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    return file_decide(server, tmp, source, base, prefix, status);
}

Element* appstart_file_route(Message* message)
{
    if (!message) return 0;
    char prefix[128];
    route_base(message, prefix, sizeof(prefix));
    AppServerInfo* server = app_request_server(message);

    if (message->ContentLength <= 0)
    { respond_simple(message, HTTP_STATUS_BAD_REQUEST, "invalid", "Select a video file.", "select-file", "empty body"); return 0; }
    if (disk_guard_refuses(g_no_space, sizeof g_no_space))
    { respond_simple(message, HTTP_STATUS_INSUFFICIENT_STORAGE, "no-space", g_no_space, "free-space", 0); return 0; }

    // The upload lands in a session of its own; only after knowing WHICH video it is does it go
    // to the video's folder -- or is discarded, when that folder already has it prepared.
    char tmp[80];
    if (!frag_session_create("first-use", tmp, sizeof(tmp)))
    { respond_simple(message, HTTP_STATUS_INTERNAL_ERROR, "failed", "The server could not create the session. Check the storage and try again.", "retry", "frag_session_create"); return 0; }

    char source[900], err[512] = { 0 };
    if (frag_session_prepare_dir(tmp) != FRAG_DIR_OK || !frag_session_source_path(tmp, source, sizeof(source))
        || !appmedia_video_save_body(message, source, err, sizeof(err)))
    {
        frag_session_delete(tmp);
        respond_simple(message, HTTP_STATUS_INTERNAL_ERROR, "failed", "The server could not save the file. Check the storage and try again.", "retry", err);
        return 0;
    }

    char name_raw[512], file_name[512];
    read_header(message, "X-File-Name", name_raw, sizeof(name_raw));
    url_decode(name_raw, file_name, sizeof(file_name));

    int status;
    Element* root = file_decide(server, tmp, source, file_name, prefix, &status);
    respond(message, root, status);
    return 0;
}

Element* appstart_route(Message* message)
{
    if (!message) return 0;
    char prefix[128];
    int base = route_base(message, prefix, sizeof(prefix));
    if (base < 0) { respond_simple(message, HTTP_STATUS_BAD_REQUEST, "invalid", "Invalid route.", "select-file", 0); return 0; }

    char action[32], id[80];
    route_at(message, base + 1, action, sizeof(action));
    route_at(message, base + 2, id, sizeof(id));
    if (!id[0] || strchr(id, '.') || strchr(id, '/') || strchr(id, '\\'))
    { respond_simple(message, HTTP_STATUS_BAD_REQUEST, "not-found", "Missing or invalid session id.", "select-file", "use state/<id> or prepare/<id>"); return 0; }

    AppServerInfo* server = app_request_server(message);
    FileState st;
    if (strcmp(action, "state") == 0) file_state(server, id, prefix, &st);
    else if (strcmp(action, "prepare") == 0)
    {
        thread_mutex_lock_inline(&g_decide);
        prepare_if_needed(server, id, prefix, &st);
        thread_mutex_unlock_inline(&g_decide);
    }
    else { respond_simple(message, HTTP_STATUS_NOT_FOUND, "invalid", "Unknown action.", "select-file", "use file, state/<id> or prepare/<id>"); return 0; }
    respond_state(message, id, &st, 0);
    return 0;
}

// ---- POST /api/start/camera ----------------------------------------------------------------------
//
// "Use camera". The server's camera: the devices are listed, the chosen one (or the first that the
// server can consume) is validated BEFORE anything opens it, and the answer carries the session
// request (/api/realtime/session) ready to send -- the page only negotiates (offer, candidates) and
// shows. The effective resolution and rate come back from the realtime session once it opens.
// The browser's camera: the two requests the server accepts -- receive only, or record.
//
// States: ready (next "connect"), no-camera (next "retry"), not-found (next "select-device"),
// unavailable (capture subsystem down; next "retry").

#include "device_enum.h"
#include "camera_select.h"
#include <time.h>

static void url_encode(const char* in, char* out, size_t cap)
{
    static const char* hexd = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && o + 4 < cap; p++)
    {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') out[o++] = (char)*p;
        else { out[o++] = '%'; out[o++] = hexd[*p >> 4]; out[o++] = hexd[*p & 15]; }
    }
    out[o] = '\0';
}

static int device_usable(const DevInfo* d)
{
    for (int k = 0; k < d->StreamCount; k++) if (d->Streams[k].Supported) return 1;
    return 0;
}

// The mode the capture will open when nothing is asked (the same rule: camera_select.h).
static void device_best_mode(const DevInfo* d, int* w, int* h, double* fps)
{
    *w = *h = 0; *fps = 0;
    CamMode* m = (CamMode*)calloc(CAM_MAX_MODES, sizeof(CamMode));
    if (!m) return;
    int i = camera_select(m, camera_modes_of(d, m, CAM_MAX_MODES), 0);
    if (i >= 0) { *w = m[i].Width; *h = m[i].Height; *fps = m[i].Fps; }
    free(m);
}

// Lists the cameras into 'arr' and picks one: the requested (wanted) or the first usable.
// 0 = chosen, 1 = cannot list (unavailable), 2 = requested not connected, 3 = none usable.
// *list_out stays alive for *chosen_out: the caller frees it (media_devices_free).
static int camera_pick(const char* wanted, Element* arr, MediaDevices** list_out, const DevInfo** chosen_out)
{
    MediaDevices* found = media_link_devices(media_link_server(), 0);
    DevList* list = found ? found->List : 0;
    int n = found ? found->Count : -1;
    const DevInfo* chosen = 0;
    int found_wanted = !wanted[0];
    for (int i = 0; list && i < n && i < list->Count; i++)
    {
        const DevInfo* d = &list->Items[i];
        if (strcmp(d->Kind, "camera") != 0) continue;
        Element* e = yb_array_object(arr);
        yb_str(e, "id", d->Id);
        yb_str(e, "name", d->Name);
        yb_bool(e, "usable", device_usable(d));
        if (wanted[0] && !strcmp(d->Id, wanted)) { found_wanted = 1; if (device_usable(d)) chosen = d; }
        if (!wanted[0] && !chosen && device_usable(d)) chosen = d;
    }
    *list_out = found;
    *chosen_out = chosen;
    return n < 0 ? 1 : !found_wanted ? 2 : !chosen ? 3 : 0;
}

Element* appstart_camera_plan(const char* wanted, const char* prefix, int* status_out)
{
    if (!wanted) wanted = "";

    Element* root = yb_root_object();
    yb_str(root, "mode", "camera");

    // The browser's camera: what the server accepts, so the page needs no protocol knowledge.
    char rec_name[64];
    time_t now = time(NULL); struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    strftime(rec_name, sizeof rec_name, "camera-%Y%m%d-%H%M%S", &tmv);
    char rec_body[128];
    snprintf(rec_body, sizeof rec_body, "record=%s&format=mp4", rec_name);
    char session_url[160];
    snprintf(session_url, sizeof session_url, "%s/realtime/session", prefix);
    Element* br = yb_object(root, "browser");
    yb_str(br, "session", session_url);
    yb_str(br, "receive", "receive=1");
    yb_str(br, "record", rec_body);
    yb_str(br, "recordName", rec_name);

    MediaDevices* list = 0;
    const DevInfo* chosen = 0;
    int pick = camera_pick(wanted, yb_array(root, "devices"), &list, &chosen);

    int status = HTTP_STATUS_OK;
    if (pick == 1)
    {
        yb_str(root, "state", "unavailable"); yb_str(root, "next", "retry");
        yb_str(root, "message", "The server could not list its cameras. Try again; if it persists, restart the server.");
        status = HTTP_STATUS_SERVICE_UNAVAILABLE;
    }
    else if (pick == 2)
    {
        yb_str(root, "state", "not-found"); yb_str(root, "next", "select-device");
        yb_str(root, "message", "That camera is no longer connected. Select another one.");
        status = HTTP_STATUS_NOT_FOUND;
    }
    else if (pick == 3)
    {
        yb_str(root, "state", "no-camera"); yb_str(root, "next", "retry");
        yb_str(root, "message", wanted[0] ? "This camera sends a format the server cannot use. Select another one."
                                          : "No camera on the server. Connect one and try again, or use this browser's camera.");
        status = HTTP_STATUS_NOT_FOUND;
    }
    else
    {
        int w, h; double fps;
        device_best_mode(chosen, &w, &h, &fps);
        char enc[1100], body[1200];
        url_encode(chosen->Id, enc, sizeof enc);
        snprintf(body, sizeof body, "camera=%s", enc);
        yb_str(root, "state", "ready"); yb_str(root, "next", "connect");
        yb_str(root, "message", "Camera ready to connect.");
        Element* dev = yb_object(root, "device");
        yb_str(dev, "id", chosen->Id);
        yb_str(dev, "name", chosen->Name);
        Element* ann = yb_object(root, "announced");   // the mode it should open with; the effective one comes from the session
        yb_int(ann, "width", w);
        yb_int(ann, "height", h);
        yb_num(ann, "fps", fps, 3);
        Element* ses = yb_object(root, "session");
        yb_str(ses, "url", session_url);
        yb_str(ses, "body", body);
        Element* eff = yb_object(root, "effective");
        yb_str(eff, "protocol", "webrtc");
        yb_str(eff, "codec", "h264");
    }
    yb_bool(root, "ok", status == HTTP_STATUS_OK);
    media_devices_free(list);
    *status_out = status;
    return root;
}

Element* appstart_camera_route(Message* message)
{
    if (!message) return 0;
    char prefix[128];
    route_base(message, prefix, sizeof(prefix));
    // Requested device: {"device":"<id>"} (empty = the first usable one).
    Element* obj = (Element*)message->Object;
    int status;
    Element* root = appstart_camera_plan(obj ? text_of(child(obj, "device")) : "", prefix, &status);
    respond(message, root, status);
    return 0;
}

// ---- GET/POST /api/start/direct --------------------------------------------------------------------
//
// "Connect RTC client" (RTC direct). Everything a native client needs to connect, from the server:
// address(es), port, TLS fingerprint (or plain TCP), the source new sessions get, the service
// state and the ready command line. POST {"source":"file","video":"<id>"} or
// {"source":"camera","device":"<id>"} sets the source of NEW sessions (the open ones keep theirs;
// a client switches with "open <id>" / "open camera"). The source is validated before it is set.
//
// States: ready (next "connect"), inactive (service off; next "enable"), no-source (no video and
// no camera chosen; next "select-source"), not-found (video or camera missing; next
// "select-file"/"select-device"), no-camera / unavailable (as in the camera route).

#include "../realtime_video/routes/direct_controller.h"

Element* appstart_direct_plan(const char* want, const char* want_video, const char* want_device, const char* host_header, int* status_out)
{
    if (!want) want = "";
    Element* root = yb_root_object();
    yb_str(root, "mode", "rtc");
    int status = HTTP_STATUS_OK;
    const char* state = "ready";
    const char* next = "connect";
    const char* msg = "Ready: connect the RTC client with the data below.";

    RtvDirectInfo info;
    if (!rtv_direct_info(&info))
    {
        yb_str(root, "state", "inactive"); yb_str(root, "next", "enable");
        yb_str(root, "message", "The RTC direct service is off. Set \"directPort\" (e.g. 5440) in the server's JSON and restart it.");
        yb_int(root, "port", info.port);
        yb_bool(root, "ok", 0);
        *status_out = HTTP_STATUS_SERVICE_UNAVAILABLE;
        return root;
    }

    // with a source: validate, then set
    if (!strcmp(want, "camera"))
    {
        MediaDevices* list = 0;
        const DevInfo* chosen = 0;
        int pick = camera_pick(want_device ? want_device : "", yb_array(root, "devices"), &list, &chosen);
        if (pick == 0)
        {
            rtv_direct_set_source(1, chosen->Id);
            Element* dev = yb_object(root, "device");
            yb_str(dev, "id", chosen->Id);
            yb_str(dev, "name", chosen->Name);
        }
        else
        {
            status = pick == 1 ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_NOT_FOUND;
            state = pick == 1 ? "unavailable" : pick == 2 ? "not-found" : "no-camera";
            next = pick == 2 ? "select-device" : "retry";
            msg = pick == 1 ? "The server could not list its cameras. Try again, or use a file."
                : pick == 2 ? "That camera is no longer connected. Select another one, or use a file."
                            : "No usable camera on the server. Connect one, or use a file.";
        }
        media_devices_free(list);
    }
    else if (!strcmp(want, "file"))
    {
        const char* v = want_video ? want_video : "";
        if (!v[0]) v = info.video;
        if (v[0] && rtv_direct_has_video(v)) rtv_direct_set_source(0, v);
        else
        {
            status = HTTP_STATUS_NOT_FOUND; state = v[0] ? "not-found" : "no-source"; next = "select-file";
            msg = v[0] ? "That video is not in the library (or it is not H.264). Open a file first, or use the camera."
                       : "No video in the library yet. Open a file first, or use the camera.";
        }
    }
    else if (want[0])
    {
        status = HTTP_STATUS_BAD_REQUEST; state = "invalid"; next = "select-source";
        msg = "Unknown source: use \"file\" or \"camera\".";
    }

    rtv_direct_info(&info);
    if (status == HTTP_STATUS_OK && !info.camera && !info.video[0])
    {
        state = "no-source"; next = "select-source";
        msg = "No source yet: open a file (it becomes the video of the RTC client) or choose the camera.";
    }

    // how to connect: the host the page used, plus the machine's addresses for other machines
    char host[256];
    snprintf(host, sizeof host, "%s", host_header ? host_header : "");
    char* colon = strrchr(host, ':');
    if (colon && !strchr(host, ']')) *colon = '\0';
    if (!host[0]) snprintf(host, sizeof host, "%s", info.n_addresses ? info.addresses[0] : "127.0.0.1");
    char server[300], cmd[700];
    snprintf(server, sizeof server, "%s:%d", host, info.port);
    if (info.tls) snprintf(cmd, sizeof cmd, "direct_client --server %s --fingerprint %s", server, info.fingerprint);
    else snprintf(cmd, sizeof cmd, "direct_client --server %s --no-tls", server);

    yb_str(root, "state", state);
    yb_str(root, "next", next);
    yb_str(root, "message", msg);
    yb_str(root, "source", info.camera ? "camera" : "file");
    yb_str(root, "video", info.video);
    if (info.camera) yb_str(root, "cameraDevice", info.device);
    yb_str(root, "host", host);
    yb_int(root, "port", info.port);
    yb_bool(root, "tls", info.tls);
    yb_str(root, "fingerprint", info.fingerprint);
    Element* addrs = yb_array(root, "addresses");
    for (int i = 0; i < info.n_addresses; i++) yb_array_str(addrs, info.addresses[i]);
    yb_int(root, "sessions", info.sessions);
    yb_int(root, "cameraSessions", info.camera_sessions);
    Element* con = yb_object(root, "connect");
    yb_str(con, "server", server);
    yb_str(con, "command", cmd);
    yb_str(con, "switchVideo", "open <id>");
    yb_str(con, "switchCamera", "open camera");
    Element* eff = yb_object(root, "effective");
    yb_str(eff, "protocol", info.tls ? "rtc-direct (TLS 1.3)" : "rtc-direct (plain TCP)");
    yb_str(eff, "codec", "h264");
    yb_bool(root, "ok", status == HTTP_STATUS_OK && strcmp(state, "ready") == 0);
    *status_out = status;
    return root;
}

Element* appstart_direct_route(Message* message)
{
    if (!message) return 0;
    Element* obj = (Element*)message->Object;
    char host[256];
    read_header(message, "Host", host, sizeof host);
    int status;
    Element* root = appstart_direct_plan(obj ? text_of(child(obj, "source")) : "", obj ? text_of(child(obj, "video")) : "",
                                         obj ? text_of(child(obj, "device")) : "", host, &status);
    respond(message, root, status);
    return 0;
}

// ---- /api/start/room -------------------------------------------------------------------------------
//
// "Create room". The server creates a WebRTC room with a generated id and returns two ways in:
//   organizer: the publish credential (participant + token, kept by the organizer's page) and the
//              viewer link to copy (with the addresses other machines can open);
//   viewer:    GET /api/start/room/<id>[/<participant>] says the room name, whether there is a
//              broadcast and the next step (wait / join / watch / wait-admission / gone).
// The page then uses the existing room routes (/api/rooms/join, connection, offer, candidates).
//
//   POST /api/start/room                 {"name":"...","lobby":false}
//   GET  /api/start/room/<id>[/<participant>]
//   POST /api/start/room/<id>/admit      {"token","participant"}   (organizer only: the token)
//   POST /api/start/room/<id>/reject     {"token","participant"}
//   POST /api/start/room/<id>/end        {"token"}                 ends the room (it is freed)
//
// When the publisher leaves, the room continues: viewers see "ended" and go back to waiting.

#include "../realtime_video/routes/room_controller.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_udp.h"

#define START_ROOMS 8
typedef struct StartRoom
{
    int  used, lobby, was_live;
    char id[64], label[81], token[65], organizer[64];
} StartRoom;
static StartRoom g_rooms[START_ROOMS];

static void random_hex(char* out, size_t bytes)
{
    unsigned char b[32];
    if (bytes > sizeof b) bytes = sizeof b;
    wrtc_random(b, bytes);
    for (size_t i = 0; i < bytes; i++) snprintf(out + i * 2, 3, "%02x", b[i]);
}

static StartRoom* start_room_find(const char* id)
{
    for (int i = 0; i < START_ROOMS; i++) if (g_rooms[i].used && !strcmp(g_rooms[i].id, id)) return &g_rooms[i];
    return 0;
}

// Viewer links: the host the page used (when it is not loopback) and the machine's IPv4 addresses.
static void viewer_links(Message* message, Element* root, const char* id)
{
    char host[256];
    read_header(message, "Host", host, sizeof host);
    const char* port = "";
    char* colon = strrchr(host, ':');
    if (colon && !strchr(host, ']')) { *colon = '\0'; port = colon + 1; }
    char first[400] = "";
    Element* arr = yb_array(root, "viewerLinks");
    int loop = !strcmp(host, "127.0.0.1") || !strcmp(host, "localhost") || !strcmp(host, "[::1]");
    if (host[0] && !loop)
    {
        snprintf(first, sizeof first, "http://%s%s%s/index.html?room=%s", host, port[0] ? ":" : "", port, id);
        yb_array_str(arr, first);
    }
    WrtcAddress ad[8];
    int n = wrtc_network_addresses(ad, 8, 0);
    for (int i = 0; i < n; i++)
    {
        char ip[64], link[400];
        if (ad[i].family != 4 || (ad[i].ip[0] == 169 && ad[i].ip[1] == 254) || wrtc_address_ip_text(&ad[i], ip, sizeof ip) != 0) continue;
        if (!strcmp(ip, host)) continue;
        snprintf(link, sizeof link, "http://%s%s%s/index.html?room=%s", ip, port[0] ? ":" : "", port, id);
        yb_array_str(arr, link);
        if (!first[0]) snprintf(first, sizeof first, "%s", link);
    }
    char local[400];
    snprintf(local, sizeof local, "http://%s%s%s/index.html?room=%s", host[0] ? host : "127.0.0.1", port[0] ? ":" : "", port, id);
    yb_str(root, "viewerLink", first[0] ? first : local);
    yb_str(root, "viewerLinkHere", local);
}

static void room_create(Message* message)
{
    Element* obj = (Element*)message->Object;
    const char* label = obj ? text_of(child(obj, "name")) : "";
    const char* lb = obj ? text_of(child(obj, "lobby")) : "";
    int lobby = !strcmp(lb, "true") || !strcmp(lb, "1");

    char id[64], hex[17], token[65], org[64];
    random_hex(hex, 4);
    snprintf(id, sizeof id, "room-%s", hex);
    random_hex(token, 32);
    random_hex(hex, 3);
    snprintf(org, sizeof org, "host-%s", hex);

    thread_mutex_lock_inline(&g_decide);
    StartRoom* slot = 0;
    for (int i = 0; i < START_ROOMS && !slot; i++)
        if (!g_rooms[i].used) slot = &g_rooms[i];
    int created = 0;
    RtvRoomResult r = slot ? rtv_rooms_create(id, lobby, token, org, ROLE_ADMIN, &created) : RTV_ROOM_FULL;
    if (r == RTV_ROOM_OK)
    {
        memset(slot, 0, sizeof *slot);
        slot->used = 1; slot->lobby = lobby;
        snprintf(slot->id, sizeof slot->id, "%s", id);
        snprintf(slot->label, sizeof slot->label, "%s", label[0] ? label : id);
        snprintf(slot->token, sizeof slot->token, "%s", token);
        snprintf(slot->organizer, sizeof slot->organizer, "%s", org);
    }
    thread_mutex_unlock_inline(&g_decide);

    Element* root = yb_root_object();
    yb_str(root, "mode", "room");
    if (r != RTV_ROOM_OK)
    {
        yb_bool(root, "ok", 0);
        yb_str(root, "state", r == RTV_ROOM_FULL ? "full" : "unavailable");
        yb_str(root, "next", r == RTV_ROOM_FULL ? "end-a-room" : "retry");
        yb_str(root, "message", r == RTV_ROOM_FULL ? "The server is at its room limit. End a room and try again." : "Rooms are not available on this server.");
        respond(message, root, r == RTV_ROOM_FULL ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_INTERNAL_ERROR);
        return;
    }
    yb_bool(root, "ok", 1);
    yb_str(root, "state", "created");
    yb_str(root, "next", "publish");
    yb_str(root, "message", "Room created. Publish your camera and share the viewer link.");
    yb_str(root, "id", id);
    yb_str(root, "name", slot->label);
    yb_bool(root, "lobby", lobby);
    Element* o = yb_object(root, "organizer");     // the publish credential: only in this answer
    yb_str(o, "participant", org);
    yb_str(o, "token", token);
    viewer_links(message, root, id);
    Element* eff = yb_object(root, "effective");
    yb_str(eff, "protocol", "webrtc room (forwarded, not re-encoded)");
    yb_str(eff, "codec", "h264 + opus");
    respond(message, root, HTTP_STATUS_OK);
}

Element* appstart_room_plan(const char* id, const char* participant, int* status_out)
{
    if (!participant) participant = "";
    *status_out = HTTP_STATUS_OK;
    thread_mutex_lock_inline(&g_decide);
    StartRoom* sr = start_room_find(id);
    StartRoom copy;
    if (sr) copy = *sr;
    thread_mutex_unlock_inline(&g_decide);

    RtvRoomSnapshot* snap = (RtvRoomSnapshot*)malloc(sizeof *snap);
    int exists = snap && rtv_rooms_snapshot(id, snap);
    Element* root = yb_root_object();
    yb_str(root, "mode", "room");
    yb_str(root, "id", id);
    if (!exists || !sr)
    {
        yb_bool(root, "ok", 0);
        yb_str(root, "state", "gone"); yb_str(root, "next", "gone");
        yb_str(root, "message", "This room does not exist (or it has ended).");
        free(snap);
        *status_out = HTTP_STATUS_NOT_FOUND;
        return root;
    }
    // the broadcast: the organizer's publication with video arriving
    int live = 0;
    for (int i = 0; i < snap->n_pub; i++) if (!strcmp(snap->pub[i].participant, copy.organizer) && snap->pub[i].video > 0) live = 1;
    if (live && !copy.was_live)
    {
        thread_mutex_lock_inline(&g_decide);
        if ((sr = start_room_find(id))) sr->was_live = 1;
        thread_mutex_unlock_inline(&g_decide);
    }
    int mine = -1, waiting = 0, viewers = 0;
    Element* wl = yb_array(root, "waiting");
    for (int i = 0; i < snap->n_part; i++)
    {
        if (participant[0] && !strcmp(snap->part[i].id, participant)) mine = snap->part[i].admission;
        if (snap->part[i].admission == ADMISSION_WAITING_LOBBY) { waiting++; yb_array_str(wl, snap->part[i].id); }
        if (snap->part[i].in_room && strcmp(snap->part[i].id, copy.organizer)) viewers++;
    }
    const char* state = live ? "live" : copy.was_live ? "ended" : "waiting-broadcast";
    const char* next, * msg;
    if (participant[0] && mine == ADMISSION_WAITING_LOBBY) { next = "wait-admission"; msg = "Waiting for the organizer to let you in."; }
    else if (participant[0] && (mine == ADMISSION_REJECTED || mine == ADMISSION_KICKED || mine == ADMISSION_REVOKED)) { next = "gone"; msg = "The organizer did not let you in."; }
    else if (participant[0] && mine < 0) { next = "join"; msg = live ? "Broadcast on: join to watch." : "Join the room; the video appears when the broadcast starts."; }
    else if (live) { next = "watch"; msg = "Broadcast on."; }
    else { next = "wait"; msg = copy.was_live ? "The broadcast ended. Waiting for it to start again." : "Waiting for the broadcast to start."; }
    yb_bool(root, "ok", 1);
    yb_str(root, "state", state);
    yb_str(root, "next", next);
    yb_str(root, "message", msg);
    yb_str(root, "name", copy.label);
    yb_bool(root, "lobby", copy.lobby);
    yb_bool(root, "live", live);
    yb_str(root, "publisher", copy.organizer);
    yb_int(root, "viewers", viewers);
    yb_int(root, "waitingCount", waiting);
    if (participant[0]) yb_str(root, "admission", mine < 0 ? "none" : rtv_admission_text((ParticipantAdmissionStatus)mine));
    free(snap);
    return root;
}

static void room_state(Message* message, const char* id, const char* participant)
{
    int status;
    Element* root = appstart_room_plan(id, participant, &status);
    respond(message, root, status);
}

static void room_organizer_action(Message* message, const char* id, const char* action)
{
    Element* obj = (Element*)message->Object;
    const char* token = obj ? text_of(child(obj, "token")) : "";
    const char* part = obj ? text_of(child(obj, "participant")) : "";
    thread_mutex_lock_inline(&g_decide);
    StartRoom* sr = start_room_find(id);
    int allowed = sr && token[0] && strlen(token) == strlen(sr->token) &&
                  wrtc_equal_constant_time(token, sr->token, strlen(token));
    if (allowed && !strcmp(action, "end")) memset(sr, 0, sizeof *sr);
    thread_mutex_unlock_inline(&g_decide);
    if (!sr) { respond_simple(message, HTTP_STATUS_NOT_FOUND, "gone", "This room does not exist (or it has ended).", "gone", 0); return; }
    if (!allowed) { respond_simple(message, HTTP_STATUS_FORBIDDEN, "forbidden", "Only the organizer (with the room credential) can do this.", "none", 0); return; }
    int closed = 0;
    RtvRoomResult r;
    if (!strcmp(action, "end")) r = rtv_rooms_end(id, &closed);
    else r = rtv_rooms_moderate(id, part, action, "", &closed);
    Element* root = yb_root_object();
    yb_str(root, "mode", "room");
    yb_bool(root, "ok", r == RTV_ROOM_OK);
    yb_str(root, "state", r == RTV_ROOM_OK ? (!strcmp(action, "end") ? "ended" : "done") : "refused");
    yb_str(root, "next", !strcmp(action, "end") ? "create" : "wait");
    if (!strcmp(action, "end")) yb_int(root, "connectionsClosed", closed);
    respond(message, root, r == RTV_ROOM_OK ? HTTP_STATUS_OK : HTTP_STATUS_BAD_REQUEST);
}

Element* appstart_room_route(Message* message)
{
    if (!message) return 0;
    char prefix[128];
    int base = route_base(message, prefix, sizeof(prefix));
    char id[64], third[64];
    route_at(message, base + 2, id, sizeof id);
    route_at(message, base + 3, third, sizeof third);
    int post = message->Cmd == CMD_POST;
    if (!id[0])
    {
        if (post) room_create(message);
        else respond_simple(message, HTTP_STATUS_BAD_REQUEST, "invalid", "POST to create a room; GET room/<id> to read one.", "create", 0);
        return 0;
    }
    if (post && (!strcmp(third, "admit") || !strcmp(third, "reject") || !strcmp(third, "end"))) room_organizer_action(message, id, third);
    else if (!post) room_state(message, id, third);
    else respond_simple(message, HTTP_STATUS_NOT_FOUND, "invalid", "Unknown action.", "none", "use admit, reject or end");
    return 0;
}
