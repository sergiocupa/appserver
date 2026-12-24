//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Native side of "stream by URL" (see wrtc_stream_client.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "direct/wrtc_stream_client.h"
#include "base/wrtc_tcp.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

struct StreamClient
{
    StreamClientConfig cfg;
    WrtcEngine*        engine;
    WrtcDirect*        d;
    StreamClientState  state;
    char api[256], url[600], id[48], protocol[32], reason[200], error[300];
    char server[300], fingerprint[160], open_cmd[64];
    int  tls, attempts, reconnections, sent_open;
    int  fv, fa, fo;
    uint8_t fmt_v, fmt_a;
    uint64_t retry_at;
};

/* ------------------------------------------------------------------ HTTP and JSON (small) */

static int api_address(const char* api, WrtcAddress* a, char* host, size_t hcap)
{
    const char* p = api;
    if (!strncmp(p, "http://", 7)) p += 7;
    else if (strstr(p, "://")) return WRTC_ERROR_ARGUMENT;          /* https: not here (see the header) */
    char h[200];
    size_t n = strcspn(p, ":/");
    if (n == 0 || n >= sizeof h) return WRTC_ERROR_ARGUMENT;
    memcpy(h, p, n);
    h[n] = 0;
    int port = 80;
    if (p[n] == ':') port = atoi(p + n + 1);
    snprintf(host, hcap, "%s:%d", h, port);
    if (!strcmp(h, "localhost")) snprintf(h, sizeof h, "127.0.0.1");
    return wrtc_address_from_text(a, h, (uint16_t)port);
}

int stream_client_http(const char* api, const char* method, const char* path, const char* body, char* out, size_t cap)
{
    if (cap) out[0] = 0;
    WrtcAddress a;
    char host[220];
    if (api_address(api, &a, host, sizeof host) != WRTC_OK) return 0;
    int err = 0;
    WrtcTcp* t = wrtc_tcp_connect(&a, 5000, &err);
    if (!t) return 0;
    size_t bl = body ? strlen(body) : 0;
    char head[1024];
    int hn = snprintf(head, sizeof head, "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\nAccept: application/json\r\n"
                                         "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n", method, path, host, bl);
    uint64_t end = wrtc_now_us() + 15000000u;
    const char* parts[2] = { head, body ? body : "" };
    size_t lens[2] = { (size_t)hn, bl };
    for (int k = 0; k < 2; k++)
    {
        size_t off = 0;
        while (off < lens[k])
        {
            int r = wrtc_tcp_send(t, parts[k] + off, lens[k] - off);
            if (r < 0 || wrtc_now_us() > end) { wrtc_tcp_close(t); return 0; }
            if (r == 0) wrtc_sleep_ms(2);
            off += (size_t)r;
        }
    }
    /* the whole answer (Connection: close), up to cap */
    size_t cap_all = 256 * 1024, got = 0;
    char* all = (char*)malloc(cap_all + 1);
    if (!all) { wrtc_tcp_close(t); return 0; }
    long content_length = -1;
    size_t body_at = 0;
    while (wrtc_now_us() < end)
    {
        int r = wrtc_tcp_receive(t, all + got, cap_all - got);
        if (r == WRTC_ERROR_CLOSED) break;
        if (r < 0) break;
        if (r == 0) { wrtc_sleep_ms(2); continue; }
        got += (size_t)r;
        all[got] = 0;
        if (!body_at)
        {
            char* e = strstr(all, "\r\n\r\n");
            if (e)
            {
                body_at = (size_t)(e - all) + 4;
                for (char* l = all; l < e; l = strstr(l, "\r\n") + 2)
                {
                    if (!strncmp(l, "Content-Length:", 15) || !strncmp(l, "content-length:", 15)) content_length = atol(l + 15);
                    if (!strstr(l, "\r\n")) break;
                }
            }
        }
        if (body_at && content_length >= 0 && got - body_at >= (size_t)content_length) break;
        if (got == cap_all) break;
    }
    wrtc_tcp_close(t);
    all[got] = 0;
    int status = 0;
    if (got > 12 && !strncmp(all, "HTTP/1.", 7)) status = atoi(all + 9);
    if (body_at && cap) snprintf(out, cap, "%s", all + body_at);
    free(all);
    return status;
}

int stream_client_json_text(const char* json, const char* after, const char* key, char* out, size_t cap)
{
    if (cap) out[0] = 0;
    if (!json) return 0;
    const char* p = json;
    if (after)
    {
        char a[80];
        snprintf(a, sizeof a, "\"%s\"", after);
        p = strstr(json, a);
        if (!p) return 0;
    }
    char k[80];
    snprintf(k, sizeof k, "\"%s\"", key);
    p = strstr(p, k);
    if (!p) return 0;
    p += strlen(k);
    while (*p == ' ' || *p == ':') p++;
    size_t o = 0;
    if (*p == '"')
    {
        for (p++; *p && *p != '"' && o + 1 < cap; p++)
        {
            if (*p == '\\' && p[1]) p++;
            out[o++] = *p;
        }
    }
    else
        while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p) && o + 1 < cap) out[o++] = *p++;
    out[o] = 0;
    return 1;
}

static void json_escape(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (; *in && o + 3 < cap; in++)
    {
        if (*in == '"' || *in == '\\') out[o++] = '\\';
        out[o++] = *in;
    }
    out[o] = 0;
}

/* ------------------------------------------------------------------ session */

static void set_state(StreamClient* s, StreamClientState st, const char* msg)
{
    s->state = st;
    if (st == STREAM_CLIENT_FAILED && msg) snprintf(s->error, sizeof s->error, "%s", msg);
    if (s->cfg.verbose) printf("[stream_client] %s%s%s\n",
        st == STREAM_CLIENT_OPENING ? "opening" : st == STREAM_CLIENT_PLAYING ? "playing" : st == STREAM_CLIENT_RECOVERING ? "recovering" :
        st == STREAM_CLIENT_FAILED ? "failed" : "closed", msg ? ": " : "", msg ? msg : "");
    if (s->cfg.on_state) s->cfg.on_state(s->cfg.user, st, msg ? msg : "");
}

static void on_event(WrtcDirect* d, const WrtcDirectEvent* e, void* u)
{
    StreamClient* s = (StreamClient*)u;
    if (d != s->d) return;
    switch (e->type)
    {
        case WRTC_DIRECT_EV_FLOWS:
        {
            WrtcDirectFlow f[WRTC_DIRECT_MAX_FLOWS];
            int n = wrtc_direct_flows(d, f, WRTC_DIRECT_MAX_FLOWS);
            s->fv = s->fa = s->fo = -1;
            for (int i = 0; i < n; i++)
            {
                if (f[i].flow_dir != WRTC_DIRECT_FROM_SERVER) continue;
                if (f[i].type == WRTC_DIRECT_VIDEO && s->fv < 0) { s->fv = i; s->fmt_v = f[i].format; }
                if (f[i].type == WRTC_DIRECT_AUDIO && s->fa < 0) { s->fa = i; s->fmt_a = f[i].format; }
                if (f[i].type == WRTC_DIRECT_OBJECT && s->fo < 0) s->fo = i;
            }
            /* the source this stream is about: a camera session asks for it */
            if (s->open_cmd[0] && !s->sent_open)
                s->sent_open = wrtc_direct_message(d, s->open_cmd, strlen(s->open_cmd)) == WRTC_OK;
            s->attempts = 0;
            set_state(s, STREAM_CLIENT_PLAYING, "session active");
            break;
        }
        case WRTC_DIRECT_EV_STATE:
            if (e->state == WRTC_DIRECT_FAILED || e->state == WRTC_DIRECT_CLOSED)
            {
                char m[120];
                snprintf(m, sizeof m, "session %s%s", wrtc_direct_state_text(e->state), e->state == WRTC_DIRECT_CLOSED && e->reason >= 0 ? " by the server" : "");
                s->retry_at = 1;                       /* poll reconnects, outside the callback */
                set_state(s, STREAM_CLIENT_RECOVERING, m);
            }
            break;
        case WRTC_DIRECT_EV_FRAME:
            if (s->cfg.on_frame && (e->flow == s->fv || e->flow == s->fa))
            {
                StreamClientFrame f;
                f.video = e->flow == s->fv;
                f.data = e->data; f.n = e->n; f.ts = e->ts; f.key = e->key; f.capture_ntp_us = e->capture_ntp_us;
                f.format = f.video ? s->fmt_v : s->fmt_a;
                s->cfg.on_frame(s->cfg.user, &f);
            }
            break;
        case WRTC_DIRECT_EV_OBJECT:
            if (s->cfg.on_object && e->flow == s->fo) s->cfg.on_object(s->cfg.user, e->object_type, e->ts_ref, e->data, e->n);
            break;
        case WRTC_DIRECT_EV_MESSAGE:
            if (s->cfg.on_message) s->cfg.on_message(s->cfg.user, (const char*)e->data, e->n);
            break;
        default: break;
    }
}

/* Asks the server (POST /api/stream, or GET /api/stream/<id> when reconnecting). 1 = plan usable. */
static int ask(StreamClient* s)
{
    char body[1400], url[1200], ans[16384];
    int status;
    if (!s->id[0])
    {
        json_escape(s->url, url, sizeof url);
        snprintf(body, sizeof body, "{\"url\":\"%s\",\"client\":\"native\",\"latency\":\"%s\"}", url, s->cfg.latency ? s->cfg.latency : "any");
        status = stream_client_http(s->api, "POST", "/api/stream", body, ans, sizeof ans);
    }
    else
    {
        char path[120];
        snprintf(path, sizeof path, "/api/stream/%s", s->id);
        status = stream_client_http(s->api, "GET", path, NULL, ans, sizeof ans);
        if (status == 404) { s->id[0] = 0; return ask(s); }     /* forgotten (server restarted): open again */
    }
    if (status == 0) { snprintf(s->error, sizeof s->error, "the server did not answer at %s", s->api); return 0; }
    char kind[32] = "", v[64] = "";
    stream_client_json_text(ans, "connect", "kind", kind, sizeof kind);
    if (status != 200 || strcmp(kind, "rtc-direct"))
    {
        char m[240] = "";
        stream_client_json_text(ans, NULL, "message", m, sizeof m);
        snprintf(s->error, sizeof s->error, "%s (HTTP %d)", m[0] ? m : "the server refused this source", status);
        if (status == 200) snprintf(s->error, sizeof s->error, "the server chose '%s', which is not for a native client", kind);
        return -1;                                                 /* final: no retry helps */
    }
    stream_client_json_text(ans, "stream", "id", s->id, sizeof s->id);
    stream_client_json_text(ans, "stream", "protocol", s->protocol, sizeof s->protocol);
    stream_client_json_text(ans, "stream", "reason", s->reason, sizeof s->reason);
    stream_client_json_text(ans, "connect", "server", s->server, sizeof s->server);
    stream_client_json_text(ans, "connect", "fingerprint", s->fingerprint, sizeof s->fingerprint);
    stream_client_json_text(ans, "connect", "open", s->open_cmd, sizeof s->open_cmd);
    stream_client_json_text(ans, "connect", "tls", v, sizeof v);
    s->tls = !strcmp(v, "true");
    return s->server[0] ? 1 : 0;
}

static int connect_session(StreamClient* s)
{
    char ip[200];
    const char* c = strrchr(s->server, ':');
    if (!c || (size_t)(c - s->server) >= sizeof ip) { snprintf(s->error, sizeof s->error, "bad server address in the plan: %s", s->server); return 0; }
    memcpy(ip, s->server, (size_t)(c - s->server));
    ip[c - s->server] = 0;
    if (!strcmp(ip, "localhost")) snprintf(ip, sizeof ip, "127.0.0.1");
    WrtcAddress a;
    if (wrtc_address_from_text(&a, ip, (uint16_t)atoi(c + 1)) != WRTC_OK) { snprintf(s->error, sizeof s->error, "bad server address in the plan: %s", s->server); return 0; }
    WrtcDirectConfig dc;
    memset(&dc, 0, sizeof dc);
    dc.callback = on_event;
    dc.user = s;
    dc.fec = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    dc.fingerprint_server = s->tls && s->fingerprint[0] ? s->fingerprint : NULL;
    s->sent_open = 0;
    s->d = wrtc_direct_connect(s->engine, &a, &dc);
    if (!s->d) { snprintf(s->error, sizeof s->error, "could not create the session to %s", s->server); return 0; }
    if (s->cfg.verbose) printf("[stream_client] %s -> %s at %s (%s)%s\n", s->url, s->protocol, s->server, s->reason, s->tls ? ", TLS" : "");
    return 1;
}

/* One attempt: plan, then session. -1 = final refusal. */
static int attempt(StreamClient* s)
{
    int r = ask(s);
    if (r <= 0) return r;
    return connect_session(s);
}

StreamClient* stream_client_open(const char* api, const char* url, const StreamClientConfig* cfg)
{
    WrtcAddress probe;
    char host[220];
    if (!api || api_address(api, &probe, host, sizeof host) != WRTC_OK) return NULL;
    StreamClient* s = (StreamClient*)calloc(1, sizeof *s);
    if (!s) return NULL;
    if (cfg) s->cfg = *cfg;
    if (s->cfg.max_attempts <= 0) s->cfg.max_attempts = 5;
    snprintf(s->api, sizeof s->api, "%s", api);
    snprintf(s->url, sizeof s->url, "%s", url ? url : "");
    s->fv = s->fa = s->fo = -1;
    wrtc_network_init();
    s->engine = wrtc_engine_create(NULL);
    if (!s->engine) { free(s); return NULL; }
    set_state(s, STREAM_CLIENT_OPENING, url);
    int r = attempt(s);
    if (r < 0) set_state(s, STREAM_CLIENT_FAILED, s->error);
    else if (r == 0) { s->attempts = 1; s->retry_at = wrtc_now_us() + 500000u; set_state(s, STREAM_CLIENT_RECOVERING, s->error); }
    return s;
}

StreamClientState stream_client_poll(StreamClient* s, int wait_ms)
{
    if (!s) return STREAM_CLIENT_CLOSED;
    if (s->state == STREAM_CLIENT_FAILED || s->state == STREAM_CLIENT_CLOSED) { if (wait_ms > 0) wrtc_sleep_ms((uint32_t)wait_ms); return s->state; }
    wrtc_engine_events(s->engine, wait_ms);
    if (s->state != STREAM_CLIENT_RECOVERING || !s->retry_at) return s->state;
    if (s->d)
    {
        /* the session dropped: free it here (not in the callback) and schedule the next try */
        wrtc_direct_close(s->d);
        s->d = NULL;
        s->attempts++;
        uint64_t wait_us = 500000u << (s->attempts - 1 < 4 ? s->attempts - 1 : 4);
        s->retry_at = wrtc_now_us() + (wait_us > 8000000u ? 8000000u : wait_us);
    }
    if (wrtc_now_us() < s->retry_at) return s->state;
    if (s->attempts > s->cfg.max_attempts)
    {
        char m[400];
        snprintf(m, sizeof m, "gave up after %d attempts: %s", s->cfg.max_attempts, s->error[0] ? s->error : "the session did not hold");
        set_state(s, STREAM_CLIENT_FAILED, m);
        return s->state;
    }
    s->reconnections++;
    int r = attempt(s);
    if (r < 0) set_state(s, STREAM_CLIENT_FAILED, s->error);
    else if (r == 0)
    {
        s->attempts++;
        uint64_t wait_us = 500000u << (s->attempts - 1 < 4 ? s->attempts - 1 : 4);
        s->retry_at = wrtc_now_us() + (wait_us > 8000000u ? 8000000u : wait_us);
    }
    else s->retry_at = 0;
    return s->state;
}

StreamClientState stream_client_state(const StreamClient* s) { return s ? s->state : STREAM_CLIENT_CLOSED; }
const char* stream_client_error(const StreamClient* s) { return s ? s->error : ""; }
const char* stream_client_protocol(const StreamClient* s) { return s ? s->protocol : ""; }
const char* stream_client_reason(const StreamClient* s) { return s ? s->reason : ""; }
const char* stream_client_id(const StreamClient* s) { return s ? s->id : ""; }
WrtcDirect* stream_client_session(StreamClient* s) { return s ? s->d : NULL; }
int stream_client_reconnections(const StreamClient* s) { return s ? s->reconnections : 0; }

void stream_client_close(StreamClient* s)
{
    if (!s) return;
    if (s->d) wrtc_direct_close(s->d);
    s->d = NULL;
    if (s->id[0])
    {
        char path[120], ans[512];
        snprintf(path, sizeof path, "/api/stream/%s/close", s->id);
        stream_client_http(s->api, "POST", path, "", ans, sizeof ans);
    }
    s->state = STREAM_CLIENT_CLOSED;
    wrtc_engine_destroy(s->engine);
    free(s);
}
