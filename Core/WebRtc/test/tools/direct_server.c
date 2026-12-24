//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  direct_server (etapa 6.7): o papel servidor da sessao direta para os testes de campo. Escuta
//  o canal de controle e, em cada sessao que abre, manda as amostras marcadas (direct_sample.h):
//  video H.264 com o numero do quadro (30 por segundo, preenchido ate a taxa), audio G.711 com
//  bipes, um objeto por quadro e uma mensagem por segundo. A taxa do video segue o evento de taxa
//  do controle de banda (como um codificador faria), ou fica fixa em --video-rate. Pedido de
//  quadro-chave: o proximo quadro e o proximo IDR do arquivo. Linha por segundo por sessao.
//
//  uso: direct_server [--port 5440] [--ip 0.0.0.0] [--no-tls] [--modes cifrado,autenticado,verificado,aberto]
//                       [--fec auto|linhas|2d|nunca|sem] [--video arquivo.264] [--video-rate kbps] [--max-rate kbps]
//                       [--duration s] [--quiet]
//  Com TLS (padrao) escreve a impressao do certificado: o cliente a confere (--fingerprint).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "direct/wrtc_direct.h"
#include "srtp/wrtc_protection.h"
#include "media/wrtc_format.h"
#include "base/wrtc_time.h"
#include "base/wrtc_log.h"
#include "direct_sample.h"
#include "xplatbase.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SESSIONS 64
#define FRAME_MAX  (2u << 20)

typedef struct Session
{
    WrtcDirect* d;
    int         activated, close_it, fv, fa, fo, q, request_key;
    uint64_t    t0, next_v, next_a, next_seg;
    uint32_t    nv, na, seg, rate;
    long long   v, a, o, failures, ult_v, ult_a, ult_o;
} Session;

typedef struct Options
{
    const char* ip;
    int         port, tls, modes, fec, fec_fixed, quiet;
    const char* video;
    uint32_t    rate_video, rate_max;
    double      duration;
} Options;

static Session        g_s[MAX_SESSIONS];
static int           g_n;
static DaVideo*      g_video;
static Options        g_o;
static volatile int  g_stop;
static uint8_t*      g_frame;
static unsigned      g_seq_session;

static void to(int s) { (void)s; g_stop = 1; }

static Session* find(WrtcDirect* d)
{
    for (int i = 0; i < g_n; i++) if (g_s[i].d == d) return &g_s[i];
    return NULL;
}

static void cb(WrtcDirect* d, const WrtcDirectEvent* e, void* u)
{
    (void)u;
    Session* s = find(d);
    switch (e->type)
    {
        case WRTC_DIRECT_EV_SESSION_NEW:
            if (g_n == MAX_SESSIONS) { printf("session refused: %d open\n", g_n); wrtc_direct_close(d); return; }
            s = &g_s[g_n++];
            memset(s, 0, sizeof *s);
            s->d = d;
            printf("new session %u (%d open)\n", ++g_seq_session, g_n);
            break;
        case WRTC_DIRECT_EV_FLOWS:
            if (!s) return;
            s->fv = wrtc_direct_my_flow(d, 0);
            s->fa = wrtc_direct_my_flow(d, 1);
            s->fo = wrtc_direct_my_flow(d, 2);
            s->t0 = s->next_v = s->next_a = s->next_seg = wrtc_now_us();
            s->activated = 1;
            {
                WrtcDirectStats st;
                wrtc_direct_stats(d, &st);
                printf("session %u: flows ready (video %d, audio %d, object %d), protection %s\n", st.id, s->fv, s->fa, s->fo, wrtc_protection_text(st.mode));
            }
            break;
        case WRTC_DIRECT_EV_STATE:
            if (!s) return;
            if (!g_o.quiet || e->state >= WRTC_DIRECT_CLOSED) printf("session %p: %s (reason %d)\n", (void*)d, wrtc_direct_state_text(e->state), e->reason);
            if (e->state == WRTC_DIRECT_CLOSED || e->state == WRTC_DIRECT_FAILED) s->close_it = 1;
            break;
        case WRTC_DIRECT_EV_REQUEST_KEYFRAME: if (s) s->request_key = 1; break;
        case WRTC_DIRECT_EV_RATE: if (s) s->rate = e->rate_bps; break;
        case WRTC_DIRECT_EV_CHANNEL: printf("session %p: control channel %s\n", (void*)d, e->channel_ok ? "back" : "caiu"); break;
        case WRTC_DIRECT_EV_MESSAGE: if (!g_o.quiet) printf("session %p: message '%.*s'\n", (void*)d, (int)(e->n < 60 ? e->n : 60), (const char*)e->data); break;
        default: break;
    }
}

/* Bytes por quadro: a taxa fixa, ou a anunciada menos o audio (64 kbit/s) e 10% de folga. */
static size_t bytes_frame(const Session* s)
{
    uint64_t bps = g_o.rate_video ? (uint64_t)g_o.rate_video * 1000u : (s->rate > 80000u ? (uint64_t)(s->rate - 80000u) * 9u / 10u : 50000u);
    if (bps < 50000u) bps = 50000u;
    return (size_t)(bps / 8u / DA_FPS);
}

static void send_msg(Session* s, uint64_t now)
{
    /* atrasou demais (maquina parada): pula para o agora, mantendo o relogio de cada fluxo */
    while (now > s->next_v + 1000000u) { s->next_v += DA_FRAME_US; s->nv++; }
    while (now > s->next_a + 1000000u) { s->next_a += DA_AUDIO_US; s->na++; }
    while (s->fv >= 0 && now >= s->next_v)
    {
        uint64_t cap = s->t0 + (uint64_t)s->nv * DA_FRAME_US;
        if (s->request_key) { s->q = da_video_next_key(g_video, s->q); s->request_key = 0; }
        int n = da_video_frame(g_video, s->q, s->nv, bytes_frame(s), g_frame, FRAME_MAX);
        if (n > 0 && wrtc_direct_send_frame(s->d, s->fv, g_frame, (size_t)n, 0, cap) == WRTC_OK) s->v++;
        else s->failures++;
        if (s->fo >= 0)
        {
            char t[32];
            int k = da_object(s->nv, t, sizeof t);
            if (wrtc_direct_send_object(s->d, s->fo, WRTC_OBJECT_JSON, cap, t, (size_t)k) == WRTC_OK) s->o++;
            else s->failures++;
        }
        s->nv++;
        s->q = (s->q + 1) % g_video->nq;
        s->next_v += DA_FRAME_US;
    }
    while (s->fa >= 0 && now >= s->next_a)
    {
        uint8_t b[DA_AUDIO_BYTES];
        da_audio_frame(s->na, b);
        if (wrtc_direct_send_frame(s->d, s->fa, b, sizeof b, 0, s->t0 + (uint64_t)s->na * DA_AUDIO_US) == WRTC_OK) s->a++;
        else s->failures++;
        s->na++;
        s->next_a += DA_AUDIO_US;
    }
    if (now >= s->next_seg)
    {
        char t[32];
        int k = da_message(s->seg++, t, sizeof t);
        wrtc_direct_message(s->d, t, (size_t)k);
        s->next_seg += 1000000u;
    }
}

static void line(Session* s)
{
    WrtcDirectStats st;
    if (wrtc_direct_stats(s->d, &st) != WRTC_OK) return;
    printf("[%u] %-11s channel %-5s rate %5u kbit/s rtt %6.1f ms fec %d | video %lld/s audio %lld/s objects %lld/s | retransmits %lld repairs %lld refused %lld failures %lld | packets %lld pli %lld (served %lld) discarded %lld (video %lld) | pacing %s input %u kbit/s | probes %lld (raised %lld)\n",
           st.id, wrtc_direct_state_text(st.state), st.channel_ok ? "ok" : "caido", st.rate_bps / 1000u, st.rtt_us / 1000.0, st.flows[s->fv >= 0 ? s->fv : 0].level_fec,
           s->v - s->ult_v, s->a - s->ult_a, s->o - s->ult_o, s->fv >= 0 ? st.flows[s->fv].resends : 0, s->fv >= 0 ? st.flows[s->fv].repairs_env : 0, st.refused_count, s->failures,
           s->fv >= 0 ? st.flows[s->fv].packets_env : 0, s->fv >= 0 ? st.flows[s->fv].plis_rx : 0, s->fv >= 0 ? st.flows[s->fv].keys_requested : 0, st.dropped_pacer,
           st.dropped_video, st.pacer_limited ? "limited" : "free", st.pacer_input_bps / 1000u, st.probes, st.probes_rose);
    s->ult_v = s->v;
    s->ult_a = s->a;
    s->ult_o = s->o;
}

static int modes_of(const char* t)
{
    int m = 0;
    if (strstr(t, "ciphered")) m |= WRTC_PROTECTION_CIPHERED;
    if (strstr(t, "authenticated")) m |= WRTC_PROTECTION_AUTHENTICATED;
    if (strstr(t, "verified")) m |= WRTC_PROTECTION_VERIFIED;
    if (strstr(t, "open")) m |= WRTC_PROTECTION_OPEN;
    return m;
}

static int fec_of(const char* t, int* fixed)
{
    *fixed = WRTC_DIRECT_FEC_AUTO;
    if (!strcmp(t, "none")) return 0;
    if (!strcmp(t, "rows")) *fixed = WRTC_DIRECT_FEC_ROWS_ONLY;
    else if (!strcmp(t, "2d")) *fixed = WRTC_DIRECT_FEC_ALWAYS_2D;
    else if (!strcmp(t, "nunca")) *fixed = WRTC_DIRECT_FEC_NEVER;
    return WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
}

static int use(void)
{
    fprintf(stderr, "usage: direct_server [--port 5440] [--ip 0.0.0.0] [--no-tls] [--modes ciphered,authenticated,verified,open]\n"
                    "                     [--fec auto|rows|2d|never|none] [--video file.264] [--video-rate kbps] [--max-rate kbps]\n"
                    "                     [--duration s] [--quiet]\n");
    return 2;
}

int main(int argc, char** argv)
{
    memset(&g_o, 0, sizeof g_o);
    g_o.ip = "0.0.0.0";
    g_o.port = 5440;
    g_o.tls = 1;
    g_o.fec = fec_of("auto", &g_o.fec_fixed);
    g_o.rate_max = 3000;
    for (int i = 1; i < argc; i++)
    {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-tls")) g_o.tls = 0;
        else if (!strcmp(a, "--quiet")) g_o.quiet = 1;
        else if (!v) return use();
        else if (!strcmp(a, "--port")) { g_o.port = atoi(v); i++; }
        else if (!strcmp(a, "--ip")) { g_o.ip = v; i++; }
        else if (!strcmp(a, "--modes")) { g_o.modes = modes_of(v); i++; }
        else if (!strcmp(a, "--fec")) { g_o.fec = fec_of(v, &g_o.fec_fixed); i++; }
        else if (!strcmp(a, "--video")) { g_o.video = v; i++; }
        else if (!strcmp(a, "--video-rate")) { g_o.rate_video = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--max-rate")) { g_o.rate_max = (uint32_t)atoi(v); i++; }
        else if (!strcmp(a, "--duration")) { g_o.duration = atof(v); i++; }
        else return use();
    }
    platform_init();
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, to);
    g_video = da_video_read(g_o.video);
    g_frame = (uint8_t*)malloc(FRAME_MAX);
    if (!g_video || !g_frame) { fprintf(stderr, "video not found (%s): use --video\n", g_o.video ? g_o.video : "marked_h264_640.264"); return 1; }
    wrtc_network_init();
    WrtcEngine* m = wrtc_engine_create(NULL);
    static const WrtcDirectRequest SEND[3] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_AUDIO, WRTC_FMT_G711, 1 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    WrtcDirectConfig c;
    memset(&c, 0, sizeof c);
    c.callback = cb;
    c.modes = g_o.modes;
    c.fec = g_o.fec;
    c.fec_fixed = g_o.fec_fixed;
    c.do_send = SEND;
    c.n_send = 3;
    c.rate_max = g_o.rate_max * 1000u;
    WrtcAddress e;
    if (wrtc_address_from_text(&e, g_o.ip, (uint16_t)g_o.port) != WRTC_OK) { fprintf(stderr, "endereco invalido: %s\n", g_o.ip); return 2; }
    WrtcDirectServer* srv = m ? wrtc_direct_server_create(m, &e, g_o.tls, &c) : NULL;
    if (!srv) { fprintf(stderr, "could not listen on %s:%d\n", g_o.ip, g_o.port); return 1; }
    WrtcAddress local;
    char t[WRTC_ADDRESS_TEXT_MAX];
    wrtc_direct_server_local(srv, &local);
    wrtc_address_text(&local, t, sizeof t);
    int keys = 0;
    for (int i = 0; i < g_video->nq; i++) keys += g_video->key[i];
    printf("listening on %s (%s), video with %d frames (%d with IDR)\n", t, g_o.tls ? "TLS 1.3" : "TCP simples", g_video->nq, keys);
    if (g_o.tls) printf("fingerprint: %s\n", wrtc_direct_server_fingerprint(srv));
    uint64_t start = wrtc_now_us(), next_line = start + 1000000u;
    while (!g_stop && (g_o.duration <= 0 || wrtc_now_us() - start < (uint64_t)(g_o.duration * 1e6)))
    {
        wrtc_engine_events(m, 2);
        uint64_t now = wrtc_now_us();
        for (int i = 0; i < g_n; i++)
        {
            Session* s = &g_s[i];
            if (s->close_it)
            {
                wrtc_direct_close(s->d);
                g_s[i--] = g_s[--g_n];
                printf("session closed (%d open)\n", g_n);
                continue;
            }
            if (s->activated) send_msg(s, now);
        }
        if (now >= next_line)
        {
            if (!g_o.quiet) for (int i = 0; i < g_n; i++) if (g_s[i].activated) line(&g_s[i]);
            next_line += 1000000u;
        }
    }
    printf("shutting down (%d sessions open)\n", g_n);
    for (int i = 0; i < g_n; i++) wrtc_direct_close(g_s[i].d);
    wrtc_direct_server_close(srv);
    wrtc_engine_destroy(m);
    da_video_free(g_video);
    free(g_frame);
    return 0;
}
