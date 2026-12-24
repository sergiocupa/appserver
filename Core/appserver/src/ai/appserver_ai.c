//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Entry point for image-prediction AIs (see appserver_ai.h).

#include "appserver_ai.h"
#include "appserver_log.h"
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define AI_SOURCES  16
#define AI_SUBS     16
#define AI_QMAX     8
#define AI_RESULT   1800
#define ROUTE_WANT_S 5          /* a route reader keeps the frames coming for this long */

typedef struct Img { uint8_t* data; size_t cap; uint64_t number; int64_t capture; int w, h; } Img;

typedef struct Source
{
    int      used;
    char     name[440];
    Img      latest;                     /* for the route */
    time_t   route_seen;
    char     result[AI_RESULT];
    uint64_t result_number;
    int64_t  result_capture;
    time_t   result_at;
    long long offered, results;
} Source;

typedef struct Sub
{
    int       id, used, stop, qmax;
    char      source[440];
    AiFrameFn fn;
    void*     user;
    Img       q[AI_QMAX];
    int       head, count;
    long long delivered, dropped;
    Thread*   thr;
} Sub;

static struct { int ready; xmutex_t lock; Source s[AI_SOURCES]; Sub sub[AI_SUBS]; int next_id; } A;

static void ensure(void) { if (!A.ready) { thread_mutex_init_inline(&A.lock); A.ready = 1; } }
static void nap(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

static Source* source_of(const char* name, int create)
{
    for (int i = 0; i < AI_SOURCES; i++) if (A.s[i].used && !strcmp(A.s[i].name, name)) return &A.s[i];
    if (!create) return NULL;
    for (int i = 0; i < AI_SOURCES; i++)
        if (!A.s[i].used) { memset(&A.s[i], 0, sizeof A.s[i]); A.s[i].used = 1; snprintf(A.s[i].name, sizeof A.s[i].name, "%s", name); return &A.s[i]; }
    return NULL;
}

static int matches(const char* want, const char* source) { return !strcmp(want, "*") || !strcmp(want, source); }

/* "camera:" also matches "camera:<the device it opened>": the producer names the device it uses */
static int same_source(const char* want, const char* source)
{
    if (matches(want, source)) return 1;
    return !strcmp(want, "camera:") && !strncmp(source, "camera:", 7);
}

static int copy_i420(Img* m, uint64_t n, int64_t cap, int w, int h, const uint8_t* y, int sy, const uint8_t* u, int su, const uint8_t* v, int sv)
{
    size_t need = (size_t)w * h * 3 / 2;
    if (m->cap < need) { uint8_t* p = (uint8_t*)realloc(m->data, need); if (!p) return 0; m->data = p; m->cap = need; }
    uint8_t* o = m->data;
    for (int r = 0; r < h; r++) memcpy(o + (size_t)r * w, y + (size_t)r * sy, (size_t)w);
    o += (size_t)w * h;
    for (int r = 0; r < h / 2; r++) memcpy(o + (size_t)r * (w / 2), u + (size_t)r * su, (size_t)(w / 2));
    o += (size_t)(w / 2) * (h / 2);
    for (int r = 0; r < h / 2; r++) memcpy(o + (size_t)r * (w / 2), v + (size_t)r * sv, (size_t)(w / 2));
    m->number = n; m->capture = cap; m->w = w; m->h = h;
    return 1;
}

int ai_wants(const char* source)
{
    if (!A.ready || !source) return 0;
    int want = 0;
    time_t now = time(NULL);
    thread_mutex_lock_inline(&A.lock);
    for (int i = 0; i < AI_SUBS && !want; i++) if (A.sub[i].used && same_source(A.sub[i].source, source)) want = 1;
    for (int i = 0; i < AI_SOURCES && !want; i++)
        if (A.s[i].used && A.s[i].route_seen && now - A.s[i].route_seen <= ROUTE_WANT_S && same_source(A.s[i].name, source)) want = 1;
    thread_mutex_unlock_inline(&A.lock);
    return want;
}

void ai_offer_i420(const char* source, uint64_t number, int64_t capture_us, int w, int h,
                   const uint8_t* y, int sy, const uint8_t* u, int su, const uint8_t* v, int sv)
{
    ensure();
    thread_mutex_lock_inline(&A.lock);
    Source* s = source_of(source, 1);
    if (s) { copy_i420(&s->latest, number, capture_us, w, h, y, sy, u, su, v, sv); s->offered++; }
    /* the generic name too ("camera:"), so a route reader asking "camera:" gets this camera */
    if (!strncmp(source, "camera:", 7) && source[7])
    {
        Source* g = source_of("camera:", 0);
        if (g && g->route_seen) copy_i420(&g->latest, number, capture_us, w, h, y, sy, u, su, v, sv);
    }
    for (int i = 0; i < AI_SUBS; i++)
    {
        Sub* b = &A.sub[i];
        if (!b->used || !same_source(b->source, source)) continue;
        if (b->count == b->qmax) { b->head = (b->head + 1) % b->qmax; b->count--; b->dropped++; }   /* 11.3: the oldest goes */
        Img* m = &b->q[(b->head + b->count) % b->qmax];
        if (copy_i420(m, number, capture_us, w, h, y, sy, u, su, v, sv)) b->count++;
    }
    thread_mutex_unlock_inline(&A.lock);
}

#ifdef _WIN32
static DWORD WINAPI sub_worker(void* arg)
#else
static void* sub_worker(void* arg)
#endif
{
    Sub* b = (Sub*)arg;
    Img work;
    memset(&work, 0, sizeof work);
    while (!b->stop)
    {
        int have = 0;
        thread_mutex_lock_inline(&A.lock);
        if (b->count)
        {
            Img* m = &b->q[b->head];
            Img t = work; work = *m; *m = t;      /* swap buffers: no copy under the lock */
            b->head = (b->head + 1) % b->qmax; b->count--;
            have = 1;
        }
        thread_mutex_unlock_inline(&A.lock);
        if (!have) { nap(5); continue; }
        AiFrame f;
        f.source = b->source; f.number = work.number; f.capture_us = work.capture; f.width = work.w; f.height = work.h;
        f.y = work.data; f.u = work.data + (size_t)work.w * work.h; f.v = f.u + (size_t)(work.w / 2) * (work.h / 2);
        b->fn(b->user, &f);
        b->delivered++;
    }
    free(work.data);
    return 0;
}

int ai_subscribe(const char* source, AiFrameFn fn, void* user, int queue)
{
    if (!fn) return 0;
    ensure();
    thread_mutex_lock_inline(&A.lock);
    Sub* b = NULL;
    for (int i = 0; i < AI_SUBS && !b; i++) if (!A.sub[i].used) b = &A.sub[i];
    if (!b) { thread_mutex_unlock_inline(&A.lock); app_log(APPLOG_WARN, "ai", NULL, source, "subscription refused: %d already", AI_SUBS); return 0; }
    memset(b, 0, sizeof *b);
    b->used = 1; b->id = ++A.next_id; b->fn = fn; b->user = user;
    b->qmax = queue <= 0 ? 2 : queue > AI_QMAX ? AI_QMAX : queue;
    snprintf(b->source, sizeof b->source, "%s", source && source[0] ? source : "*");
    int st = 0;
    b->thr = thread_create(sub_worker, b, &st);
    int id = b->id;
    if (!b->thr) { b->used = 0; id = 0; }
    thread_mutex_unlock_inline(&A.lock);
    app_log(id ? APPLOG_INFO : APPLOG_ERROR, "ai", NULL, source, id ? "subscription %d (queue %d)" : "could not create the subscription thread", id, queue);
    return id;
}

void ai_unsubscribe(int id)
{
    ensure();
    Sub* b = NULL;
    thread_mutex_lock_inline(&A.lock);
    for (int i = 0; i < AI_SUBS; i++) if (A.sub[i].used && A.sub[i].id == id) b = &A.sub[i];
    if (b) b->stop = 1;
    thread_mutex_unlock_inline(&A.lock);
    if (!b) return;
    thread_join(&b->thr);
    app_log(APPLOG_INFO, "ai", NULL, b->source, "subscription %d ended: %lld frames delivered, %lld dropped (AI slower than the source)", id, b->delivered, b->dropped);
    thread_mutex_lock_inline(&A.lock);
    for (int k = 0; k < AI_QMAX; k++) free(b->q[k].data);
    memset(b, 0, sizeof *b);
    thread_mutex_unlock_inline(&A.lock);
}

void ai_publish_result(const char* source, uint64_t number, int64_t capture_us, const char* json)
{
    if (!source || !json) return;
    ensure();
    thread_mutex_lock_inline(&A.lock);
    /* stored under the name given and, for "camera:", on every camera source */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < AI_SOURCES; i++)
        {
            Source* s = &A.s[i];
            if (!s->used || !(pass ? (!strcmp(source, "camera:") && !strncmp(s->name, "camera:", 7) && strcmp(s->name, source)) : !strcmp(s->name, source))) continue;
            snprintf(s->result, sizeof s->result, "%s", json);
            s->result_number = number; s->result_capture = capture_us; s->result_at = time(NULL); s->results++;
        }
    if (!source_of(source, 0))
    {
        Source* s = source_of(source, 1);
        if (s) { snprintf(s->result, sizeof s->result, "%s", json); s->result_number = number; s->result_capture = capture_us; s->result_at = time(NULL); s->results++; }
    }
    thread_mutex_unlock_inline(&A.lock);
}

int ai_result_newest(const char* source, uint64_t* number, int64_t* capture_us, char* json, size_t cap)
{
    if (!A.ready || !source || !cap) return 0;
    int n = 0;
    thread_mutex_lock_inline(&A.lock);
    Source* s = source_of(source, 0);
    if (s && s->result[0] && time(NULL) - s->result_at <= 2)
    {
        n = snprintf(json, cap, "%s", s->result);
        if (n >= (int)cap) n = 0;
        *number = s->result_number; *capture_us = s->result_capture;
    }
    thread_mutex_unlock_inline(&A.lock);
    return n;
}

/* ------------------------------------------------------------------ HTTP */

/* a source name (a camera path has backslashes) as JSON text */
static const char* jesc(const char* s, char* out, size_t cap)
{
    size_t o = 0;
    for (; *s && o + 7 < cap; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = 0;
    return out;
}

static void respond_json(Message* message, int status, const char* j)
{
    message->Response = message_response_create_content(status, APPLICATION_JSON, (char*)j, (int)strlen(j));
}

static Element* child(Element* e, const char* name)
{
    if (!e) return 0;
    for (int i = 0; i < e->Children.Count; i++)
    {
        Element* c = (Element*)e->Children.Items[i];
        if (c && c->Name.Content && !strcmp(c->Name.Content, name)) return c;
    }
    return 0;
}

/* GET  /api/ai/frame/camera[/<device>]  -> 32-byte header "AIF1", u64 number, i64 capture_us,
 *                                          i32 width, i32 height, 4 zero bytes; then the I420 bytes
 * POST /api/ai/result {"source","frame","capture","result"}
 * GET  /api/ai/stats */
Element* ai_route(Message* message)
{
    if (!message) return 0;
    ensure();
    int base = -1;
    for (int i = 0; i < message->Route.Count && base < 0; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 2 && !memcmp(s->Content, "ai", 2)) base = i;
    }
    char action[24] = "", source[440] = "";
    if (base + 1 < message->Route.Count) { StringX* s = (StringX*)message->Route.Items[base + 1]; snprintf(action, sizeof action, "%.*s", (int)s->Length, s->Content); }
    if (base + 2 < message->Route.Count)
    {
        StringX* s = (StringX*)message->Route.Items[base + 2];
        int o = snprintf(source, sizeof source, "%.*s:", (int)s->Length, s->Content);
        for (int k = base + 3; k < message->Route.Count && o < (int)sizeof source - 2; k++)
        {
            StringX* p = (StringX*)message->Route.Items[k];
            o += snprintf(source + o, sizeof source - (size_t)o, "%s%.*s", k > base + 3 ? "/" : "", (int)p->Length, p->Content);
        }
    }

    if (!strcmp(action, "frame"))
    {
        if (!source[0]) snprintf(source, sizeof source, "camera:");
        thread_mutex_lock_inline(&A.lock);
        Source* s = source_of(source, 1);
        int ok = 0;
        if (s)
        {
            s->route_seen = time(NULL);
            Img* m = &s->latest;
            if (m->data && m->w > 0)
            {
                size_t n = (size_t)m->w * m->h * 3 / 2;
                char* out = (char*)malloc(32 + n);
                if (out)
                {
                    memset(out, 0, 32);
                    memcpy(out, "AIF1", 4);
                    memcpy(out + 4, &m->number, 8);
                    memcpy(out + 12, &m->capture, 8);
                    int32_t w = m->w, h = m->h;
                    memcpy(out + 20, &w, 4); memcpy(out + 24, &h, 4);
                    memcpy(out + 32, m->data, n);
                    message->Response = message_response_create_content(HTTP_STATUS_OK, APPLICATION_OCTET_STREAM, out, (int)(32 + n));
                    free(out);
                    ok = 1;
                }
            }
        }
        thread_mutex_unlock_inline(&A.lock);
        if (!ok) message->Response = message_response_create_content(204, APPLICATION_JSON, (char*)"", 0);
        return 0;
    }
    if (!strcmp(action, "result") && message->Cmd == CMD_POST)
    {
        Element* obj = (Element*)message->Object;
        Element* src = child(obj, "source"), * res = child(obj, "result");
        if (!src || !src->Value.Content || !res) { respond_json(message, 400, "{\"ok\":false,\"error\":\"send source and result\"}"); return 0; }
        Element* fr = child(obj, "frame"), * cp = child(obj, "capture");
        StringX* r = yb_render(res);
        if (!r) { respond_json(message, 400, "{\"ok\":false,\"error\":\"result is not JSON\"}"); return 0; }
        ai_publish_result(src->Value.Content, fr && fr->Value.Content ? strtoull(fr->Value.Content, 0, 10) : 0,
                          cp && cp->Value.Content ? strtoll(cp->Value.Content, 0, 10) : 0, r->Content);
        yb_free_render(r);
        respond_json(message, 200, "{\"ok\":true}");
        return 0;
    }
    if (!strcmp(action, "stats"))
    {
        char j[8192];
        int o = snprintf(j, sizeof j, "{\"sources\":[");
        thread_mutex_lock_inline(&A.lock);
        int n = 0;
        char e1[600];
        for (int i = 0; i < AI_SOURCES; i++)
            if (A.s[i].used && o < (int)sizeof j - 900)
                o += snprintf(j + o, sizeof j - (size_t)o, "%s{\"source\":\"%s\",\"offered\":%lld,\"results\":%lld,\"lastFrame\":%llu}", n++ ? "," : "",
                              jesc(A.s[i].name, e1, sizeof e1), A.s[i].offered, A.s[i].results, (unsigned long long)A.s[i].latest.number);
        o += snprintf(j + o, sizeof j - (size_t)o, "],\"subscriptions\":[");
        n = 0;
        for (int i = 0; i < AI_SUBS; i++)
            if (A.sub[i].used && o < (int)sizeof j - 900)
                o += snprintf(j + o, sizeof j - (size_t)o, "%s{\"id\":%d,\"source\":\"%s\",\"delivered\":%lld,\"dropped\":%lld,\"queue\":%d}", n++ ? "," : "",
                              A.sub[i].id, jesc(A.sub[i].source, e1, sizeof e1), A.sub[i].delivered, A.sub[i].dropped, A.sub[i].qmax);
        thread_mutex_unlock_inline(&A.lock);
        snprintf(j + o, sizeof j - (size_t)o, "]}");
        respond_json(message, 200, j);
        return 0;
    }
    respond_json(message, 404, "{\"ok\":false,\"error\":\"use GET ai/frame/camera, POST ai/result, GET ai/stats\"}");
    return 0;
}
