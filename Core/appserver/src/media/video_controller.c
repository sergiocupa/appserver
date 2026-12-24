//  Video routes: source upload and preparation requests (HLS, DASH, single file).
//
//  Layer: server. Here are the HTTP (headers, routes, upload body), the orchestration of the SOURCE
//  (where the uploaded file goes, in which session) and the translation of the processing events
//  into the SSE protocol the page consumes. What to do with the video -- resolution ladder, output
//  profile, cut file, gateway call, result record -- belongs to the MediaGateway
//  (fragmenter/frag_process.h): this file neither builds a profile nor opens a source.

#include "video_controller.h"
#include "appserver_log.h"

#ifdef _WIN32
#include <winsock2.h>   // before windows.h: otherwise winsock 1 comes in and conflicts
#include <direct.h>
#include <windows.h>
#endif
// SSE goes out through the server (app_subscribe / topics): this controller does not touch sockets.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#pragma comment(lib, "ws2_32.lib")

#include "frag_session.h" // session: state on disk, folder, library, cancellation
#include "frag_process.h" // processing: plan, ladder, execution and events
#include "../ipc/media_link.h" // reading the uploaded file (in the media process)
#include "sse_json.h"     // JSON text of the events for the page
#include "disk_guard.h"   // free space of the library

// Folder name that fits in a session id (frag_session refuses 64 or more).
#define FOLDER_MAX 64

// Per THREAD: each request runs on its own, and the text is written and read within the same
// request. Global, two simultaneous uploads mixed up the error messages.
#ifdef _MSC_VER
  static __declspec(thread) char g_last_error[512];
#else
  static _Thread_local char g_last_error[512];
#endif

static int write_input(Message* message, const char* path)
{
    // The previous file may have a transient lock (antivirus scanning the freshly created mp4, a
    // pending delete after rmdir, or a read in flight). Clears the attributes, deletes and retries a
    // few times until it is released.
    //
    // app_body_save: a big upload already arrived in a temporary file and is only MOVED here (no
    // copy); a small one, in memory, is written. The whole body used to stay in memory (a 1 GB video
    // = 1 GB of RAM) and was written again here.
#ifdef _WIN32
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);   // removes read-only before deleting
#endif
    DeleteFileA(path);

    for (int attempt = 0; attempt < 15; attempt++)
    {
        if (app_body_save(message, path)) return 1;
        Sleep(200);
    }
    sprintf_s(g_last_error, sizeof(g_last_error), "could not write the body to '%s' (%lld bytes, after retries)", path, (long long)message->ContentLength);
    app_log(APPLOG_WARN, "hls", NULL, NULL, "%s\n", g_last_error);
    return 0;
}

// Reads an HTTP header by name (case-insensitive) from message->Fields.
static int read_header(Message* message, const char* name, char* out, size_t out_size)
{
    size_t name_len = strlen(name);
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* field = message->Fields.Items[i];
        if (!field || field->Name.Length != (int)name_len)
            continue;

        int equal = 1;
        for (int c = 0; c < field->Name.Length; c++)
        {
            if (tolower((unsigned char)field->Name.Content[c]) != tolower((unsigned char)name[c]))
            {
                equal = 0;
                break;
            }
        }
        if (!equal)
            continue;

        const char* value = field->Param.Value.Content;
        int value_len = (int)field->Param.Value.Length;
        int start = 0;
        while (start < value_len && (value[start] == ' ' || value[start] == '\t'))
            start++;
        int copied = 0;
        for (int v = start; v < value_len && copied < (int)out_size - 1; v++)
            out[copied++] = value[v];
        out[copied] = '\0';
        return copied;
    }
    if (out_size > 0)
        out[0] = '\0';
    return 0;
}

// Keeps only characters safe for a subfolder name in <library>\<folder>.
static void sanitize_folder(const char* in, char* out, size_t out_size)
{
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o < out_size - 1; i++)
    {
        char ch = in[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
        {
            out[o++] = ch;
        }
    }
    out[o] = '\0';
    if (o == 0)
        strcpy_s(out, out_size, "current");
}

// Text for inside a JSON string: quotes, backslash and control characters escaped.
static void json_esc(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && o + 7 < cap; p++)
    {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
}

// %XX -> byte (the file name comes through encodeURIComponent: UTF-8 and spaces preserved).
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

// ---- Adapter: processing events (FragRun + GwEvent) -> SSE of the front-end protocol ----
// The text of each event is built in sse_json.c (tested without a server); here it is only published.
typedef struct
{
    AppJob*   job;                           // publishes on the job's topic (whoever follows subscribes)
    SseTracks tracks;                        // accumulated for the hls/dash "done"
}
SseAdapter;

static void sse_feedback(void* user, const FragRun* run, const GwEvent* ev)
{
    SseAdapter* a = (SseAdapter*)user; char buf[4096], slot[96];
    int how = sse_json_event(run, ev, &a->tracks, buf, sizeof(buf), slot, sizeof(slot));
    if (how == 1) app_job_publish(a->job, 0, buf);          // accumulates: every new subscriber receives it, in order
    else if (how == 2) app_job_publish(a->job, slot, buf);  // replaces: only the last of each slot is retained
}

// ---- Step 1: upload + plan (POST /video/prepare) ---------------------------

// The file was read: it goes to its place in the library, and the answer says what will be generated.
// 'folder' has FOLDER_MAX bytes and gets the final name.
static void prepare_answer(Message* message, char* folder, MediaProbed* file, int in_session)
{
    // Library: each video in the folder of its OWN hash (descriptive metadata or, without them, the
    // content). The session created by the screen gets its final name here; if the same video was
    // prepared before, it joins its folder. Outside a session (typed folder, legacy use), nothing changes.
    int by_meta = file->ByMetadata;
    char file_name[512] = { 0 };
    if (in_session)
    {
        const char* vid = file->Id;
        if (file->HasId)
        {
            int r = frag_session_adopt(folder, vid);
            if (r < 0)
            {
                message->Response = message_response_create_text(HTTP_STATUS_CONFLICT,
                    "This video is already being prepared (another session). Wait for it to finish or cancel it.");
                return;
            }
            if (r == 0)
            {
                message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Could not register the video; the previous session was kept.");
                return;
            }
            if (strcmp(folder, vid) != 0)
            {
                app_log(APPLOG_INFO, "hls", NULL, NULL, "session '%s' -> video folder '%s' (hash by %s)\n", folder, vid, by_meta ? "metadata" : "content");
                strcpy_s(folder, FOLDER_MAX, vid);
            }
        }
        char name_raw[512];
        read_header(message, "X-File-Name", name_raw, sizeof(name_raw));
        url_decode(name_raw, file_name, sizeof(file_name));
        frag_session_set_media(folder, &file->Meta, file_name, by_meta, file->Plan.Duration, file->Plan.Width, file->Plan.Height);
    }

    // Source stream statistics for the panel (no ffprobe).
    char v_fps[16]; sprintf_s(v_fps, sizeof(v_fps), "%.3f", file->Plan.Fps);
    const char* v_pixfmt = "yuv420p";   // typical 8-bit H.264/H.265 (the parse does not read pix_fmt)
    // Video bitrate measured on the samples (the ladder's ceiling); without it, the approximate total.
    int  v_bitrate = file->Plan.VideoBitrate > 0 ? file->Plan.VideoBitrate
                   : (file->Plan.Duration > 0.0) ? (int)((double)message->ContentLength * 8.0 / file->Plan.Duration) : 0;
    int  a_bitrate = file->Plan.AudioBitrate;   // measured on the audio samples (decides the copy on the audio ladder)

    // Returns the track plan (without fragmenting yet). Fragmentation happens in step 2 through an
    // EventSource on /video/prepare-stream/<folder>.
    // "hidden": a cut file without re-encoding -- the screen asks what to do with the hidden stretch
    // before fragmenting.
    char e_title[800], e_author[800], e_file[1600];
    json_esc(file->Meta.Title, e_title, sizeof(e_title)); json_esc(file->Meta.Author, e_author, sizeof(e_author)); json_esc(file_name, e_file, sizeof(e_file));
    char json[6144];
    int offset = sprintf_s(json, sizeof(json),
        "{\"folder\":\"%s\",\"media\":{\"title\":\"%s\",\"author\":\"%s\",\"fileName\":\"%s\",\"hashFrom\":\"%s\"},"
        "\"duration\":%.3f,\"width\":%d,\"height\":%d,\"segmentDuration\":%d,"
        "\"hidden\":{\"seconds\":%.3f,\"frames\":%d,\"recorded\":%.3f},"
        "\"stream\":\"/api/video/prepare-stream/%s\",\"dashStream\":\"/api/video/prepare-dash/%s\","
        "\"source\":{\"vcodec\":\"%s\",\"pixfmt\":\"%s\",\"fps\":\"%s\",\"vbitrate\":%d,\"acodec\":\"%s\",\"achannels\":%d,\"asamplerate\":%d,\"abitrate\":%d},"
        "\"tracks\":[",
        folder, e_title, e_author, e_file, by_meta ? "metadata" : "content",
        file->Plan.Duration, file->Plan.Width, file->Plan.Height, file->Plan.SegmentSeconds,
        file->Plan.HiddenSeconds, file->Plan.HiddenFrames, file->Plan.Duration + file->Plan.HiddenSeconds, folder, folder,
        file->Plan.VideoCodec, v_pixfmt, v_fps, v_bitrate, file->Plan.AudioCodec, file->Plan.AudioChannels, file->Plan.AudioSampleRate, a_bitrate);
    for (int i = 0; i < file->Plan.TrackCount; i++)
    {
        offset += sprintf_s(json + offset, sizeof(json) - offset,
            "%s{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
            i ? "," : "", file->Plan.Tracks[i].Name, file->Plan.Tracks[i].Width, file->Plan.Tracks[i].Height, file->Plan.Tracks[i].Bandwidth);
    }
    sprintf_s(json + offset, sizeof(json) - offset, "]}");

    message->Response = message_response_create_content(
        HTTP_STATUS_OK, APPLICATION_JSON, json, (int)strlen(json));
}

Element* appmedia_video_prepare(Message* message)
{
    if (!message || message->ContentLength <= 0)
    {
        message->Response = message_response_create_text(HTTP_STATUS_BAD_REQUEST, "Video body is empty.");
        return 0;
    }
    char no_space[300];
    if (disk_guard_refuses(no_space, sizeof no_space))
    {
        message->Response = message_response_create_text(HTTP_STATUS_INSUFFICIENT_STORAGE, no_space);
        return 0;
    }

    char folder_raw[128] = { 0 };
    char folder[FOLDER_MAX];
    read_header(message, "X-Hls-Folder", folder_raw, sizeof(folder_raw));
    sanitize_folder(folder_raw, folder, sizeof(folder));

    app_log(APPLOG_INFO, "hls", NULL, NULL, "prepare folder='%s' content_length=%llu\n", folder, (unsigned long long)message->ContentLength);

    // The selected session already holds a video (prepared or not): the upload goes to a NEW session
    // with the same configuration. It used to overwrite the source and delete the previous video's
    // output -- choosing a second file in the same session destroyed the first.
    if (frag_session_exists(folder) && frag_session_has_media(folder))
    {
        char fresh[80];
        if (frag_session_fork(folder, fresh, sizeof(fresh)))
        {
            app_log(APPLOG_INFO, "hls", NULL, NULL, "session '%s' already has a video: the upload goes to the new session '%s'\n", folder, fresh);
            strcpy_s(folder, sizeof(folder), fresh);
        }
        else
        {
            message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Could not create the session for the new video; the previous one was kept.");
            return 0;
        }
    }

    // Folder ready for the new source: in a session the session.json stays and only what was
    // generated leaves; outside a session (legacy use with X-Hls-Folder) the whole folder is cleared.
    int ready = frag_session_prepare_dir(folder);
    if (ready == FRAG_DIR_NO_ROOT)
    {
        app_log(APPLOG_WARN, "hls", NULL, NULL, "could not create the sessions root\n");
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Unable to create HLS base directory.");
        return 0;
    }
    if (ready == FRAG_DIR_IN_USE)
    {
        app_log(APPLOG_WARN, "hls", NULL, NULL, "could not clear the folder '%s' (file in use?)\n", folder);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR,
            "Unable to clear output folder (file in use).");
        return 0;
    }
    char source_path[900];
    if (ready != FRAG_DIR_OK || !frag_session_source_path(folder, source_path, sizeof(source_path)))
    {
        app_log(APPLOG_WARN, "hls", NULL, NULL, "could not create the folder '%s'\n", folder);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Unable to create output folder.");
        return 0;
    }
    if (!write_input(message, source_path))
    {
        char detail[640];
        sprintf_s(detail, sizeof(detail), "Unable to save uploaded video. %s", g_last_error);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, detail);
        return 0;
    }

    // Plan: what the source is (BUILT-IN MP4 parse, no ffprobe) and the tracks that will be generated.
    int in_session = frag_session_exists(folder);
    MediaProbed* file = (MediaProbed*)calloc(1, sizeof(MediaProbed));
    MediaProbeResult read = file ? media_link_probe(media_link_server(), source_path, in_session, file) : MEDIA_PROBE_UNAVAILABLE;
    if (read != MEDIA_PROBE_OK)
    {
        free(file);
        message->Response = read == MEDIA_PROBE_UNAVAILABLE
            ? message_response_create_text(HTTP_STATUS_SERVICE_UNAVAILABLE, "The server could not read the file now. Try again in a moment.")
            : message_response_create_text(HTTP_STATUS_BAD_REQUEST, read == MEDIA_PROBE_CRASHED
                ? "This file makes the reading fail; it was not accepted." : "Invalid or unsupported video (built-in MP4 parse).");
        return 0;
    }
    prepare_answer(message, folder, file, in_session);
    free(file);
    return 0;
}

// ---- Step 2: processing with progress (job + subscription) ------------------
//
// The work runs in a JOB (the server's long lane), one per type+folder, which PUBLISHES the events
// on the topic of the same name. The route only starts the job (if not running yet) and SUBSCRIBES
// to the topic: it returns at once, and the SSE stream stays open in the reactor without holding
// any thread. Reloading the page in the middle resubscribes: the current (retained) state arrives
// and it goes on from there. The job used to run INSIDE the handler, writing to the socket: the
// thread was stuck for the minutes of the conversion, and whoever disconnected lost the progress.
//
// The job only chooses WHICH processing to ask the MediaGateway for (frag_process) and adapts the events.

typedef struct
{
    char folder[FOLDER_MAX];
    char codec[32];      // convert
    int  is_av1;         // dash
}
VideoJob;

static VideoJob* video_job_new(const char* folder)
{
    VideoJob* v = (VideoJob*)calloc(1, sizeof(VideoJob));
    if (!v) return 0;
    sprintf_s(v->folder, sizeof(v->folder), "%s", folder);
    return v;
}

// One job per topic: if it already runs, app_job_start frees 'v' and only the subscription counts.
static void start_and_subscribe(Message* message, const char* topic, AppJobFn fn, VideoJob* v)
{
    char no_space[300];
    if (!app_job_running(app_request_server(message), topic) && disk_guard_refuses(no_space, sizeof no_space))
    {
        free(v);
        message->Response = message_response_create_text(HTTP_STATUS_INSUFFICIENT_STORAGE, no_space);
        return;
    }
    if (!v) { message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Out of memory."); return; }
    app_job_start(app_request_server(message), topic, fn, v, free);
    app_subscribe(message, topic);
}

// Reads the folder (second-to-last segment) and/or the codec (last segment) of the route.
static void route_segment(Message* message, int from_end, char* out, size_t out_size)
{
    if (out_size > 0) out[0] = '\0';
    int idx = (int)message->Route.Count - 1 - from_end;
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int n = (int)(s->Length < (int)out_size - 1 ? s->Length : (int)out_size - 1);
    memcpy(out, s->Content, n);
    out[n] = '\0';
}

// ---- HLS (multi-resolution H.264) -------------------------------------------
// GET /api/video/prepare-stream/<folder>  (EventSource)

static void job_hls(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_hls(v->folder, sse_feedback, &ad);
    disk_guard_kick();
}

Element* appmedia_video_hls(Message* message)
{
    // The folder arrives as the last route segment (query strings are not supported).
    char raw[128] = { 0 }, folder[FOLDER_MAX];
    route_segment(message, 0, raw, sizeof(raw));
    sanitize_folder(raw, folder, sizeof(folder));

    char topic[192];
    appmedia_video_h264_topic(folder, topic, sizeof(topic));
    start_and_subscribe(message, topic, job_hls, video_job_new(folder));
    return 0;
}

void appmedia_video_h264_topic(const char* folder, char* out, size_t out_size)
{
    snprintf(out, out_size, "hls/%s", folder);
}

int appmedia_video_h264_start(AppServerInfo* server, const char* folder)
{
    VideoJob* v = video_job_new(folder);
    if (!v) return -1;
    char topic[192];
    appmedia_video_h264_topic(folder, topic, sizeof(topic));
    return app_job_start(server, topic, job_hls, v, free) ? 1 : 0;   // running: frees 'v'
}

// ---- DASH + VP9/AV1 (adaptive streaming, WebM) ------------------------------
// GET /api/video/prepare-dash/<folder>[/<codec>]  (EventSource)
// Produces the manifest + WebM segments ({VP9|AV1}). Played on the front end with dash.js.

static void job_dash(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_dash(v->folder, v->is_av1, sse_feedback, &ad);
    disk_guard_kick();
}

Element* appmedia_video_dash(Message* message)
{
    // route: /api/video/prepare-dash/<folder>[/<codec>]  (codec = vp9 | av1; default vp9)
    char last[64] = { 0 }, prev[128] = { 0 };
    route_segment(message, 0, last, sizeof(last));
    route_segment(message, 1, prev, sizeof(prev));

    int  is_av1 = 0;
    char folder_raw[128] = { 0 };
    if (strcmp(last, "vp9") == 0 || strcmp(last, "av1") == 0)
    {
        is_av1 = (strcmp(last, "av1") == 0);
        sprintf_s(folder_raw, sizeof(folder_raw), "%s", prev);
    }
    else
    {
        sprintf_s(folder_raw, sizeof(folder_raw), "%s", last);
    }
    char folder[FOLDER_MAX];
    sanitize_folder(folder_raw, folder, sizeof(folder));

    VideoJob* v = video_job_new(folder);
    if (v) v->is_av1 = is_av1;
    char topic[192];
    appmedia_video_dash_topic(folder, is_av1, topic, sizeof(topic));
    start_and_subscribe(message, topic, job_dash, v);
    return 0;
}

void appmedia_video_dash_topic(const char* folder, int av1, char* out, size_t out_size)
{
    snprintf(out, out_size, "dash/%s/%s", folder, av1 ? "av1" : "vp9");
}

int appmedia_video_dash_start(AppServerInfo* server, const char* folder, int av1)
{
    VideoJob* v = video_job_new(folder);
    if (!v) return -1;
    v->is_av1 = av1;
    char topic[192];
    appmedia_video_dash_topic(folder, av1, topic, sizeof(topic));
    return app_job_start(server, topic, job_dash, v, free) ? 1 : 0;   // running: frees 'v'
}

int appmedia_video_save_body(Message* message, const char* path, char* err, size_t err_size)
{
    int ok = write_input(message, path);
    if (!ok && err && err_size) snprintf(err, err_size, "%s", g_last_error);
    return ok;
}

// ---- Conversion to a single FILE --------------------------------------------
// GET /api/video/convert/<folder>/<codec>   (EventSource)
// Transcodes the whole source.mp4 into a file in the chosen codec.
// codec: h264/h265 -> output.mp4 ; vp9/av1 -> output-vp9.mp4 / output-av1.mp4 (the original AAC goes
// along). No HLS/DASH (a plain file).

static void job_convert(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_file(v->folder, v->codec, sse_feedback, &ad);
    disk_guard_kick();
}

Element* appmedia_video_convert(Message* message)
{
    char codec_raw[32] = { 0 };
    char folder_raw[128] = { 0 };
    char folder[FOLDER_MAX];
    route_segment(message, 0, codec_raw, sizeof(codec_raw));   // last = codec
    route_segment(message, 1, folder_raw, sizeof(folder_raw)); // second to last = folder
    sanitize_folder(folder_raw, folder, sizeof(folder));

    // Normalizes the codec (lower case, letters/digits only).
    char codec[32]; size_t ci = 0;
    for (size_t i = 0; codec_raw[i] && ci < sizeof(codec) - 1; i++)
    {
        char ch = codec_raw[i];
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) codec[ci++] = ch;
    }
    codec[ci] = '\0';

    VideoJob* v = video_job_new(folder);
    if (v) sprintf_s(v->codec, sizeof(v->codec), "%s", codec);
    char topic[192];
    sprintf_s(topic, sizeof(topic), "convert/%s/%s", folder, codec);
    start_and_subscribe(message, topic, job_convert, v);
    return 0;
}
