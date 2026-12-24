//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Stream by URL (see appserver_stream.h). The protocol is decided HERE and only here; what each
//  mode does (prepare a file, pick a camera, set the RTC direct source, read a room) is the plan of
//  the first-use controller (start_controller), the same code the /api/start routes answer with.

#include "appserver_stream.h"
#include "appserver_log.h"
#include "../start/start_controller.h"
#include "../realtime_video/routes/direct_controller.h"
#include "crypto/wrtc_crypto.h"
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#define STREAMS_MAX 256

typedef struct Entry
{
    int    used, client_native, low, record;
    RtvVideoConfig tune;         /* size, frame rate and bitrate asked for a live source (0 = automatic) */
    char   id[40], url[600], scheme[16], ref[480];
    time_t created;
    int    retries;              /* 10.2: automatic restarts of a failed preparation */
    char   last_state[24];       /* to log the preparation's start and end once (9.4) */
} Entry;

static struct
{
    xmutex_t lock;
    int      ready;
    Entry    e[STREAMS_MAX];
} G;

static void ensure(void)
{
    if (!G.ready) { thread_mutex_init_inline(&G.lock); G.ready = 1; }
}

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

/* scheme and reference of a source URL; 0 = empty */
static int parse_url(const char* url, char* scheme, size_t scap, char* ref, size_t rcap)
{
    scheme[0] = ref[0] = '\0';
    if (!url || !url[0]) return 0;
    if (!strncmp(url, "rtsp://", 7) || !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8))
    {
        snprintf(scheme, scap, "%.*s", (int)(strchr(url, ':') - url), url);
        snprintf(ref, rcap, "%s", url);
        return 1;
    }
    const char* colon = strchr(url, ':');
    /* "C:\..." or "C:/..." is a Windows path, not a scheme */
    int drive = colon && colon - url == 1 && isalpha((unsigned char)url[0]);
    if (!colon || drive) { snprintf(scheme, scap, "file"); snprintf(ref, rcap, "%s", url); return 1; }
    snprintf(scheme, scap, "%.*s", (int)(colon - url), url);
    for (char* p = scheme; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char* r = colon + 1;
    if (!strcmp(scheme, "file"))
    {
        if (!strncmp(r, "//", 2)) r += 2;                                   /* file:///C:/x.mp4, file:///home/x.mp4 */
        if (r[0] == '/' && isalpha((unsigned char)r[1]) && r[2] == ':') r++;
    }
    url_decode(r, ref, rcap);
    return 1;
}

static Element* attach(Element* parent, const char* name, Element* sub)
{
    if (!sub) return 0;
    yason_string_append(&sub->Name, name);
    sub->Parent = parent;
    yason_element_array_add(&parent->Children, sub);
    return sub;
}

static void fill_out(AppStream* out, Element* root, const char* id, const char* protocol, int status)
{
    snprintf(out->Id, sizeof out->Id, "%s", id ? id : "");
    snprintf(out->Protocol, sizeof out->Protocol, "%s", protocol);
    snprintf(out->State, sizeof out->State, "%s", text_of(child(root, "state")));
    snprintf(out->Next, sizeof out->Next, "%s", text_of(child(root, "next")));
    out->Status = status;
    out->Plan = root;
}

/* The asked size, frame rate and bitrate in the body of the WebRTC session request. */
static void add_tuning(char* body, size_t cap, const RtvVideoConfig* t)
{
    size_t n = strlen(body);
    if (t->Width > 0 && t->Height > 0) n += (size_t)snprintf(body + n, cap - n, "&width=%d&height=%d", t->Width, t->Height);
    if (t->Fps > 0 && n < cap)         n += (size_t)snprintf(body + n, cap - n, "&fps=%d", t->Fps);
    if (t->BitrateMax > 0 && n < cap)  snprintf(body + n, cap - n, "&bitrate=%u", t->BitrateMax);
}

/* Builds the plan of entry 'e' (first = it is being opened now). Fills e->ref when the mode resolves
 * it (the library id of a copied file). Returns the HTTP status. */
static int build(AppServerInfo* server, Entry* e, const char* prefix, const char* host, int first, AppStream* out)
{
    Element* root = yb_root_object();
    Element* st = yb_object(root, "stream");
    yb_str(st, "id", e->id);
    yb_str(st, "url", e->url);
    yb_str(st, "scheme", e->scheme);
    yb_str(st, "client", e->client_native ? "native" : "browser");
    yb_str(st, "latency", e->low ? "low" : "any");
    const char* protocol = "none", * reason = "", * kind = "";
    const char* state = "", * next = "", * msg = "";
    int status = 200;
    Element* plan = 0;
    char body[1200] = "", session_url[200];
    snprintf(session_url, sizeof session_url, "%s/realtime/session", prefix);

    if (!strcmp(e->scheme, "file"))
    {
        /* a low-latency or native consumer needs only the source in the library, not the DASH output */
        int prepare = !(e->low || e->client_native);
        plan = appstart_file_plan(server, e->ref, prefix, first ? prepare : 0, &status);
        const char* id = text_of(child(plan, "id"));
        if (id[0]) snprintf(e->ref, sizeof e->ref, "%s", id);
        state = text_of(child(plan, "state")); next = text_of(child(plan, "next")); msg = text_of(child(plan, "message"));
        if (status == 200 && e->client_native)
        {
            yb_free(plan);
            plan = appstart_direct_plan(first ? "file" : "", e->ref, "", host, &status);
            protocol = "rtc-direct"; kind = "rtc-direct";
            reason = "native client: the RTC direct session carries the library video";
            state = text_of(child(plan, "state")); next = text_of(child(plan, "next")); msg = text_of(child(plan, "message"));
        }
        else if (status == 200 && e->low)
        {
            protocol = "webrtc"; kind = "webrtc-receive";
            reason = "low latency asked: the recorded video is sent live over WebRTC";
            /* a bitrate only makes sense re-encoding: without it the file goes as it is */
            if (e->tune.BitrateMax) snprintf(body, sizeof body, "video=%s&mode=live&bitrate=%u", e->ref, e->tune.BitrateMax);
            else snprintf(body, sizeof body, "video=%s", e->ref);
            state = "ready"; next = "connect"; msg = "Ready: connect.";
        }
        else if (status == 200)
        {
            protocol = "dash"; kind = "dash";
            reason = "recorded source: DASH (prepared once, played by any browser, seekable)";
            if (!strcmp(state, "failed") && e->retries < 2)
            {
                /* 10.2: a preparation that failed (not one the user cancelled) starts again, twice at most */
                e->retries++;
                app_log(APPLOG_WARN, "prepare", e->ref, e->url, "the preparation failed (%s): starting it again (%d/2)",
                        text_of(child(plan, "detail")), e->retries);
                yb_free(plan);
                plan = appstart_file_plan(server, e->ref, prefix, 1, &status);
                state = text_of(child(plan, "state")); next = text_of(child(plan, "next")); msg = text_of(child(plan, "message"));
            }
            if (strcmp(state, e->last_state))
            {
                if (!strcmp(state, "preparing")) app_log_session_begin("prepare", e->ref);
                if (!strcmp(e->last_state, "preparing") && (!strcmp(state, "ready") || !strcmp(state, "failed") || !strcmp(state, "cancelled")))
                {
                    char note[120];
                    snprintf(note, sizeof note, "preparation %s%s", state, e->retries ? " after restart(s)" : "");
                    AppLogBalance left = { 0, 0, 0, note };
                    app_log_session_end("prepare", e->ref, &left);
                }
                snprintf(e->last_state, sizeof e->last_state, "%s", state);
            }
        }
    }
    else if (!strcmp(e->scheme, "camera"))
    {
        if (e->client_native)
        {
            if (first) rtv_direct_set_tuning(&e->tune);
            plan = appstart_direct_plan(first ? "camera" : "", "", e->ref, host, &status);
            protocol = "rtc-direct"; kind = "rtc-direct";
            reason = "live source for a native client: RTC direct, the camera encoded on the server";
        }
        else
        {
            plan = appstart_camera_plan(e->ref, prefix, &status);
            protocol = "webrtc"; kind = "webrtc-receive";
            reason = "live source: WebRTC (low delay)";
            snprintf(body, sizeof body, "%s", text_of(child(child(plan, "session"), "body")));
            add_tuning(body, sizeof body, &e->tune);
        }
        state = text_of(child(plan, "state")); next = text_of(child(plan, "next")); msg = text_of(child(plan, "message"));
    }
    else if (!strcmp(e->scheme, "browser"))
    {
        if (e->client_native)
        {
            status = 400; state = "unsupported"; next = "use-browser";
            msg = "browser: is the camera of a browser; open it from a page.";
        }
        else
        {
            plan = appstart_camera_plan("", prefix, &status);   /* for the browser part of the answer */
            status = 200;
            protocol = "webrtc"; kind = "webrtc-send";
            reason = "the browser's camera goes to the server over WebRTC";
            snprintf(body, sizeof body, "%s", text_of(child(child(plan, "browser"), e->record ? "record" : "receive")));
            yb_free(plan);
            plan = 0;
            state = "ready"; next = "connect"; msg = e->record ? "Ready: the camera will be recorded." : "Ready: the camera is not recorded.";
        }
    }
    else if (!strcmp(e->scheme, "room"))
    {
        if (e->client_native)
        {
            status = 400; state = "unsupported"; next = "use-browser";
            msg = "Rooms are WebRTC between browsers; a native client cannot join one yet.";
        }
        else
        {
            plan = appstart_room_plan(e->ref, "", &status);
            protocol = "webrtc"; kind = "room-subscribe";
            reason = "room: WebRTC, the server forwards the publisher without re-encoding";
            state = text_of(child(plan, "state")); next = text_of(child(plan, "next")); msg = text_of(child(plan, "message"));
        }
    }
    else if (!strcmp(e->scheme, "rtsp") || !strcmp(e->scheme, "http") || !strcmp(e->scheme, "https"))
    {
        status = 501; state = "unsupported"; next = "select-source";
        msg = "Network sources (rtsp, http) are planned as an extension and not available yet.";
    }
    else
    {
        status = 400; state = "invalid"; next = "select-source";
        msg = "Unknown source: use file:, camera:, browser: or room:.";
    }

    yb_str(st, "protocol", protocol);
    yb_str(st, "reason", reason);
    yb_str(root, "state", state);
    yb_str(root, "next", next);
    yb_str(root, "message", msg);
    yb_bool(root, "ok", status == 200);
    if (e->retries) yb_int(root, "restarts", e->retries);     /* 10.3: the server restarted the preparation */
    Element* con = yb_object(root, "connect");
    yb_str(con, "kind", kind);
    if (!strcmp(kind, "dash"))
    {
        yb_str(con, "manifest", text_of(child(plan, "play")));
        yb_str(con, "progress", text_of(child(plan, "progress")));
    }
    else if (!strncmp(kind, "webrtc", 6))
    {
        yb_str(con, "session", session_url);
        yb_str(con, "body", body);
        char base[200];
        snprintf(base, sizeof base, "%s/realtime", prefix);
        yb_str(con, "signal", base);              /* offer/<id>, candidate/<id>, close/<id>, state/<id> */
    }
    else if (!strcmp(kind, "room-subscribe"))
    {
        yb_str(con, "room", e->ref);
        yb_str(con, "publisher", text_of(child(plan, "publisher")));
        char base[200];
        snprintf(base, sizeof base, "%s/rooms", prefix);
        yb_str(con, "signal", base);
        snprintf(base, sizeof base, "%s/start/room/%s", prefix, e->ref);
        yb_str(con, "state", base);
    }
    else if (!strcmp(kind, "rtc-direct"))
    {
        Element* c = child(plan, "connect");
        yb_str(con, "server", text_of(child(c, "server")));
        yb_str(con, "command", text_of(child(c, "command")));
        yb_bool(con, "tls", !strcmp(text_of(child(plan, "tls")), "true"));
        yb_str(con, "fingerprint", text_of(child(plan, "fingerprint")));
        yb_str(con, "open", !strcmp(e->scheme, "camera") ? "open camera" : "");
    }
    Element* eff = yb_object(root, "effective");
    yb_str(eff, "protocol", protocol);
    Element* pe = child(plan, "effective");
    const char* codec = text_of(child(pe, "codec"));
    yb_str(eff, "codec", codec[0] ? codec : (!strcmp(protocol, "none") ? "" : "h264"));
    const char* w = text_of(child(pe, "width")), * h = text_of(child(pe, "height")), * f = text_of(child(pe, "fps"));
    if (w[0]) yb_str(eff, "width", w);
    if (h[0]) yb_str(eff, "height", h);
    if (f[0]) yb_str(eff, "fps", f);
    if (plan) attach(root, "source", plan);      /* the mode's own answer, whole */
    fill_out(out, root, e->id, protocol, status);
    return status;
}

static void new_id(char* out, size_t cap)
{
    unsigned char b[6];
    wrtc_random(b, sizeof b);
    snprintf(out, cap, "st-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

int appstream_open(AppServerInfo* server, const char* url, const AppStreamOptions* opt, AppStream* out)
{
    ensure();
    memset(out, 0, sizeof *out);
    AppStreamOptions o;
    memset(&o, 0, sizeof o);
    if (opt) o = *opt;
    char prefix[64];
    snprintf(prefix, sizeof prefix, "%s", o.ApiPrefix && o.ApiPrefix[0] ? o.ApiPrefix : "/api");

    Entry e;
    memset(&e, 0, sizeof e);
    snprintf(e.url, sizeof e.url, "%s", url ? url : "");
    e.client_native = o.Client && !strcmp(o.Client, "native");
    e.low = o.Latency && !strcmp(o.Latency, "low");
    e.record = o.Record;
    e.tune.Width = o.Width > 0 && o.Height > 0 ? o.Width : 0;
    e.tune.Height = o.Width > 0 && o.Height > 0 ? o.Height : 0;
    e.tune.Fps = o.Fps > 0 ? o.Fps : 0;
    e.tune.BitrateMax = o.Bitrate > 0 ? (unsigned)o.Bitrate : 0;
    e.created = time(NULL);
    if (!parse_url(url, e.scheme, sizeof e.scheme, e.ref, sizeof e.ref))
    {
        Element* root = yb_root_object();
        yb_bool(root, "ok", 0);
        yb_str(root, "state", "invalid"); yb_str(root, "next", "select-source");
        yb_str(root, "message", "Say which source: file:, camera:, browser: or room:.");
        fill_out(out, root, "", "none", 400);
        return 0;
    }
    new_id(e.id, sizeof e.id);
    int status = build(server, &e, prefix, o.Host, 1, out);
    if (status != 200) { app_log(APPLOG_WARN, "stream", NULL, NULL, "refused %s: %s (%s)\n", e.url, out->State, text_of(child(out->Plan, "message"))); return 0; }

    thread_mutex_lock_inline(&G.lock);
    Entry* slot = 0;
    for (int i = 0; i < STREAMS_MAX && !slot; i++) if (!G.e[i].used) slot = &G.e[i];
    if (!slot)
    {
        /* full: the oldest goes (streams are only a registry; the connections live elsewhere) */
        slot = &G.e[0];
        for (int i = 1; i < STREAMS_MAX; i++) if (G.e[i].created < slot->created) slot = &G.e[i];
    }
    *slot = e;
    slot->used = 1;
    thread_mutex_unlock_inline(&G.lock);
    app_log(APPLOG_INFO, "stream", NULL, NULL, "%s: %s -> %s (%s)\n", e.id, e.url, out->Protocol, out->State);
    return 1;
}

int appstream_state(AppServerInfo* server, const char* id, AppStream* out)
{
    ensure();
    memset(out, 0, sizeof *out);
    Entry e;
    int found = 0;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < STREAMS_MAX; i++) if (G.e[i].used && !strcmp(G.e[i].id, id)) { e = G.e[i]; found = 1; break; }
    thread_mutex_unlock_inline(&G.lock);
    if (!found)
    {
        Element* root = yb_root_object();
        yb_bool(root, "ok", 0);
        yb_str(root, "state", "gone"); yb_str(root, "next", "open");
        yb_str(root, "message", "This stream is not open (closed, or the server restarted). Open it again.");
        fill_out(out, root, id, "none", 404);
        return 0;
    }
    build(server, &e, "/api", NULL, 0, out);
    /* what build learned (restarts, the last state) stays in the registry */
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < STREAMS_MAX; i++)
        if (G.e[i].used && !strcmp(G.e[i].id, id)) { G.e[i].retries = e.retries; memcpy(G.e[i].last_state, e.last_state, sizeof e.last_state); }
    thread_mutex_unlock_inline(&G.lock);
    return 1;
}

int appstream_close(const char* id)
{
    ensure();
    int found = 0;
    thread_mutex_lock_inline(&G.lock);
    for (int i = 0; i < STREAMS_MAX; i++) if (G.e[i].used && !strcmp(G.e[i].id, id)) { G.e[i].used = 0; found = 1; }
    thread_mutex_unlock_inline(&G.lock);
    return found;
}

void appstream_free(AppStream* s)
{
    if (s && s->Plan) { yb_free(s->Plan); s->Plan = 0; }
}

/* ------------------------------------------------------------------ HTTP */

static void respond(Message* message, Element* root, int status)
{
    StringX* s = yb_render(root);
    if (s) { message->Response = message_response_create_content(status, APPLICATION_JSON, s->Content, (int)s->Length); yb_free_render(s); }
    else message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    yb_free(root);
}

static void route_at(Message* message, int idx, char* out, size_t cap)
{
    out[0] = '\0';
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    snprintf(out, cap, "%.*s", (int)s->Length, s->Content);
}

static void read_host(Message* message, char* out, size_t cap)
{
    out[0] = '\0';
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* f = message->Fields.Items[i];
        if (!f || f->Name.Length != 4) continue;
        const char* n = f->Name.Content;
        if (tolower((unsigned char)n[0]) == 'h' && tolower((unsigned char)n[1]) == 'o' && tolower((unsigned char)n[2]) == 's' && tolower((unsigned char)n[3]) == 't')
        {
            const char* v = f->Param.Value.Content;
            int len = (int)f->Param.Value.Length, s = 0;
            while (s < len && v[s] == ' ') s++;
            snprintf(out, cap, "%.*s", len - s, v + s);
            return;
        }
    }
}

Element* appstream_route(Message* message)
{
    if (!message) return 0;
    int base = -1;
    char prefix[128] = "";
    for (int i = 0; i < message->Route.Count && base < 0; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 6 && !memcmp(s->Content, "stream", 6)) base = i;
    }
    for (int k = 0, o = 0; k < base && o < (int)sizeof prefix - 2; k++)
    {
        StringX* p = (StringX*)message->Route.Items[k];
        o += snprintf(prefix + o, sizeof prefix - o, "/%.*s", (int)p->Length, p->Content);
    }
    char id[64], action[32];
    route_at(message, base + 1, id, sizeof id);
    route_at(message, base + 2, action, sizeof action);
    AppServerInfo* server = app_request_server(message);
    int post = message->Cmd == CMD_POST;
    AppStream s;

    if (!id[0] && post)
    {
        Element* obj = (Element*)message->Object;
        char host[256];
        read_host(message, host, sizeof host);
        AppStreamOptions o;
        memset(&o, 0, sizeof o);
        o.Client = text_of(child(obj, "client"));
        o.Latency = text_of(child(obj, "latency"));
        o.Record = !strcmp(text_of(child(obj, "record")), "true");
        o.Width = atoi(text_of(child(obj, "width")));
        o.Height = atoi(text_of(child(obj, "height")));
        o.Fps = atoi(text_of(child(obj, "fps")));
        o.Bitrate = atoi(text_of(child(obj, "bitrate")));
        o.Host = host;
        o.ApiPrefix = prefix[0] ? prefix : "/api";
        appstream_open(server, text_of(child(obj, "url")), &o, &s);
        respond(message, s.Plan, s.Status);
        return 0;
    }
    if (!id[0])
    {
        Element* root = yb_root_object();
        Element* arr = yb_array(root, "streams");
        ensure();
        thread_mutex_lock_inline(&G.lock);
        for (int i = 0; i < STREAMS_MAX; i++)
            if (G.e[i].used)
            {
                Element* x = yb_array_object(arr);
                yb_str(x, "id", G.e[i].id);
                yb_str(x, "url", G.e[i].url);
                yb_str(x, "client", G.e[i].client_native ? "native" : "browser");
                yb_int(x, "created", (long long)G.e[i].created);
            }
        thread_mutex_unlock_inline(&G.lock);
        respond(message, root, 200);
        return 0;
    }
    if (post && !strcmp(action, "close"))
    {
        int ok = appstream_close(id);
        Element* root = yb_root_object();
        yb_bool(root, "ok", ok);
        yb_str(root, "state", ok ? "closed" : "gone");
        respond(message, root, ok ? 200 : 404);
        return 0;
    }
    appstream_state(server, id, &s);
    respond(message, s.Plan, s.Status);
    return 0;
}
