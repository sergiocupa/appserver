//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Conexao (etapa 3.1): a conexao inteira (connection/), com o motor de verdade: thread de
//  rede, tarefas no pool do xplatbase, sockets UDP em loopback. Duas conexoes nossas no mesmo
//  motor; a sinalizacao (SDP e candidatos) passa pelos callbacks, que rodam na thread do teste
//  (a que chama wrtc_engine_events).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_samples.h"
#include "connection/wrtc_connection.h"
#include "connection/wrtc_mux.h"
#include "base/wrtc_time.h"
#include "base/wrtc_log.h"
#include "atomics.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_Q   64
#define SDP_CAP (64 * 1024)

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== separacao (RFC 7983) */

void test_connection_separates(TestResult* r)
{
    /* cada primeiro byte vai para a classe do RFC 7983 / 9443; RTP e RTCP pelo 2o byte (192 a 223
     * e RTCP); curto demais para o cabecalho e descartado */
    uint8_t d[64];
    int errors = 0;
    t_start(r);
    memset(d, 0, sizeof d);
    for (int b = 0; b < 256; b++)
    {
        d[0] = (uint8_t)b;
        d[1] = 96;
        WrtcMuxClass expected = b <= 3 ? WRTC_MUX_STUN : b >= 16 && b <= 19 ? WRTC_MUX_ZRTP : b >= 20 && b <= 63 ? WRTC_MUX_DTLS
                               : b >= 64 && b <= 79 ? WRTC_MUX_TURN_CHANNEL : b >= 128 && b <= 191 ? WRTC_MUX_RTP : WRTC_MUX_DROP;
        if (wrtc_mux_class(d, sizeof d) != expected) errors++;
    }
    static const struct { uint8_t pt; WrtcMuxClass c; } PT[] = { { 191, WRTC_MUX_RTP }, { 192, WRTC_MUX_RTCP }, { 200, WRTC_MUX_RTCP }, { 223, WRTC_MUX_RTCP }, { 224, WRTC_MUX_RTP }, { 0, WRTC_MUX_RTP } };
    for (size_t i = 0; i < sizeof PT / sizeof PT[0]; i++) { d[0] = 0x80; d[1] = PT[i].pt; if (wrtc_mux_class(d, 12) != PT[i].c) errors++; }
    int shortOnes = 0;
    d[0] = 0;   shortOnes += wrtc_mux_class(d, 19) == WRTC_MUX_DROP;   /* STUN < 20 */
    d[0] = 22;  shortOnes += wrtc_mux_class(d, 12) == WRTC_MUX_DROP;   /* DTLS < 13 */
    d[0] = 0x80; d[1] = 96; shortOnes += wrtc_mux_class(d, 11) == WRTC_MUX_DROP;   /* RTP < 12 */
    d[1] = 200; shortOnes += wrtc_mux_class(d, 7) == WRTC_MUX_DROP;    /* RTCP < 8 */
    shortOnes += wrtc_mux_class(d, 0) == WRTC_MUX_DROP && wrtc_mux_class(NULL, 10) == WRTC_MUX_DROP;
    T_ASSERT(r, !errors, "%d first bytes in the wrong class", errors);
    T_ASSERT(r, shortOnes == 5, "too short: %d of 5 dropped", shortOnes);
}

/* ================================================================== par de conexoes */

typedef struct Frame { uint8_t* d; size_t n; int key; } Frame;
typedef struct Par Par;

typedef struct Side
{
    Par*         par;
    int          k;
    WrtcConnection* c;
    int          state, is_connected, has_remote, callbacks, thread_wrong;
    char         cand[32][256];
    int          n_cand, end_cand;
    Frame       q[4][MAX_Q];
    int          nq[4];
    int          track_new, request_key, rates;
    uint32_t     rate;
    int          channel_open, channel_new, channel_closed;
    int          n_msg, eco;
    char         last_msg[64];
} Side;

struct Par
{
    WrtcEngine* m;
    WrtcEngine* m2;                        /* motor de B, quando cada um tem o seu */
    Side       l[2];
    uint64_t   thread_app;
};

static void cb(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    Side* l = (Side*)user;
    Par* p = l->par;
    Side* other = &p->l[1 - l->k];
    l->callbacks++;
    if (wrtc_thread_id() != p->thread_app || wrtc_thread_id() == wrtc_engine_thread(p->m) || (p->m2 && wrtc_thread_id() == wrtc_engine_thread(p->m2))) l->thread_wrong++;
    switch (e->type)
    {
        case WRTC_CONNECTION_EV_STATE:
            l->state = e->state;
            if (e->state == WRTC_CONNECTION_CONNECTED) l->is_connected = 1;
            break;
        case WRTC_CONNECTION_EV_CANDIDATE:
            /* trickle: vai ao outro lado se ele ja tem a nossa descricao; senao espera */
            if (other->c && other->has_remote) wrtc_connection_remote_candidate(other->c, e->text);
            else if (l->n_cand < 32) snprintf(l->cand[l->n_cand++], sizeof l->cand[0], "%s", e->text);
            break;
        case WRTC_CONNECTION_EV_END_OF_CANDIDATES: l->end_cand = 1; break;
        case WRTC_CONNECTION_EV_TRACK: l->track_new++; break;
        case WRTC_CONNECTION_EV_FRAME:
            if (e->track >= 0 && e->track < 4 && l->nq[e->track] < MAX_Q)
            {
                Frame* q = &l->q[e->track][l->nq[e->track]++];
                q->d = (uint8_t*)malloc(e->n);
                if (q->d) memcpy(q->d, e->data, e->n);
                q->n = e->n;
                q->key = e->key;
            }
            break;
        case WRTC_CONNECTION_EV_REQUEST_KEYFRAME: l->request_key++; break;
        case WRTC_CONNECTION_EV_RATE: l->rates++; l->rate = e->rate_bps; break;
        case WRTC_CONNECTION_EV_CHANNEL_OPEN: l->channel_open++; l->channel_new += e->fresh; break;
        case WRTC_CONNECTION_EV_CHANNEL_CLOSED: l->channel_closed++; break;
        case WRTC_CONNECTION_EV_CHANNEL_MESSAGE:
            l->n_msg++;
            snprintf(l->last_msg, sizeof l->last_msg, "%.*s", (int)(e->n < 60 ? e->n : 60), (const char*)e->data);
            if (l->eco) wrtc_connection_channel_send(c, (uint16_t)e->channel, e->binary, e->data, e->n);   /* API de dentro do callback */
            break;
        default: break;
    }
}

static void passes_candidates(Par* p)
{
    for (int k = 0; k < 2; k++)
    {
        Side* l = &p->l[k];
        Side* o = &p->l[1 - k];
        if (!o->has_remote) continue;
        for (int i = 0; i < l->n_cand; i++) wrtc_connection_remote_candidate(o->c, l->cand[i]);
        l->n_cand = 0;
    }
}

typedef int (*Cond)(Par* p);
static int run(Par* p, Cond cond, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        if (cond && cond(p)) return 1;
        if (p->m2) { wrtc_engine_events(p->m, 2); wrtc_engine_events(p->m2, 2); }
        else wrtc_engine_events(p->m, 5);
        passes_candidates(p);
    }
    return cond ? cond(p) : 1;
}

static int connectedCount(Par* p) { return p->l[0].is_connected && p->l[1].is_connected; }

static WrtcConnection* is_new(Par* p, int k)
{
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    WrtcConnectionConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.callback = cb;
    cfg.user = &p->l[k];
    cfg.locais = &lo;
    cfg.n_locais = 1;
    p->l[k].par = p;
    p->l[k].k = k;
    p->l[k].c = wrtc_connection_create(k == 1 && p->m2 ? p->m2 : p->m, &cfg);
    return p->l[k].c;
}

static void free_frames(Par* p)
{
    for (int k = 0; k < 2; k++)
        for (int t = 0; t < 4; t++)
            for (int i = 0; i < p->l[k].nq[t]; i++) free(p->l[k].q[t][i].d);
}

/* A oferece, B responde (o SDP em texto, como na signaling). */
static int negotiates(Par* p, char* sdp)
{
    int n = wrtc_connection_offer(p->l[0].c, sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    int r = wrtc_connection_remote_offer(p->l[1].c, sdp, (size_t)n - 1);
    if (r != WRTC_OK) return r;
    p->l[1].has_remote = 1;
    n = wrtc_connection_answer(p->l[1].c, sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    r = wrtc_connection_remote_answer(p->l[0].c, sdp, (size_t)n - 1);
    if (r != WRTC_OK) return r;
    p->l[0].has_remote = 1;
    passes_candidates(p);
    return WRTC_OK;
}

static Par* par_create_with(int two_engines)
{
    Par* p = (Par*)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->thread_app = wrtc_thread_id();
    p->m = wrtc_engine_create(NULL);
    if (two_engines) p->m2 = wrtc_engine_create(NULL);
    if (!p->m || (two_engines && !p->m2) || !is_new(p, 0) || !is_new(p, 1))
    {
        if (p->l[0].c) wrtc_connection_close(p->l[0].c);
        if (p->l[1].c) wrtc_connection_close(p->l[1].c);
        wrtc_engine_destroy(p->m);
        wrtc_engine_destroy(p->m2);
        free(p);
        return NULL;
    }
    return p;
}

static Par* par_create(void) { return par_create_with(0); }

static void par_destroy(Par* p)
{
    if (!p) return;
    for (int k = 0; k < 2; k++) if (p->l[k].c) wrtc_connection_close(p->l[k].c);
    wrtc_engine_destroy(p->m);
    wrtc_engine_destroy(p->m2);
    free_frames(p);
    free(p);
}

/* ================================================================== uso fora de ordem */

void test_connection_outside_of_order(TestResult* r)
{
    /* resposta sem oferta, resposta remota sem oferta nossa, canal e quadro antes de negociar,
     * candidato antes da descricao do outro lado, trilha depois de negociar, SDP de lixo: tudo
     * recusado na hora, sem travar; depois a negociacao direita funciona */
    static char sdp[SDP_CAP];
    t_start(r);
    Par* p = par_create();
    T_ASSERT(r, p != NULL, "par");
    WrtcConnection *a = p->l[0].c, *b = p->l[1].c;
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL };
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    uint8_t q[16] = { 0 };
    int e1 = wrtc_connection_answer(a, sdp, sizeof sdp);
    int e2 = wrtc_connection_remote_answer(a, "v=0\r\n", 5);
    int e3 = wrtc_connection_channel(a, &cc);
    int e4 = wrtc_connection_send_frame(a, 0, q, sizeof q, 0, wrtc_now_us());
    int e5 = wrtc_connection_remote_candidate(a, "candidate:1 1 udp 2130706431 127.0.0.1 9 typ host");
    int e6 = wrtc_connection_offer(a, sdp, sizeof sdp);          /* nada a negociar ainda */
    int garbage = wrtc_connection_remote_offer(b, "this is not SDP", 15);
    int t1 = wrtc_connection_track(a, &tv), t2 = wrtc_connection_track(b, &tv), d1 = wrtc_connection_data(a);
    int short_one = wrtc_connection_offer(a, sdp, 10);               /* nao cabe: fica como antes */
    int ok = negotiates(p, sdp);
    int e7 = wrtc_connection_track(a, &tv);
    int e8 = wrtc_connection_offer(a, sdp, sizeof sdp);
    int e9 = wrtc_connection_send_frame(a, 5, q, sizeof q, 0, wrtc_now_us());
    int con = run(p, connectedCount, 10000);
    par_destroy(p);
    T_ASSERT(r, e1 == WRTC_ERROR_STATE && e2 == WRTC_ERROR_STATE && e3 == WRTC_ERROR_STATE && e4 == WRTC_ERROR_STATE && e5 == WRTC_ERROR_STATE && e6 == WRTC_ERROR_STATE,
             "before negotiating: answer %d, remote answer %d, channel %d, frame %d, candidate %d, empty offer %d", e1, e2, e3, e4, e5, e6);
    T_ASSERT(r, garbage < 0 && t1 == 0 && t2 == 0 && d1 == WRTC_OK && short_one == WRTC_ERROR_SHORT, "junk SDP %d; tracks %d %d; data %d; short buffer %d", garbage, t1, t2, d1, short_one);
    T_ASSERT(r, ok == WRTC_OK && e7 == WRTC_ERROR_STATE && e8 == WRTC_ERROR_STATE && e9 == WRTC_ERROR_STATE && con,
             "negotiation %d; after: track %d, offer %d, frame on a missing track %d; connected %d", ok, e7, e8, e9, con);
}

/* ================================================================== conecta e transmite */

static int channel_ok(Par* p) { return p->l[0].n_msg >= 1 && p->l[1].channel_new >= 1; }

typedef struct Wait { Par* p; int track, n; } Wait;
static Wait g_wait;
static int arrived(Par* p) { (void)p; return g_wait.p->l[1].nq[g_wait.track] >= g_wait.n; }

/* log da conexao: conta os "conectada" (vem das tarefas no pool: contador atomico) */
static xatomic_int g_log_connected, g_log_total;
static void log_count(WrtcLogLevel level, const char* module, const char* text, void* u)
{
    (void)level; (void)u;
    atomic_add_inline(&g_log_total, 1);
    if (!strcmp(module, "connection") && strstr(text, ": connected, ")) atomic_add_inline(&g_log_connected, 1);
}

void test_connection_two(TestResult* r)
{
    /* A oferece video H.264 (envia e recebe), audio Opus (envia) e dados; B so tem video. Pelo UDP
     * em loopback: ICE, DTLS, SRTP e SCTP. Os 30 quadros H.264 da amostra e 50 de audio chegam
     * identicos em B; o canal aberto por A chega a B como novo e o eco volta; B ganha o audio
     * como trilha nova */
    static char sdp[SDP_CAP];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 30, "H.264 sample");
    Par* p = par_create();
    if (!p) { sample_free(am); T_ASSERT(r, 0, "par"); }
    WrtcFormat h264 = WRTC_FMT_H264;
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, "flow", "video" };
    WrtcTrackConfig ta = { WRTC_SDP_AUDIO, WRTC_SDP_SENDONLY, NULL, 0, "flow", "audio" };
    int va = wrtc_connection_track(p->l[0].c, &tv), aa = wrtc_connection_track(p->l[0].c, &ta);
    wrtc_connection_data(p->l[0].c);
    int vb = wrtc_connection_track(p->l[1].c, &tv);
    atomic_set_inline(&g_log_connected, 0);
    atomic_set_inline(&g_log_total, 0);
    wrtc_log_define(WRTC_LOG_INFO, log_count, NULL);
    int neg = negotiates(p, sdp);
    uint64_t t0 = wrtc_now_us();
    int con = neg == WRTC_OK && run(p, connectedCount, 10000);
    uint64_t t_con = wrtc_now_us() - t0;
    wrtc_log_define(WRTC_LOG_NONE, NULL, NULL);
    int log_con = atomic_get_inline(&g_log_connected), log_total = atomic_get_inline(&g_log_total);
    /* canal de dados: A abre, B responde com eco */
    p->l[1].eco = 1;
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.label = "chat";
    int ch = con ? wrtc_connection_channel(p->l[0].c, &cc) : -1;
    run(p, NULL, 200);
    int env_msg = ch >= 0 ? wrtc_connection_channel_send(p->l[0].c, (uint16_t)ch, 0, "hey", 3) : -1;
    int channel = run(p, channel_ok, 3000);
    /* video e audio */
    int env_v = 0, env_a = 0;
    for (int i = 0; i < 30 && con; i++)
    {
        uint64_t now = wrtc_now_us();
        env_v += wrtc_connection_send_frame(p->l[0].c, va, am->q[i], am->tq[i], 0, now) == WRTC_OK;
        uint8_t opus[80];
        for (int j = 0; j < 2; j++)
        {
            for (int b = 0; b < 80; b++) opus[b] = (uint8_t)(i * 2 + j + b * 3);
            env_a += wrtc_connection_send_frame(p->l[0].c, aa, opus, sizeof opus, 0, now + (uint64_t)j * 20000u) == WRTC_OK;
        }
        run(p, NULL, 33);
    }
    g_wait.p = p;
    g_wait.track = 0;
    g_wait.n = 30;
    run(p, arrived, 3000);
    g_wait.track = 1;
    g_wait.n = 60;
    run(p, arrived, 2000);
    run(p, NULL, 1200);                                      /* um RTCP: RR com o RTT */
    int equal_v = 0, equal_a = 0;
    char reason[128] = "";
    for (int i = 0; i < p->l[1].nq[0] && i < 30; i++) if (same_frame(WRTC_FMT_H264, am->q[i], am->tq[i], p->l[1].q[0][i].d, p->l[1].q[0][i].n, reason, sizeof reason)) equal_v++;
    for (int i = 0; i < p->l[1].nq[1] && i < 60; i++)
    {
        uint8_t opus[80];
        for (int b = 0; b < 80; b++) opus[b] = (uint8_t)(i + b * 3);
        equal_a += p->l[1].q[1][i].n == 80 && !memcmp(p->l[1].q[1][i].d, opus, 80);
    }
    WrtcConnectionStats sa, sb;
    wrtc_connection_stats(p->l[0].c, &sa);
    wrtc_connection_stats(p->l[1].c, &sb);
    int new_b = p->l[1].track_new, msg_a = p->l[0].n_msg, new_item_b = p->l[1].channel_new, thr = p->l[0].thread_wrong + p->l[1].thread_wrong;
    char eco[64];
    snprintf(eco, sizeof eco, "%s", p->l[0].last_msg);
    int rates = p->l[0].rates;
    par_destroy(p);
    sample_free(am);
    if (verbose())
    {
        printf("  connected in %.1f ms; video %d of 30 identical, audio %d of 60; A sent %lld datagrams, B %lld; RTT %u us; rate %u bps\n",
               (double)t_con / 1000.0, equal_v, equal_a, sa.datagrams_sent, sb.datagrams_sent, sa.rtt_us, sa.rate_bps);
        printf("  A: DTLS client %d, controlling %d; B: DTLS client %d, controlling %d; B tracks: %s/%s and %s/%s\n",
               sa.dtls_client, sa.controlando, sb.dtls_client, sb.controlando, sb.tracks[0].mid, sb.tracks[0].codec, sb.tracks[1].mid, sb.tracks[1].codec);
    }
    T_ASSERT(r, va == 0 && aa == 1 && vb == 0 && neg == WRTC_OK && con, "tracks %d %d %d, negotiation %d, connected %d", va, aa, vb, neg, con);
    T_ASSERT(r, t_con < 1500000, "connected in %.0f ms on loopback (the network thread must wake on commands)", (double)t_con / 1000.0);
    T_ASSERT(r, log_con == 2 && log_total >= 4, "log: %d 'connected' (expected 2, one per connection), %d records in total", log_con, log_total);
    T_ASSERT(r, sa.controlando && !sb.controlando && sa.dtls_client == 0 && sb.dtls_client == 1, "roles: ICE %d/%d, DTLS client %d/%d", sa.controlando, sb.controlando, sa.dtls_client, sb.dtls_client);
    T_ASSERT(r, ch >= 0 && ch % 2 == 1 && env_msg == WRTC_OK && channel && new_item_b == 1 && msg_a == 1 && !strcmp(eco, "hey"), "channel %d (A is DTLS server: odd id), send %d, B saw %d new, echo '%s'", ch, env_msg, new_item_b, eco);
    T_ASSERT(r, env_v == 30 && equal_v == 30, "video: %d sent, %d of 30 identical on B (%s)", env_v, equal_v, reason);
    T_ASSERT(r, env_a == 60 && equal_a == 60 && new_b == 1, "audio: %d sent, %d of 60 identical; new track on B %d", env_a, equal_a, new_b);
    T_ASSERT(r, sa.failures_srtp == 0 && sb.failures_srtp == 0 && sb.tracks[0].frames_received == 30 && sb.tracks[0].lost_count == 0 && sa.tracks[0].packets_sent > 30,
             "statistics: SRTP %lld/%lld, B received %lld frames, %lld lost, A sent %lld packets", sa.failures_srtp, sb.failures_srtp, sb.tracks[0].frames_received,
             sb.tracks[0].lost_count, sa.tracks[0].packets_sent);
    T_ASSERT(r, sa.rtt_us > 0 && sa.rtt_us < 100000 && rates >= 1, "RTT from RR %u us; %d rate warnings", sa.rtt_us, rates);
    T_ASSERT(r, !thr, "%d callbacks outside the thread calling wrtc_engine_events", thr);
}

/* ================================================================== threads */

void test_connection_callbacks(TestResult* r)
{
    /* Os callbacks so rodam na thread que chama wrtc_engine_events (aqui, a do teste): nenhum cai
     * na thread de rede do motor nem num worker do pool, onde rodam as tarefas das conexoes */
    static char sdp[SDP_CAP];
    t_start(r);
    Par* p = par_create();
    T_ASSERT(r, p != NULL, "par");
    wrtc_connection_data(p->l[0].c);
    int neg = negotiates(p, sdp);
    /* a thread do teste so roda eventos: todos na thread dela; a de rede e outra */
    int con = neg == WRTC_OK && run(p, connectedCount, 10000);
    int cb = p->l[0].callbacks + p->l[1].callbacks, wrong = p->l[0].thread_wrong + p->l[1].thread_wrong;
    uint64_t network = wrtc_engine_thread(p->m);
    par_destroy(p);
    T_ASSERT(r, con && cb > 4 && !wrong && network && network != wrtc_thread_id(), "connected %d; %d callbacks, %d outside the thread; network thread %llx", con, cb, wrong, (unsigned long long)network);
}

/* threads de rede vivas, pelo contador do motor (as do pool do xplatbase nascem e morrem sozinhas) */
static int threads_alive(void) { const WrtcCounter* c = wrtc_counter_find("WrtcEngine net"); return c ? (int)wrtc_counter_live(c) : 0; }

void test_connection_close_limpo(TestResult* r)
{
    /* Fechar com quadros e mensagens ainda na fila, no meio do trafego: a thread de rede acaba, as
     * tarefas no pool terminam, e nao sobra thread, objeto nem bloco do pool (o executor confere
     * os objetos e os blocos no fim do caso). Duas vezes seguidas, para pegar sobra acumulada */
    static char sdp[SDP_CAP];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 30, "sample");
    int before = threads_alive(), during = -1, con[2] = { 0, 0 }, after_of_close = 0, buffers_ok = 0;
    for (int run_loop = 0; run_loop < 2; run_loop++)
    {
        Par* p = par_create();
        if (!p) break;
        if (run_loop == 0) during = threads_alive();
        WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL };
        wrtc_connection_track(p->l[0].c, &tv);
        wrtc_connection_track(p->l[1].c, &tv);
        wrtc_connection_data(p->l[0].c);
        if (negotiates(p, sdp) == WRTC_OK) con[run_loop] = run(p, connectedCount, 10000);
        WrtcDcChannelConfig cc;
        memset(&cc, 0, sizeof cc);
        int ch = wrtc_connection_channel(p->l[0].c, &cc);
        run(p, NULL, 100);
        for (int i = 0; i < 30; i++) wrtc_connection_send_frame(p->l[0].c, 0, am->q[i], am->tq[i], 0, wrtc_now_us());
        static uint8_t large[200000];
        if (ch >= 0) for (int i = 0; i < 5; i++) wrtc_connection_channel_send(p->l[0].c, (uint16_t)ch, 1, large, sizeof large);
        /* sem esperar: fecha com tudo isso na fila (e eventos dela ainda na fila do motor) */
        if (run_loop == 0)
        {
            /* B manda 20 mensagens para A e ninguem le os eventos por 200 ms: os de A ficam na fila do motor */
            if (ch >= 0) for (int i = 0; i < 20; i++) wrtc_connection_channel_send(p->l[1].c, (uint16_t)ch, 0, "x", 1);
            wrtc_sleep_ms(200);
            int before_cb = p->l[0].callbacks;
            wrtc_connection_close(p->l[0].c);
            p->l[0].c = NULL;
            run(p, NULL, 50);
            after_of_close += p->l[0].callbacks - before_cb;   /* nenhum evento da fechada pode chegar */
            wrtc_connection_close(p->l[1].c);
            p->l[1].c = NULL;
            WrtcEngineCounters mc;
            wrtc_engine_counters(p->m, &mc);
            buffers_ok = mc.buffers_free == mc.buffers && mc.buffers > 0;
        }
        par_destroy(p);                                       /* fecha o que sobrou e o motor */
    }
    int after = threads_alive();
    sample_free(am);
    T_ASSERT(r, con[0] && con[1], "connected %d and %d", con[0], con[1]);
    T_ASSERT(r, during == before + 1 && after == before, "threads: %d before, %d with the engine (the network one), %d after", before, during, after);
    T_ASSERT(r, !after_of_close && buffers_ok, "%d callbacks from the already closed connection; datagram buffers all returned %d", after_of_close, buffers_ok);
}

void test_connection_event_wake(TestResult* r)
{
    /* Quem espera em wrtc_engine_events (aqui ate 3 s) volta assim que chega um evento: a
     * mensagem do canal ida e volta (eco) leva milissegundos, nao o prazo inteiro */
    static char sdp[SDP_CAP];
    t_start(r);
    Par* p = par_create();
    T_ASSERT(r, p != NULL, "par");
    p->l[1].eco = 1;
    wrtc_connection_data(p->l[0].c);
    int con = negotiates(p, sdp) == WRTC_OK && run(p, connectedCount, 10000);
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    int ch = con ? wrtc_connection_channel(p->l[0].c, &cc) : -1;
    run(p, channel_ok, 500);                                   /* abre (sem mensagem ainda: canal_ok so com o eco) */
    run(p, NULL, 200);
    double pior = 0;
    int wraps = 0;
    for (int i = 0; i < 5 && ch >= 0; i++)
    {
        int before = p->l[0].n_msg;
        wrtc_connection_channel_send(p->l[0].c, (uint16_t)ch, 0, "oi", 2);
        uint64_t t0 = wrtc_now_us();
        while (p->l[0].n_msg == before && wrtc_now_us() - t0 < 4000000ull) wrtc_engine_events(p->m, 3000);
        double ms = (double)(wrtc_now_us() - t0) / 1000.0;
        if (ms > pior) pior = ms;
        wraps += p->l[0].n_msg > before;
    }
    par_destroy(p);
    if (verbose()) printf("  channel echo: worst round trip %.2f ms (waiting up to 3000 ms in wrtc_engine_events)\n", pior);
    T_ASSERT(r, con && ch >= 0 && wraps == 5 && pior < 500, "connected %d, channel %d; %d of 5 echoes, worst %.1f ms", con, ch, wraps, pior);
}

/* tira as linhas a=ssrc e a=ssrc-group do SDP (como faz quem so anuncia pelo mid) */
static size_t without_ssrc(char* s)
{
    char* w = s;
    for (char* l = s; *l;)
    {
        char* end = strchr(l, '\n');
        size_t n = end ? (size_t)(end - l) + 1 : strlen(l);
        if (strncmp(l, "a=ssrc", 6) != 0) { memmove(w, l, n); w += n; }
        l += n;
    }
    *w = 0;
    return (size_t)(w - s);
}

void test_connection_ssrc_by_mid(TestResult* r)
{
    /* A oferta de A chega a B sem as linhas a=ssrc (RFC 8843: a trilha se acha pelo mid): B
     * aprende o SSRC do video de A pela extensao mid do primeiro pacote, e os quadros chegam */
    static char sdp[SDP_CAP];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    Par* p = par_create();
    if (!p) { sample_free(am); T_ASSERT(r, 0, "par"); }
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDONLY, NULL, 0, NULL, NULL };
    WrtcTrackConfig tb = { WRTC_SDP_VIDEO, WRTC_SDP_RECVONLY, NULL, 0, NULL, NULL };
    wrtc_connection_track(p->l[0].c, &tv);
    wrtc_connection_track(p->l[1].c, &tb);
    int n = wrtc_connection_offer(p->l[0].c, sdp, SDP_CAP), r1 = -1, r2 = -1, r3 = -1, had = n > 0 && strstr(sdp, "a=ssrc:") != NULL;
    if (n > 0)
    {
        size_t m = without_ssrc(sdp);
        r1 = wrtc_connection_remote_offer(p->l[1].c, sdp, m);
        p->l[1].has_remote = 1;
        n = wrtc_connection_answer(p->l[1].c, sdp, SDP_CAP);
        r2 = n > 0 ? WRTC_OK : n;
        r3 = n > 0 ? wrtc_connection_remote_answer(p->l[0].c, sdp, (size_t)n - 1) : n;
        p->l[0].has_remote = 1;
    }
    int con = r3 == WRTC_OK && run(p, connectedCount, 10000);
    for (int i = 0; i < 10 && con; i++) { wrtc_connection_send_frame(p->l[0].c, 0, am->q[i], am->tq[i], 0, wrtc_now_us()); run(p, NULL, 33); }
    g_wait.p = p;
    g_wait.track = 0;
    g_wait.n = 10;
    run(p, arrived, 3000);
    int equal = 0;
    char reason[128] = "";
    for (int i = 0; i < p->l[1].nq[0] && i < 10; i++) equal += same_frame(WRTC_FMT_H264, am->q[i], am->tq[i], p->l[1].q[0][i].d, p->l[1].q[0][i].n, reason, sizeof reason);
    par_destroy(p);
    sample_free(am);
    T_ASSERT(r, had && r1 == WRTC_OK && r2 == WRTC_OK && r3 == WRTC_OK && con, "offer with ssrc %d; steps %d %d %d; connected %d", had, r1, r2, r3, con);
    T_ASSERT(r, equal == 10, "%d of 10 frames identical with the SSRC learned by mid (%s)", equal, reason);
}


/* RTCP BYE no fechamento (A12, pendencia 4.5). Dois cenarios: quem fecha MANDA video (BYE do SSRC
 * de midia) e quem fecha so RECEBE (BYE do SSRC dos RR). Nos dois, o outro lado recebe um BYE --
 * autenticado, pelo SRTCP -- antes de a conexao sumir. */
static Par* g_bye_par;
static int arrived_bye(Par* p)
{
    WrtcConnectionStats e;
    (void)p;
    return g_bye_par->l[1].c && wrtc_connection_stats(g_bye_par->l[1].c, &e) == WRTC_OK && e.byes_received >= 1;
}

static int bye_scenario(int quem_close_send, long long* received_count, int* did_connect)
{
    static char sdp[SDP_CAP];
    Sample* am = sample_read(WRTC_FMT_H264);
    Par* p = par_create();
    *received_count = -1; *did_connect = 0;
    if (!am || !p) { sample_free(am); par_destroy(p); return 0; }
    /* l[0] fecha; l[1] observa */
    WrtcTrackConfig do_send = { WRTC_SDP_VIDEO, WRTC_SDP_SENDONLY, NULL, 0, NULL, NULL };
    WrtcTrackConfig receive = { WRTC_SDP_VIDEO, WRTC_SDP_RECVONLY, NULL, 0, NULL, NULL };
    wrtc_connection_track(p->l[0].c, quem_close_send ? &do_send : &receive);
    wrtc_connection_track(p->l[1].c, quem_close_send ? &receive : &do_send);
    int con = negotiates(p, sdp) == WRTC_OK && run(p, connectedCount, 10000);
    *did_connect = con;
    int from = quem_close_send ? 0 : 1;
    for (int i = 0; i < 10 && con; i++) { wrtc_connection_send_frame(p->l[from].c, 0, am->q[i], am->tq[i], 0, wrtc_now_us()); run(p, NULL, 33); }
    run(p, NULL, 300);
    WrtcConnectionStats before;
    long long before_bye = wrtc_connection_stats(p->l[1].c, &before) == WRTC_OK ? before.byes_received : -1;
    wrtc_connection_close(p->l[0].c);
    p->l[0].c = NULL; p->l[0].has_remote = 0;
    g_bye_par = p;
    run(p, arrived_bye, 3000);
    WrtcConnectionStats e;
    if (wrtc_connection_stats(p->l[1].c, &e) == WRTC_OK) *received_count = e.byes_received - (before_bye > 0 ? before_bye : 0);
    par_destroy(p);
    sample_free(am);
    return before_bye == 0;
}

void test_connection_bye_in_closing(TestResult* r)
{
    long long rec_send = -1, rec_reception = -1;
    int con1 = 0, con2 = 0;
    t_start(r);
    int ok1 = bye_scenario(1, &rec_send, &con1);
    int ok2 = bye_scenario(0, &rec_reception, &con2);
    printf("Connection.ByeOnClose: the sender closes -> %lld BYE; the receive-only side closes -> %lld BYE\n", rec_send, rec_reception);
    T_ASSERT(r, con1 && con2, "connect (%d %d)", con1, con2);
    T_ASSERT(r, ok1 && ok2, "no BYE before closing (%d %d)", ok1, ok2);
    T_ASSERT(r, rec_send == 1, "closing while sending video: the peer received %lld BYE (expected 1)", rec_send);
    T_ASSERT(r, rec_reception == 1, "closing while only receiving: the peer received %lld BYE (expected 1)", rec_reception);
}

static int one_frame(Par* p) { return p->l[1].nq[0] >= g_wait.n; }

void test_connection_two_engines(TestResult* r)
{
    /* Cada conexao no seu motor. Com o motor de A parado (sem trafego chegando), um quadro grande
     * que o ritmo espalha depende dos temporizadores da thread de rede de A: o prazo novo que a
     * tarefa posta tem de acorda-la, e o quadro chega em B no tempo do ritmo, nao no da volta de
     * 1 s da thread */
    static char sdp[SDP_CAP];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 4, "sample");
    Par* p = par_create_with(1);
    if (!p) { sample_free(am); T_ASSERT(r, 0, "par"); }
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDONLY, NULL, 0, NULL, NULL };
    WrtcTrackConfig tb = { WRTC_SDP_VIDEO, WRTC_SDP_RECVONLY, NULL, 0, NULL, NULL };
    wrtc_connection_track(p->l[0].c, &tv);
    wrtc_connection_track(p->l[1].c, &tb);
    int con = negotiates(p, sdp) == WRTC_OK && run(p, connectedCount, 10000);
    size_t largest = 0;
    int qm = 0;
    for (int i = 0; i < am->nq; i++) if (am->tq[i] > largest) { largest = am->tq[i]; qm = i; }
    double pior = 0;
    int arrived_all = 1;
    for (int k = 0; k < 3 && con; k++)
    {
        run(p, NULL, 1300);                                  /* parado: so RTCP e consentimento */
        g_wait.p = p;
        g_wait.track = 0;
        g_wait.n = p->l[1].nq[0] + 1;
        uint64_t t0 = wrtc_now_us();
        wrtc_connection_send_frame(p->l[0].c, 0, am->q[k ? qm : 0], am->tq[k ? qm : 0], 0, wrtc_now_us());
        arrived_all &= run(p, one_frame, 3000);
        double ms = (double)(wrtc_now_us() - t0) / 1000.0;
        if (ms > pior) pior = ms;
    }
    uint64_t r1 = wrtc_engine_thread(p->m), r2 = wrtc_engine_thread(p->m2);
    int wrong = p->l[0].thread_wrong + p->l[1].thread_wrong;
    par_destroy(p);
    sample_free(am);
    if (verbose()) printf("  %zu-byte frame: worst arrival %.1f ms with A's engine idle\n", largest, pior);
    T_ASSERT(r, con && r1 && r2 && r1 != r2 && !wrong, "connected %d; network threads %llx and %llx; %d callbacks outside", con, (unsigned long long)r1, (unsigned long long)r2, wrong);
    T_ASSERT(r, arrived_all && pior < 400, "frames with the engine idle: %d arrived, worst %.1f ms (the pacer deadline must wake the network thread)", arrived_all, pior);
}

/* ================================================================== varias conexoes */

#define PAIRS 6

typedef struct Many { Par* p[PAIRS]; } Many;

static int all_connected(Many* m) { for (int i = 0; i < PAIRS; i++) if (!connectedCount(m->p[i])) return 0; return 1; }
static int all_msgs(Many* m, int n) { for (int i = 0; i < PAIRS; i++) if (m->p[i]->l[0].n_msg < n) return 0; return 1; }

void test_connection_several(TestResult* r)
{
    /* 6 pares (12 conexoes) num motor so: todas conectam e trocam 20 mensagens com eco ao mesmo
     * tempo; o trabalho delas roda no pool, em paralelo */
    static char sdp[SDP_CAP];
    t_start(r);
    Many mu;
    memset(&mu, 0, sizeof mu);
    WrtcEngine* m = wrtc_engine_create(NULL);
    T_ASSERT(r, m != NULL, "engine");
    int created = 0, negotiated = 0;
    for (int i = 0; i < PAIRS; i++)
    {
        Par* p = (Par*)calloc(1, sizeof *p);
        if (!p) break;
        p->m = m;
        p->thread_app = wrtc_thread_id();
        mu.p[i] = p;
        if (!is_new(p, 0) || !is_new(p, 1)) break;
        created++;
        p->l[1].eco = 1;
        wrtc_connection_data(p->l[0].c);
        negotiated += negotiates(p, sdp) == WRTC_OK;
    }
    uint64_t t0 = wrtc_now_us(), end = t0 + 15000000ull;
    while (created == PAIRS && wrtc_now_us() < end && !all_connected(&mu))
    {
        wrtc_engine_events(m, 5);
        for (int i = 0; i < PAIRS; i++) passes_candidates(mu.p[i]);
    }
    int con = created == PAIRS && all_connected(&mu);
    uint64_t t_con = wrtc_now_us() - t0;
    int channels[PAIRS];
    for (int i = 0; i < PAIRS; i++)
    {
        WrtcDcChannelConfig cc;
        memset(&cc, 0, sizeof cc);
        channels[i] = con ? wrtc_connection_channel(mu.p[i]->l[0].c, &cc) : -1;
    }
    end = wrtc_now_us() + 1000000ull;
    while (wrtc_now_us() < end) wrtc_engine_events(m, 5);
    for (int k = 0; k < 20 && con; k++)
        for (int i = 0; i < PAIRS; i++) if (channels[i] >= 0) wrtc_connection_channel_send(mu.p[i]->l[0].c, (uint16_t)channels[i], 0, "x", 1);
    end = wrtc_now_us() + 5000000ull;
    while (wrtc_now_us() < end && !all_msgs(&mu, 20)) wrtc_engine_events(m, 5);
    int msgs = all_msgs(&mu, 20);
    WrtcEngineCounters mc;
    wrtc_engine_counters(m, &mc);
    long long tasks = mc.tasks;
    for (int i = 0; i < PAIRS; i++)
    {
        if (!mu.p[i]) continue;
        for (int k = 0; k < 2; k++) if (mu.p[i]->l[k].c) wrtc_connection_close(mu.p[i]->l[k].c);
        free(mu.p[i]);
    }
    wrtc_engine_destroy(m);
    if (verbose()) printf("  %d pairs connected in %.1f ms; %lld tasks in the pool\n", PAIRS, (double)t_con / 1000.0, tasks);
    T_ASSERT(r, created == PAIRS && negotiated == PAIRS && con, "created %d, negotiated %d, connected %d", created, negotiated, con);
    T_ASSERT(r, msgs, "the echoes did not come back on all pairs");
}

static int state_connected(Par* p)
{
    return wrtc_connection_state(p->l[0].c) == WRTC_CONNECTION_CONNECTED &&
           wrtc_connection_state(p->l[1].c) == WRTC_CONNECTION_CONNECTED &&
           p->l[0].state == WRTC_CONNECTION_CONNECTED &&
           p->l[1].state == WRTC_CONNECTION_CONNECTED;
}

static int renegotiates_of(Par* p, int quem, char* sdp)
{
    int other = 1 - quem;
    p->l[0].has_remote = p->l[1].has_remote = 0;
    p->l[0].n_cand = p->l[1].n_cand = 0;
    int n = wrtc_connection_offer(p->l[quem].c, sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    int r = wrtc_connection_remote_offer(p->l[other].c, sdp, (size_t)n - 1);
    if (r != WRTC_OK) return r;
    p->l[other].has_remote = 1;
    n = wrtc_connection_answer(p->l[other].c, sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    r = wrtc_connection_remote_answer(p->l[quem].c, sdp, (size_t)n - 1);
    if (r != WRTC_OK) return r;
    p->l[quem].has_remote = 1;
    passes_candidates(p);
    return WRTC_OK;
}

void test_connection_restart_ice(TestResult* r)
{
    /* Reinicio suave (mesmo socket, iniciado por B) e troca de rede (socket novo em A) numa sessao
     * ativa: DTLS, SRTP e DataChannel seguem sem reconectar nem fechar canal. */
    static char sdp[SDP_CAP];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    Par* p = par_create();
    if (!p) { sample_free(am); T_ASSERT(r, 0, "par"); }
    p->l[1].eco = 1;
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL };
    wrtc_connection_track(p->l[0].c, &tv);
    wrtc_connection_track(p->l[1].c, &tv);
    wrtc_connection_data(p->l[0].c);

    int err_before = wrtc_connection_restart_ice(p->l[0].c) == WRTC_ERROR_STATE &&
                    wrtc_connection_restart_ice(NULL) == WRTC_ERROR_ARGUMENT &&
                    wrtc_connection_change_network(p->l[0].c, NULL, 1) == WRTC_ERROR_ARGUMENT;
    int con0 = negotiates(p, sdp) == WRTC_OK && run(p, state_connected, 10000);
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.label = "ctrl";
    int ch = con0 ? wrtc_connection_channel(p->l[0].c, &cc) : -1;
    if (ch >= 0) wrtc_connection_channel_send(p->l[0].c, (uint16_t)ch, 0, "early", 5);
    run(p, channel_ok, 3000);

    WrtcConnectionStats sa0, sb0, sa1, sb1, sa2, sb2;
    memset(&sa0, 0, sizeof sa0); memset(&sb0, 0, sizeof sb0);
    memset(&sa1, 0, sizeof sa1); memset(&sb1, 0, sizeof sb1);
    memset(&sa2, 0, sizeof sa2); memset(&sb2, 0, sizeof sb2);
    wrtc_connection_stats(p->l[0].c, &sa0);
    wrtc_connection_stats(p->l[1].c, &sb0);

    int of_without = wrtc_connection_offer(p->l[0].c, sdp, SDP_CAP);

    /* 1) Reinicio do ICE iniciado por B (quem respondeu na 1a troca). */
    int ri1 = wrtc_connection_restart_ice(p->l[1].c) == WRTC_OK && renegotiates_of(p, 1, sdp) == WRTC_OK && run(p, state_connected, 5000);
    run(p, NULL, 100);
    wrtc_connection_stats(p->l[0].c, &sa1);
    wrtc_connection_stats(p->l[1].c, &sb1);

    /* 2) Troca de rede em A (novo socket UDP no motor, fechando o antigo). */
    WrtcAddress lo4;
    wrtc_address_loopback(&lo4, 4, 0);
    int ri2 = wrtc_connection_change_network(p->l[0].c, &lo4, 1) == WRTC_OK && renegotiates_of(p, 0, sdp) == WRTC_OK && run(p, state_connected, 5000);
    int msgs_before = p->l[0].n_msg;
    if (ri2 && ch >= 0) wrtc_connection_channel_send(p->l[0].c, (uint16_t)ch, 0, "latest", 6);
    uint64_t t_cap = wrtc_now_us();
    for (int i = 0; i < 6 && ri2; i++)
    {
        wrtc_connection_send_frame(p->l[0].c, 0, am->q[i], am->tq[i], 0, t_cap + (uint64_t)i * 33333ull);
        run(p, NULL, 30);
    }
    g_wait.p = p;
    g_wait.track = 0;
    g_wait.n = 6;
    run(p, arrived, 3000);
    wrtc_connection_stats(p->l[0].c, &sa2);
    wrtc_connection_stats(p->l[1].c, &sb2);

    int echo_after = p->l[0].n_msg > msgs_before && !strcmp(p->l[0].last_msg, "latest");
    int frames_ok = p->l[1].nq[0] >= 6;
    int without_close = p->l[0].channel_closed == 0 && p->l[1].channel_closed == 0;

    par_destroy(p);
    sample_free(am);

    T_ASSERT(r, err_before && con0 && ch >= 0 && of_without == WRTC_ERROR_STATE, "errors %d, con0 %d, ch %d, of_without %d", err_before, con0, ch, of_without);
    T_ASSERT(r, ri1 && sa1.restarts_ice == 1 && sb1.restarts_ice == 1 && sa1.dtls_client == sa0.dtls_client && sb1.dtls_client == sb0.dtls_client,
             "B restart: ok %d, cont %d/%d, dtls %d/%d", ri1, sa1.restarts_ice, sb1.restarts_ice, sa1.dtls_client, sb1.dtls_client);
    T_ASSERT(r, ri2 && sa2.local.port != sa0.local.port && sa2.restarts_ice == 2 && sb2.restarts_ice == 2,
             "network_switch A: ok %d, port %u -> %u, cont %d/%d", ri2, sa0.local.port, sa2.local.port, sa2.restarts_ice, sb2.restarts_ice);
    T_ASSERT(r, echo_after && frames_ok && without_close && sa2.failures_srtp == 0 && sb2.failures_srtp == 0,
             "echo %d, frames %d, without_close %d, srtp %lld/%lld", echo_after, frames_ok, without_close, sa2.failures_srtp, sb2.failures_srtp);
}
