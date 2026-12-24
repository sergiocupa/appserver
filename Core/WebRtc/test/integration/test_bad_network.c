//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Integracao (etapas 0.6 e 3.3): rede ruim (proxy UDP controlavel com perda de 1%, 5% e
//  10%, atraso, jitter, duplicacao, reordenacao e corte de rota), relay TURN (servidor TURN em
//  UDP real e coturn quando disponivel) e troca de rede / reinicio do ICE no meio da sessao sem
//  refazer DTLS, SRTP nem SCTP/DataChannel.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_samples.h"
#include "test_proxy_udp.h"
#include "test_turn_server.h"
#include "test_util.h"
#include "connection/wrtc_connection.h"
#include "media/wrtc_stats.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_time.h"
#include "atomics.h"
#include "thread_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SDP_CAP   (64 * 1024)
#define MAX_RX    512
#define MAX_ENV   512
#define MAX_MSG   128
#define VIDEO_US  33333u
#define AUDIO_US  20000u
#define V         0
#define A         1

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== 0.6 Proxy UDP */

void test_integration_proxy_udp(TestResult* r)
{
    /* 10 000 pacotes UDP reais com 10% de perda configurada: perda medida entre 8% e 12%, mais
     * verificacao de atraso/jitter, duplicacao, reordenacao e bloqueio de rota. */
    t_start(r);
    T_ASSERT(r, wrtc_network_init() == WRTC_OK, "network");
    WrtcAddress lo, end0, end1, orig;
    wrtc_address_loopback(&lo, 4, 0);
    int error = 0;
    WrtcUdp* u0 = wrtc_udp_open(&lo, &error);
    WrtcUdp* u1 = wrtc_udp_open(&lo, &error);
    ProxyUdp* px = proxy_udp_create(20261029u);
    if (!u0 || !u1 || !px || wrtc_udp_local(u0, &end0) != WRTC_OK || wrtc_udp_local(u1, &end1) != WRTC_OK)
    {
        proxy_udp_destroy(px);
        wrtc_udp_close(u0);
        wrtc_udp_close(u1);
        T_ASSERT(r, 0, "sockets/proxy");
    }
    proxy_udp_destination(px, 0, &end0);
    proxy_udp_destination(px, 1, &end1);
    const WrtcAddress* p0 = proxy_udp_address(px, 0);

    /* 1) 10 000 pacotes com 10% de perda. */
    ProxyUdpLink cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.loss_pm = 100;
    proxy_udp_link(px, 0, &cfg);

    uint8_t* seen = (uint8_t*)calloc(10000, 1);
    int unique = 0, corrompidos = 0;
    uint8_t pkt[16], rx[64];
    for (int i = 0; i < 10000; i++)
    {
        wrtc_put_be32(pkt, (uint32_t)i);
        wrtc_put_be32(pkt + 4, (uint32_t)(i ^ 0xA5A55A5Au));
        wrtc_udp_send(u0, pkt, 8, p0);
        if ((i & 31) == 31)
        {
            while (wrtc_udp_receive(u1, rx, sizeof rx, &orig, 0) == 8)
            {
                uint32_t id = wrtc_be32(rx), chk = wrtc_be32(rx + 4);
                if (id < 10000 && chk == (id ^ 0xA5A55A5Au)) { if (seen && !seen[id]) { seen[id] = 1; unique++; } }
                else corrompidos++;
            }
            wrtc_sleep_ms(1);
        }
    }
    uint64_t lim = wrtc_now_us() + 300000ull;
    while (wrtc_now_us() < lim)
    {
        int n = wrtc_udp_receive(u1, rx, sizeof rx, &orig, 5);
        if (n <= 0) break;
        if (n == 8)
        {
            uint32_t id = wrtc_be32(rx), chk = wrtc_be32(rx + 4);
            if (id < 10000 && chk == (id ^ 0xA5A55A5Au)) { if (seen && !seen[id]) { seen[id] = 1; unique++; } }
            else corrompidos++;
        }
    }
    free(seen);
    ProxyUdpCounters ct10;
    proxy_udp_counters(px, 0, &ct10);
    int lost_measured = 10000 - unique;

    /* 2) Atraso + jitter + duplicacao + reordenacao. */
    proxy_udp_clear_counters(px);
    memset(&cfg, 0, sizeof cfg);
    cfg.delay_us = 25000;
    cfg.variation_us = 5000;
    cfg.dup_pm = 1000;
    proxy_udp_link(px, 0, &cfg);
    uint64_t t_env = wrtc_now_us();
    wrtc_put_be32(pkt, 777);
    wrtc_udp_send(u0, pkt, 4, p0);
    int copies = 0;
    uint64_t first_delay = 0;
    lim = wrtc_now_us() + 400000ull;
    while (wrtc_now_us() < lim && copies < 2)
    {
        if (wrtc_udp_receive(u1, rx, sizeof rx, &orig, 10) == 4 && wrtc_be32(rx) == 777)
        {
            if (!copies) first_delay = wrtc_now_us() - t_env;
            copies++;
        }
    }

    memset(&cfg, 0, sizeof cfg);
    cfg.reorder_pm = 500;
    cfg.reorder_us = 25000;
    proxy_udp_link(px, 0, &cfg);
    int outside_of_order = 0, largest_seq = -1, rec_reord = 0;
    for (int i = 0; i < 40; i++)
    {
        wrtc_put_be32(pkt, (uint32_t)i);
        wrtc_udp_send(u0, pkt, 4, p0);
        wrtc_sleep_ms(1);
        while (wrtc_udp_receive(u1, rx, sizeof rx, &orig, 0) == 4)
        {
            int sq = (int)wrtc_be32(rx);
            if (sq < largest_seq) outside_of_order++;
            else largest_seq = sq;
            rec_reord++;
        }
    }
    lim = wrtc_now_us() + 200000ull;
    while (wrtc_now_us() < lim && rec_reord < 40)
    {
        if (wrtc_udp_receive(u1, rx, sizeof rx, &orig, 5) == 4)
        {
            int sq = (int)wrtc_be32(rx);
            if (sq < largest_seq) outside_of_order++;
            else largest_seq = sq;
            rec_reord++;
        }
    }

    /* 3) Bloqueio e desbloqueio de rota. */
    proxy_udp_clear_counters(px);
    memset(&cfg, 0, sizeof cfg);
    proxy_udp_link(px, 0, &cfg);
    proxy_udp_block(px, 1);
    for (int i = 0; i < 30; i++) { wrtc_put_be32(pkt, (uint32_t)i); wrtc_udp_send(u0, pkt, 4, p0); }
    int arrived_blocked = wrtc_udp_receive(u1, rx, sizeof rx, &orig, 30) > 0;
    ProxyUdpCounters ct_blocked;
    proxy_udp_counters(px, 0, &ct_blocked);
    proxy_udp_block(px, 0);
    wrtc_put_be32(pkt, 999);
    wrtc_udp_send(u0, pkt, 4, p0);
    int voltou = wrtc_udp_receive(u1, rx, sizeof rx, &orig, 200) == 4 && wrtc_be32(rx) == 999;

    proxy_udp_destroy(px);
    wrtc_udp_close(u0);
    wrtc_udp_close(u1);

    if (verbose())
        printf("  proxy 10%%: received=%lld lost=%d (%.2f%%), delay=%llu us, out_of_order=%d\n",
               ct10.received_count, lost_measured, lost_measured / 100.0, (unsigned long long)first_delay, outside_of_order);
    T_ASSERT(r, ct10.received_count == 10000 && ct10.no_space == 0 && corrompidos == 0,
             "received %lld, no_space %lld, corrupted %d", ct10.received_count, ct10.no_space, corrompidos);
    T_ASSERT(r, lost_measured >= 800 && lost_measured <= 1200,
             "10%% loss outside [8%%, 12%%]: %d / 10000 (%.2f%%)", lost_measured, lost_measured / 100.0);
    T_ASSERT(r, copies == 2 && first_delay >= 20000ull, "duplication %d, delay %llu us", copies, (unsigned long long)first_delay);
    T_ASSERT(r, rec_reord == 40 && outside_of_order > 0, "reordering: %d delivered, %d out of order", rec_reord, outside_of_order);
    T_ASSERT(r, !arrived_blocked && ct_blocked.blockedList == 30 && voltou, "block: arrived %d, blocked %lld, came back %d", arrived_blocked, ct_blocked.blockedList, voltou);
}

/* ================================================================== Servidor TURN em UDP real */

typedef struct TurnReal
{
    ServTurn*    turn;
    WrtcUdp*     s_srv;
    WrtcUdp*     s_rel;
    WrtcUdp*     s_wake;
    WrtcAddress end_srv, end_rel, end_wake;
    Thread*      thr;
    xatomic_int  stop;
    xmutex_t     lock;
} TurnReal;

static void turn_drain_outputs(TurnReal* t)
{
    uint8_t buf[1600];
    WrtcAddress dest;
    int to_cli = 0, n;
    while ((n = serv_turn_output(t->turn, &dest, &to_cli, buf, sizeof buf)) > 0)
        wrtc_udp_send(to_cli ? t->s_srv : t->s_rel, buf, (size_t)n, &dest);
}

#ifdef XPLATBASE_WIN
static DWORD WINAPI loop_turn(void* arg)
#else
static void* loop_turn(void* arg)
#endif
{
    TurnReal* t = (TurnReal*)arg;
    WrtcUdp* list[3] = { t->s_srv, t->s_rel, t->s_wake };
    uint8_t ready[3], buf[1600];
    WrtcAddress orig;
    while (!atomic_get_inline(&t->stop))
    {
        int r = wrtc_udp_wait(list, 3, 20, ready);
        if (r <= 0) continue;
        if (ready[2]) while (wrtc_udp_receive(t->s_wake, buf, sizeof buf, &orig, 0) > 0) {}
        if (ready[0])
        {
            int n;
            while ((n = wrtc_udp_receive(t->s_srv, buf, sizeof buf, &orig, 0)) > 0)
            {
                thread_mutex_lock_inline(&t->lock);
                serv_turn_of_client(t->turn, &orig, buf, (size_t)n, wrtc_now_us());
                turn_drain_outputs(t);
                thread_mutex_unlock_inline(&t->lock);
            }
        }
        if (ready[1])
        {
            int n;
            while ((n = wrtc_udp_receive(t->s_rel, buf, sizeof buf, &orig, 0)) > 0)
            {
                thread_mutex_lock_inline(&t->lock);
                serv_turn_of_par(t->turn, &orig, buf, (size_t)n, wrtc_now_us());
                turn_drain_outputs(t);
                thread_mutex_unlock_inline(&t->lock);
            }
        }
    }
#ifdef XPLATBASE_WIN
    return 0;
#else
    return NULL;
#endif
}

static void turn_real_destroy(TurnReal* t)
{
    if (!t) return;
    if (t->thr)
    {
        uint8_t b = 1;
        atomic_set_inline(&t->stop, 1);
        if (t->s_wake) wrtc_udp_send(t->s_wake, &b, 1, &t->end_wake);
        thread_join(&t->thr);
    }
    wrtc_udp_close(t->s_srv);
    wrtc_udp_close(t->s_rel);
    wrtc_udp_close(t->s_wake);
    serv_turn_destroy(t->turn);
    thread_mutex_destroy_inline(&t->lock);
    free(t);
}

static TurnReal* turn_real_create(void)
{
    TurnReal* t = (TurnReal*)calloc(1, sizeof *t);
    if (!t) return NULL;
    thread_mutex_init_inline(&t->lock);
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    int error = 0;
    t->s_srv = wrtc_udp_open(&lo, &error);
    t->s_rel = wrtc_udp_open(&lo, &error);
    t->s_wake = wrtc_udp_open(&lo, &error);
    if (!t->s_srv || !t->s_rel || !t->s_wake ||
        wrtc_udp_local(t->s_srv, &t->end_srv) != WRTC_OK ||
        wrtc_udp_local(t->s_rel, &t->end_rel) != WRTC_OK ||
        wrtc_udp_local(t->s_wake, &t->end_wake) != WRTC_OK)
    {
        turn_real_destroy(t);
        return NULL;
    }
    t->turn = serv_turn_create(&t->end_srv, &t->end_rel, "example.org", "ana", "segredo");
    if (!t->turn) { turn_real_destroy(t); return NULL; }
    int status = 0;
    t->thr = thread_create(loop_turn, t, &status);
    if (!t->thr) { turn_real_destroy(t); return NULL; }
    return t;
}

/* ================================================================== Par de conexoes (3.3) */

typedef struct RxItem
{
    uint8_t* d;
    size_t   n;
    uint32_t ts;
    int      key;
    int      binary;
} RxItem;

typedef struct EnvItem
{
    uint32_t ticks;
    int      idx;
} EnvItem;

typedef struct Par33 Par33;

typedef struct Side33
{
    Par33*       par;
    int          k;
    WrtcConnection* c;
    int          state, has_remote;
    char         cand[64][256];
    int          n_cand;
    RxItem       rx[2][MAX_RX];
    int          nrx[2];
    EnvItem      env[2][MAX_ENV];
    int          nenv[2];
    int          fase_v;
    int          request_key, key_pending;
    int          channel, channel_open, channel_closed;
    RxItem       msg[MAX_MSG];
    int          nmsg, nmsg_env;
} Side33;

struct Par33
{
    WrtcEngine*   m;
    ProxyUdp*    px;                      /* NULL = sem proxy (direto ou TURN) */
    Sample*     v;
    SampleOpus* a;
    Side33       l[2];
    uint8_t      buf_msg[131072];
    char         sdp[SDP_CAP];
    char         sdp_px[SDP_CAP];
};

static const size_t TAM_MSG33[] = { 0, 1, 7, 100, 1100, 1300, 4096, 16384, 65536, 131072 };
#define N_TAM33 (sizeof TAM_MSG33 / sizeof TAM_MSG33[0])

static size_t generate_msg33(uint8_t* buf, int k, int j, int* binary)
{
    size_t n = TAM_MSG33[j % (int)N_TAM33];
    *binary = j & 1;
    for (size_t i = 0; i < n; i++)
        buf[i] = *binary ? (uint8_t)(k * 31 + j * 7 + (int)i * 13) : (uint8_t)('a' + (k * 7 + j + (int)i) % 26);
    return n;
}

static void keep_item(RxItem* x, const uint8_t* d, size_t n, uint32_t ts, int key, int binary)
{
    x->d = n ? (uint8_t*)malloc(n) : NULL;
    if (x->d) memcpy(x->d, d, n);
    x->n = x->d || !n ? n : 0;
    x->ts = ts;
    x->key = key;
    x->binary = binary;
}

static void cb33(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    Side33* l = (Side33*)user;
    (void)c;
    switch (e->type)
    {
        case WRTC_CONNECTION_EV_STATE:
            l->state = e->state;
            break;
        case WRTC_CONNECTION_EV_CANDIDATE:
            if (l->n_cand < 64) snprintf(l->cand[l->n_cand++], sizeof l->cand[0], "%s", e->text);
            break;
        case WRTC_CONNECTION_EV_END_OF_CANDIDATES:
            if (l->n_cand < 64) l->cand[l->n_cand++][0] = '\0';
            break;
        case WRTC_CONNECTION_EV_FRAME:
            if ((e->track == V || e->track == A) && l->nrx[e->track] < MAX_RX)
                keep_item(&l->rx[e->track][l->nrx[e->track]++], e->data, e->n, e->ts, e->key, 0);
            break;
        case WRTC_CONNECTION_EV_REQUEST_KEYFRAME:
            l->request_key++;
            l->key_pending = 1;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_OPEN:
            if (e->fresh) l->channel = e->channel;
            l->channel_open = 1;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_CLOSED:
            l->channel_closed++;
            break;
        case WRTC_CONNECTION_EV_CHANNEL_MESSAGE:
            if (l->nmsg < MAX_MSG) keep_item(&l->msg[l->nmsg++], e->data, e->n, 0, 0, e->binary);
            break;
        default: break;
    }
}

static void passes_candidates33(Par33* p)
{
    char rewr[512];
    for (int k = 0; k < 2; k++)
    {
        Side33* l = &p->l[k];
        Side33* o = &p->l[1 - k];
        if (!o->has_remote || !o->c) continue;
        for (int i = 0; i < l->n_cand; i++)
        {
            if (p->px)
            {
                int m = proxy_udp_rewrite_candidate(p->px, k, l->cand[i], rewr, sizeof rewr);
                if (m > 0) wrtc_connection_remote_candidate(o->c, rewr);
            }
            else wrtc_connection_remote_candidate(o->c, l->cand[i]);
        }
        l->n_cand = 0;
    }
}

typedef int (*Cond33)(Par33* p);

static int run33(Par33* p, Cond33 cond, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        if (cond && cond(p)) return 1;
        wrtc_engine_events(p->m, 2);
        passes_candidates33(p);
    }
    return cond ? cond(p) : 1;
}

static int both_connected33(Par33* p)
{
    return wrtc_connection_state(p->l[0].c) == WRTC_CONNECTION_CONNECTED &&
           wrtc_connection_state(p->l[1].c) == WRTC_CONNECTION_CONNECTED &&
           p->l[0].state == WRTC_CONNECTION_CONNECTED &&
           p->l[1].state == WRTC_CONNECTION_CONNECTED;
}

static int both_channels33(Par33* p)
{
    return p->l[0].channel_open && p->l[1].channel_open;
}

static int all_msgs33(Par33* p)
{
    return p->l[1].nmsg >= p->l[0].nmsg_env && p->l[0].nmsg >= p->l[1].nmsg_env;
}

static int all_entregue33(Par33* p)
{
    return all_msgs33(p) &&
           p->l[1].nrx[V] >= p->l[0].nenv[V] && p->l[0].nrx[V] >= p->l[1].nenv[V] &&
           p->l[1].nrx[A] >= p->l[0].nenv[A] && p->l[0].nrx[A] >= p->l[1].nenv[A];
}

static void par33_free_rx(Par33* p)
{
    for (int k = 0; k < 2; k++)
    {
        Side33* l = &p->l[k];
        for (int t = 0; t < 2; t++) { for (int i = 0; i < l->nrx[t]; i++) free(l->rx[t][i].d); l->nrx[t] = 0; l->nenv[t] = 0; }
        for (int i = 0; i < l->nmsg; i++) free(l->msg[i].d);
        l->nmsg = 0;
        l->nmsg_env = 0;
    }
}

static void par33_destroy(Par33* p)
{
    if (!p) return;
    for (int k = 0; k < 2; k++) if (p->l[k].c) { wrtc_connection_close(p->l[k].c); p->l[k].c = NULL; }
    wrtc_engine_destroy(p->m);
    par33_free_rx(p);
    sample_free(p->v);
    sample_opus_free(p->a);
    free(p);
}

/* Ajuste da configuracao das duas conexoes (6.8: prazos de radio); NULL = padrao. */
static void (*g_adjust33)(WrtcConnectionConfig* c);

static Par33* par33_create(ProxyUdp* px, const WrtcIceServer* srv0, int only_relay0)
{
    Par33* p = (Par33*)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->px = px;
    p->v = sample_read(WRTC_FMT_H264);
    p->a = sample_opus_read();
    p->m = wrtc_engine_create(NULL);
    if (!p->v || !p->a || !p->m) { par33_destroy(p); return NULL; }

    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    WrtcFormat h264 = WRTC_FMT_H264, opus = WRTC_FMT_OPUS;
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, "flow", "video" };
    WrtcTrackConfig ta = { WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &opus, 1, "flow", "audio" };

    for (int k = 0; k < 2; k++)
    {
        WrtcConnectionConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.callback = cb33;
        cfg.user = &p->l[k];
        cfg.locais = &lo;
        cfg.n_locais = 1;
        cfg.rate_initial = 6000000u;      /* folga para video + RTX + audio em tempo real */
        cfg.keyframe_on_request = 1;         /* chave_pendente: o proximo quadro sai chave */
        if (g_adjust33) g_adjust33(&cfg);
        if (k == 0 && srv0)
        {
            cfg.servers = srv0;
            cfg.n_servers = 1;
            cfg.so_relay = only_relay0;
        }
        p->l[k].par = p;
        p->l[k].k = k;
        p->l[k].channel = -1;
        p->l[k].c = wrtc_connection_create(p->m, &cfg);
        if (!p->l[k].c ||
            wrtc_connection_track(p->l[k].c, &tv) != V ||
            wrtc_connection_track(p->l[k].c, &ta) != A ||
            wrtc_connection_data(p->l[k].c) != WRTC_OK)
        {
            par33_destroy(p);
            return NULL;
        }
    }
    return p;
}

static int negotiates33_of(Par33* p, int quem)
{
    int other = 1 - quem;
    p->l[0].has_remote = p->l[1].has_remote = 0;
    int n = wrtc_connection_offer(p->l[quem].c, p->sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    const char* sdp_of = p->sdp;
    size_t tam_of = (size_t)n - 1;
    if (p->px)
    {
        int m = proxy_udp_rewrite_sdp(p->px, quem, p->sdp, p->sdp_px, SDP_CAP);
        if (m <= 0) return m ? m : WRTC_ERROR;
        sdp_of = p->sdp_px;
        tam_of = (size_t)m - 1;
    }
    int r = wrtc_connection_remote_offer(p->l[other].c, sdp_of, tam_of);
    if (r != WRTC_OK) return r;
    p->l[other].has_remote = 1;

    n = wrtc_connection_answer(p->l[other].c, p->sdp, SDP_CAP);
    if (n <= 0) return n ? n : WRTC_ERROR;
    const char* sdp_ans = p->sdp;
    size_t tam_ans = (size_t)n - 1;
    if (p->px)
    {
        int m = proxy_udp_rewrite_sdp(p->px, other, p->sdp, p->sdp_px, SDP_CAP);
        if (m <= 0) return m ? m : WRTC_ERROR;
        sdp_ans = p->sdp_px;
        tam_ans = (size_t)m - 1;
    }
    r = wrtc_connection_remote_answer(p->l[quem].c, sdp_ans, tam_ans);
    if (r != WRTC_OK) return r;
    p->l[quem].has_remote = 1;
    passes_candidates33(p);
    return WRTC_OK;
}

static int connect33(Par33* p, int timeout_ms)
{
    if (negotiates33_of(p, 0) != WRTC_OK || !run33(p, both_connected33, timeout_ms)) return 0;
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.label = "data";
    p->l[0].channel = wrtc_connection_channel(p->l[0].c, &cc);
    return p->l[0].channel >= 0 && run33(p, both_channels33, timeout_ms);
}

static void send_video33(Par33* p, int k, uint64_t capture_us, int force_key)
{
    Side33* l = &p->l[k];
    if (l->nenv[V] >= MAX_ENV) return;
    if (force_key || l->key_pending || l->nenv[V] == 0)
    {
        l->fase_v = l->nenv[V];
        l->key_pending = 0;
    }
    int idx = (l->nenv[V] - l->fase_v) % p->v->nq;
    if (wrtc_connection_send_frame(l->c, V, p->v->q[idx], p->v->tq[idx], 0, capture_us) == WRTC_OK)
    {
        EnvItem* ev = &l->env[V][l->nenv[V]++];
        ev->ticks = wrtc_us_to_ticks(capture_us, 90000);
        ev->idx = idx;
    }
}

static void send_audio33(Par33* p, int k, uint64_t capture_us)
{
    Side33* l = &p->l[k];
    if (l->nenv[A] >= MAX_ENV) return;
    int idx = l->nenv[A] % p->a->np;
    if (wrtc_connection_send_frame(l->c, A, p->a->p[idx], p->a->tp[idx], 0, capture_us) == WRTC_OK)
    {
        EnvItem* ev = &l->env[A][l->nenv[A]++];
        ev->ticks = wrtc_us_to_ticks(capture_us, 48000);
        ev->idx = idx;
    }
}

static void send_msg33(Par33* p, int k, size_t max_bytes)
{
    Side33* l = &p->l[k];
    if (l->nmsg_env >= MAX_MSG || l->channel < 0) return;
    int bin = 0;
    size_t n = generate_msg33(p->buf_msg, k, l->nmsg_env, &bin);
    if (max_bytes && n > max_bytes) n = max_bytes;
    if (wrtc_connection_channel_send(l->c, (uint16_t)l->channel, bin, p->buf_msg, n) == WRTC_OK) l->nmsg_env++;
}

static void transmits33(Par33* p, int ms, int max_msgs, size_t max_msg_bytes, int start_with_key)
{
    uint64_t now = wrtc_now_us(), end = now + (uint64_t)ms * 1000u;
    uint64_t pv = now, pa = now, pm = now;
    int first_v[2] = { start_with_key, start_with_key };
    int msgs_rodada[2] = { 0, 0 };
    while (now < end)
    {
        for (int k = 0; k < 2; k++)
        {
            if (wrtc_connection_state(p->l[k].c) != WRTC_CONNECTION_CONNECTED) continue;
            if (now >= pv) { send_video33(p, k, pv, first_v[k]); first_v[k] = 0; }
            if (now >= pa) send_audio33(p, k, pa);
            if (now >= pm && (!max_msgs || msgs_rodada[k] < max_msgs)) { send_msg33(p, k, max_msg_bytes); msgs_rodada[k]++; }
        }
        if (now >= pv) pv += VIDEO_US;
        if (now >= pa) pa += AUDIO_US;
        if (now >= pm) pm += 80000u;
        wrtc_engine_events(p->m, 2);
        passes_candidates33(p);
        now = wrtc_now_us();
    }
}

typedef struct Verif33
{
    int video_ok;
    int audio_ok;
    int msg_ok;
    int n_video, n_audio, n_msg;
    char reason[192];
} Verif33;

/* Confere que todo quadro de video entregue bate com o quadro exato enviado naquele instante RTP,
 * em ordem estritamente crescente, e que qualquer lacuna so retoma em quadro-chave (chave == 1). */
static int check_video_seq(const Par33* p, int k, char* reason, size_t cap_m)
{
    const Side33* env = &p->l[k];
    const Side33* rec = &p->l[1 - k];
    if (rec->nrx[V] <= 0) { snprintf(reason, cap_m, "side %d: 0 video frames delivered", 1 - k); return 0; }
    char m[96] = "", best[192] = "";
    int best_r = -1;
    for (int j0 = 0; j0 < env->nenv[V]; j0++)
    {
        int idx0 = env->env[V][j0].idx;
        if (!same_frame(WRTC_FMT_H264, p->v->q[idx0], p->v->tq[idx0], rec->rx[V][0].d, rec->rx[V][0].n, m, sizeof m)) continue;
        if (!rec->rx[V][0].key) continue;
        uint32_t ts_ini = rec->rx[V][0].ts - env->env[V][j0].ticks;
        int prev_j = j0, ok = 1;
        for (int r = 1; r < rec->nrx[V]; r++)
        {
            if ((int32_t)(rec->rx[V][r].ts - rec->rx[V][r - 1].ts) <= 0)
            {
                if (r > best_r) { best_r = r; snprintf(best, sizeof best, "video ts did not grow at index %d", r); }
                ok = 0;
                break;
            }
            int found = -1;
            for (int j = prev_j + 1; j < env->nenv[V]; j++)
                if ((uint32_t)(ts_ini + env->env[V][j].ticks) == rec->rx[V][r].ts) { found = j; break; }
            if (found < 0)
            {
                if (r > best_r) { best_r = r; snprintf(best, sizeof best, "ts without a matching send at index %d", r); }
                ok = 0;
                break;
            }
            if (found > prev_j + 1 && !rec->rx[V][r].key)
            {
                if (r > best_r) { best_r = r; snprintf(best, sizeof best, "gap %d->%d resumed without a keyframe", prev_j, found); }
                ok = 0;
                break;
            }
            int idx = env->env[V][found].idx;
            if (!same_frame(WRTC_FMT_H264, p->v->q[idx], p->v->tq[idx], rec->rx[V][r].d, rec->rx[V][r].n, m, sizeof m))
            {
                if (r > best_r) { best_r = r; snprintf(best, sizeof best, "frame %d (sent %d) corrupted: %s", r, found, m); }
                ok = 0;
                break;
            }
            prev_j = found;
        }
        if (ok) return 1;
    }
    snprintf(reason, cap_m, "%s", best[0] ? best : m);
    return 0;
}

static int check_audio_seq(const Par33* p, int k, char* reason, size_t cap_m)
{
    const Side33* env = &p->l[k];
    const Side33* rec = &p->l[1 - k];
    if (rec->nrx[A] <= 0) { snprintf(reason, cap_m, "side %d: 0 Opus packets delivered", 1 - k); return 0; }
    for (int j0 = 0; j0 < env->nenv[A]; j0++)
    {
        int idx0 = env->env[A][j0].idx;
        if (rec->rx[A][0].n != p->a->tp[idx0] || memcmp(rec->rx[A][0].d, p->a->p[idx0], p->a->tp[idx0]) != 0) continue;
        uint32_t ts_ini = rec->rx[A][0].ts - env->env[A][j0].ticks;
        int prev_j = j0, ok = 1;
        for (int r = 1; r < rec->nrx[A] && ok; r++)
        {
            if ((int32_t)(rec->rx[A][r].ts - rec->rx[A][r - 1].ts) <= 0) { ok = 0; break; }
            int found = -1;
            for (int j = prev_j + 1; j < env->nenv[A]; j++)
                if ((uint32_t)(ts_ini + env->env[A][j].ticks) == rec->rx[A][r].ts) { found = j; break; }
            if (found < 0) { ok = 0; break; }
            int idx = env->env[A][found].idx;
            if (rec->rx[A][r].n != p->a->tp[idx] || memcmp(rec->rx[A][r].d, p->a->p[idx], p->a->tp[idx]) != 0) { ok = 0; break; }
            prev_j = found;
        }
        if (ok) return 1;
    }
    snprintf(reason, cap_m, "side %d: Opus audio corrupted or out of order", 1 - k);
    return 0;
}

static void evaluates_side33(Par33* p, int k, size_t max_msg_bytes, Verif33* v)
{
    const Side33* env = &p->l[k];
    const Side33* rec = &p->l[1 - k];
    memset(v, 0, sizeof *v);
    v->n_video = rec->nrx[V];
    v->n_audio = rec->nrx[A];
    v->n_msg = rec->nmsg;
    v->video_ok = check_video_seq(p, k, v->reason, sizeof v->reason);
    v->audio_ok = check_audio_seq(p, k, v->reason, sizeof v->reason);
    int msgs_equal = 0;
    for (int j = 0; j < rec->nmsg && j < env->nmsg_env; j++)
    {
        int bin = 0;
        size_t n = generate_msg33(p->buf_msg, k, j, &bin);
        if (max_msg_bytes && n > max_msg_bytes) n = max_msg_bytes;
        if (rec->msg[j].binary == bin && rec->msg[j].n == n && (!n || memcmp(rec->msg[j].d, p->buf_msg, n) == 0))
            msgs_equal++;
        else if (!v->reason[0]) snprintf(v->reason, sizeof v->reason, "msg %d differs (size %zu vs %zu)", j, rec->msg[j].n, n);
    }
    v->msg_ok = rec->nmsg == env->nmsg_env && msgs_equal == env->nmsg_env && env->nmsg_env > 0;
}

/* ================================================================== 3.3 Rede ruim (1%, 5%, 10%) */

static void caso_network_bad(TestResult* r, uint32_t loss_pm, uint32_t delay_us, uint32_t variation_us, uint32_t reorder_pm, int erase_ms, int min_video)
{
    t_start(r);
    ProxyUdp* px = proxy_udp_create(20260303u + loss_pm);
    ProxyUdpLink cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.loss_pm = loss_pm;
    cfg.dup_pm = 10;
    cfg.delay_us = delay_us;
    cfg.variation_us = variation_us;
    cfg.reorder_pm = reorder_pm;
    cfg.reorder_us = 12000;
    proxy_udp_both(px, &cfg);

    Par33* p = par33_create(px, NULL, 0);
    if (!px || !p)
    {
        par33_destroy(p);
        proxy_udp_destroy(px);
        T_ASSERT(r, 0, "create pair/proxy");
    }

    int con = connect33(p, 15000);
    if (con)
    {
        if (erase_ms > 0)
        {
            /* Rajada de perda total no meio: o NACK desiste dos pacotes perdidos no apaga_ms,
             * o receptor retem os quadros P seguintes, pede PLI e retoma no novo quadro-chave. */
            transmits33(p, 1100, 6, 65536, 1);
            proxy_udp_block(px, 1);
            transmits33(p, erase_ms, 2, 65536, 0);
            proxy_udp_block(px, 0);
            transmits33(p, 1700, 8, 65536, 0);
        }
        else transmits33(p, 3000, 16, 65536, 1);
        /* Se o receptor pediu quadro-chave no fim da rajada, envia mais alguns quadros para fechar limpo. */
        for (int extra = 0; extra < 6; extra++)
        {
            run33(p, NULL, 80);
            uint64_t ag = wrtc_now_us();
            for (int k = 0; k < 2; k++) if (p->l[k].key_pending) send_video33(p, k, ag, 1);
            if (all_msgs33(p) && !p->l[0].key_pending && !p->l[1].key_pending && extra >= 2) break;
        }
        run33(p, all_msgs33, 12000);
        run33(p, NULL, 300);
    }

    WrtcConnectionStats sa, sb;
    memset(&sa, 0, sizeof sa);
    memset(&sb, 0, sizeof sb);
    wrtc_connection_stats(p->l[0].c, &sa);
    wrtc_connection_stats(p->l[1].c, &sb);
    ProxyUdpCounters c0, c1;
    proxy_udp_counters(px, 0, &c0);
    proxy_udp_counters(px, 1, &c1);

    Verif33 va, vb;
    evaluates_side33(p, 0, 65536, &va);
    evaluates_side33(p, 1, 65536, &vb);
    long long resends = sa.tracks[V].resends + sb.tracks[V].resends;
    long long nacks = sa.tracks[V].nacks_sent + sb.tracks[V].nacks_sent;
    long long plis = sa.tracks[V].plis_sent + sb.tracks[V].plis_sent;
    long long lost_px = c0.lost_count + c1.lost_count;
    long long failures_srtp = sa.failures_srtp + sb.failures_srtp;
    int follow = p->l[0].state == WRTC_CONNECTION_CONNECTED && p->l[1].state == WRTC_CONNECTION_CONNECTED;

    if (verbose())
        printf("  loss %.1f%%: proxy lost=%lld, video=%d/%d+%d/%d (retransmits=%lld nacks=%lld plis=%lld), audio=%d+%d, msgs=%d+%d\n",
               loss_pm / 10.0, lost_px, va.n_video, p->l[0].nenv[V], vb.n_video, p->l[1].nenv[V],
               resends, nacks, plis, va.n_audio, vb.n_audio, va.n_msg, vb.n_msg);

    par33_destroy(p);
    proxy_udp_destroy(px);

    T_ASSERT(r, con && follow, "connect and keep the session with %.1f%% loss (con=%d still=%d)", loss_pm / 10.0, con, follow);
    T_ASSERT(r, lost_px > 0 && (resends > 0 || plis > 0), "real loss at the proxy (%lld) and NACK/RTX (%lld) or PLI (%lld) recovery", lost_px, resends, plis);
    T_ASSERT(r, va.video_ok && vb.video_ok && va.n_video >= min_video && vb.n_video >= min_video,
             "video intact without corruption: A->B ok=%d (%d) B->A ok=%d (%d) [%s%s]",
             va.video_ok, va.n_video, vb.video_ok, vb.n_video, va.reason, vb.reason);
    T_ASSERT(r, va.audio_ok && vb.audio_ok && va.n_audio >= 80 && vb.n_audio >= 80,
             "Opus audio intact: A->B ok=%d (%d) B->A ok=%d (%d)", va.audio_ok, va.n_audio, vb.audio_ok, vb.n_audio);
    T_ASSERT(r, va.msg_ok && vb.msg_ok, "100%% of the DataChannel messages identical and in order: %d and %d (%s%s)", va.n_msg, vb.n_msg, va.reason, vb.reason);
    T_ASSERT(r, failures_srtp == 0, "SRTP failures: %lld", failures_srtp);
}

void test_integration_loss_1(TestResult* r)  { caso_network_bad(r, 10,  15000, 5000,  10, 0,   75); }
void test_integration_loss_5(TestResult* r)  { caso_network_bad(r, 50,  20000, 10000, 20, 0,   60); }
void test_integration_loss_10(TestResult* r) { caso_network_bad(r, 100, 25000, 15000, 30, 480, 45); }

/* ================================================================== 3.3 Relay TURN */

void test_integration_relay_turn(TestResult* r)
{
    /* Sessao completa forcada por relay TURN (so_relay = 1 em A, servidor TURN em thread UDP real):
     * ICE, DTLS, SRTP (H.264 + Opus) e SCTP/DataChannel (ate 128 KB) passam pelo relay, e fechar
     * libera a alocacao (LIFETIME=0). */
    t_start(r);
    TurnReal* tr = turn_real_create();
    T_ASSERT(r, tr != NULL, "UDP TURN server");
    WrtcIceServer srv = { tr->end_srv, "ana", "segredo" };
    Par33* p = par33_create(NULL, &srv, 1);
    if (!p) { turn_real_destroy(tr); T_ASSERT(r, 0, "par"); }

    int con = connect33(p, 10000);
    if (con)
    {
        transmits33(p, 1100, 10, 0, 1);
        run33(p, all_entregue33, 8000);
    }

    WrtcConnectionStats sa, sb;
    memset(&sa, 0, sizeof sa);
    memset(&sb, 0, sizeof sb);
    wrtc_connection_stats(p->l[0].c, &sa);
    wrtc_connection_stats(p->l[1].c, &sb);
    Verif33 va, vb;
    evaluates_side33(p, 0, 0, &va);
    evaluates_side33(p, 1, 0, &vb);
    int nenv_v0 = p->l[0].nenv[V], nenv_v1 = p->l[1].nenv[V];
    int nenv_a0 = p->l[0].nenv[A], nenv_a1 = p->l[1].nenv[A];

    /* Fecha A e aguarda a thread do TURN processar o Refresh(LIFETIME=0). */
    wrtc_connection_close(p->l[0].c);
    p->l[0].c = NULL;
    uint64_t lim = wrtc_now_us() + 500000ull;
    int releases = 0, still_allocated = 1;
    while (wrtc_now_us() < lim)
    {
        thread_mutex_lock_inline(&tr->lock);
        releases = serv_turn_counters(tr->turn)->releases;
        still_allocated = serv_turn_allocated(tr->turn, wrtc_now_us());
        thread_mutex_unlock_inline(&tr->lock);
        if (releases >= 1 && !still_allocated) break;
        wrtc_sleep_ms(5);
    }
    thread_mutex_lock_inline(&tr->lock);
    ServTurnCounters tc = *serv_turn_counters(tr->turn);
    thread_mutex_unlock_inline(&tr->lock);
    WrtcAddress end_rel = tr->end_rel;

    par33_destroy(p);
    turn_real_destroy(tr);

    if (verbose())
        printf("  TURN relay: channeldata cli->peer=%d peer->cli=%d, releases=%d\n",
               tc.channeldata_of_client, tc.to_client_channel, tc.releases);
    T_ASSERT(r, con && sa.via_relay && wrtc_address_equal(&sa.local, &end_rel) && wrtc_address_equal(&sb.remote, &end_rel),
             "connected via relay: con=%d via_relay=%d", con, sa.via_relay);
    T_ASSERT(r, tc.allocations == 1 && tc.permissions >= 1 && tc.channels >= 1 && tc.channeldata_of_client > 0 && tc.to_client_channel > 0,
             "TURN counters: alloc=%d perm=%d chan=%d cd_out=%d cd_back=%d",
             tc.allocations, tc.permissions, tc.channels, tc.channeldata_of_client, tc.to_client_channel);
    T_ASSERT(r, va.video_ok && vb.video_ok && va.n_video == nenv_v0 && vb.n_video == nenv_v1 && nenv_v0 >= 25,
             "video through the relay: %d/%d and %d/%d (%s%s)", va.n_video, nenv_v0, vb.n_video, nenv_v1, va.reason, vb.reason);
    T_ASSERT(r, va.audio_ok && vb.audio_ok && va.n_audio == nenv_a0 && vb.n_audio == nenv_a1 && nenv_a0 >= 40,
             "audio through the relay: %d/%d and %d/%d", va.n_audio, nenv_a0, vb.n_audio, nenv_a1);
    T_ASSERT(r, va.msg_ok && vb.msg_ok && sa.failures_srtp == 0 && sb.failures_srtp == 0,
             "DataChannel 0..128 KB and clean SRTP through the relay (%s%s)", va.reason, vb.reason);
    T_ASSERT(r, releases >= 1 && !still_allocated, "TURN allocation released on close: releases=%d allocated=%d", releases, still_allocated);
}

void test_integration_coturn(TestResult* r)
{
    /* Sessao completa (ICE + DTLS + SRTP H.264/Opus + SCTP/DataChannel 128 KB) forcada pelo
     * servidor coturn real em loopback (WRTC_TURN_EXTERNAL). */
    t_start(r);
    WrtcAddress end_srv;
    char user[128], password[128];
    if (!wrtc_test_turn_external(&end_srv, user, sizeof user, password, sizeof password))
        T_SKIP(r, "coturn not configured (WRTC_TURN_EXTERNAL); run_linux.sh starts one on loopback");

    WrtcIceServer srv = { end_srv, user, password };
    Par33* p = par33_create(NULL, &srv, 1);
    T_ASSERT(r, p != NULL, "par");

    int con = connect33(p, 12000);
    if (con)
    {
        transmits33(p, 1100, 10, 0, 1);
        run33(p, all_entregue33, 8000);
    }

    WrtcConnectionStats sa, sb;
    memset(&sa, 0, sizeof sa);
    memset(&sb, 0, sizeof sb);
    wrtc_connection_stats(p->l[0].c, &sa);
    wrtc_connection_stats(p->l[1].c, &sb);
    Verif33 va, vb;
    evaluates_side33(p, 0, 0, &va);
    evaluates_side33(p, 1, 0, &vb);
    int nenv_v0 = p->l[0].nenv[V], nenv_v1 = p->l[1].nenv[V];
    int nenv_a0 = p->l[0].nenv[A], nenv_a1 = p->l[1].nenv[A];

    par33_destroy(p);

    T_ASSERT(r, con && sa.via_relay && wrtc_address_equal(&sb.remote, &sa.local), "coturn via_relay=%d con=%d", sa.via_relay, con);
    T_ASSERT(r, va.video_ok && vb.video_ok && va.n_video == nenv_v0 && vb.n_video == nenv_v1 && nenv_v0 >= 25,
             "video through coturn: %d/%d and %d/%d (%s%s)", va.n_video, nenv_v0, vb.n_video, nenv_v1, va.reason, vb.reason);
    T_ASSERT(r, va.audio_ok && vb.audio_ok && va.n_audio == nenv_a0 && vb.n_audio == nenv_a1,
             "audio through coturn: %d/%d and %d/%d", va.n_audio, nenv_a0, vb.n_audio, nenv_a1);
    T_ASSERT(r, va.msg_ok && vb.msg_ok && sa.failures_srtp == 0 && sb.failures_srtp == 0,
             "DataChannel 0..128 KB through coturn (%s%s)", va.reason, vb.reason);
}

/* ================================================================== 3.3 Troca de rede e reinicio do ICE */

static int wait_new_route33(Par33* p, const WrtcAddress* remote_old, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        wrtc_engine_events(p->m, 2);
        passes_candidates33(p);
        if (both_connected33(p))
        {
            WrtcConnectionStats sa, sb;
            memset(&sa, 0, sizeof sa);
            memset(&sb, 0, sizeof sb);
            wrtc_connection_stats(p->l[0].c, &sa);
            wrtc_connection_stats(p->l[1].c, &sb);
            if (sa.remote.port && sb.remote.port && !wrtc_address_equal(&sa.remote, remote_old)) return 1;
        }
    }
    return 0;
}

void test_integration_switch_network(TestResult* r)
{
    /* Sessao transmitindo pelo Proxy 1 -> rota 1 cortada -> A troca de rede (novo socket UDP) e
     * renegocia pelo Proxy 2 -> continua transmitindo -> rota 2 cortada -> B inicia reinicio do ICE
     * pelo Proxy 3 -> continua transmitindo, sem refazer DTLS, SRTP nem fechar o DataChannel. */
    t_start(r);
    ProxyUdp* px1 = proxy_udp_create(101);
    ProxyUdp* px2 = proxy_udp_create(202);
    ProxyUdp* px3 = proxy_udp_create(303);
    Par33* p = par33_create(px1, NULL, 0);
    if (!px1 || !px2 || !px3 || !p)
    {
        par33_destroy(p);
        proxy_udp_destroy(px1);
        proxy_udp_destroy(px2);
        proxy_udp_destroy(px3);
        T_ASSERT(r, 0, "create pair/proxies");
    }

    WrtcConnectionStats sa0, sb0, sa1, sb1, sa2, sb2;
    memset(&sa0, 0, sizeof sa0); memset(&sb0, 0, sizeof sb0);
    memset(&sa1, 0, sizeof sa1); memset(&sb1, 0, sizeof sb1);
    memset(&sa2, 0, sizeof sa2); memset(&sb2, 0, sizeof sb2);

    /* Fase 1: conecta e transmite pelo Proxy 1. */
    int con1 = connect33(p, 10000);
    if (con1)
    {
        wrtc_connection_stats(p->l[0].c, &sa0);
        wrtc_connection_stats(p->l[1].c, &sb0);
        transmits33(p, 550, 6, 65536, 1);
        run33(p, all_entregue33, 5000);
    }

    /* Fase 2: Proxy 1 morre; A troca de rede (socket novo) e renegocia pelo Proxy 2. */
    proxy_udp_block(px1, 1);
    p->px = px2;
    p->l[0].n_cand = p->l[1].n_cand = 0;
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    int con2 = con1 && wrtc_connection_change_network(p->l[0].c, &lo, 1) == WRTC_OK &&
               negotiates33_of(p, 0) == WRTC_OK && wait_new_route33(p, &sa0.remote, 10000);
    if (con2)
    {
        wrtc_connection_stats(p->l[0].c, &sa1);
        wrtc_connection_stats(p->l[1].c, &sb1);
        transmits33(p, 600, 6, 65536, 1);
        run33(p, all_msgs33, 5000);
        run33(p, NULL, 150);
    }

    /* Fase 3: Proxy 2 morre; B (quem respondeu na 1a troca) inicia reinicio do ICE pelo Proxy 3. */
    proxy_udp_block(px2, 1);
    p->px = px3;
    p->l[0].n_cand = p->l[1].n_cand = 0;
    int con3 = con2 && wrtc_connection_restart_ice(p->l[1].c) == WRTC_OK &&
               negotiates33_of(p, 1) == WRTC_OK && wait_new_route33(p, &sa1.remote, 10000);
    if (con3)
    {
        wrtc_connection_stats(p->l[0].c, &sa2);
        wrtc_connection_stats(p->l[1].c, &sb2);
        transmits33(p, 600, 6, 65536, 1);
        run33(p, all_msgs33, 5000);
        run33(p, NULL, 150);
    }

    Verif33 va, vb;
    evaluates_side33(p, 0, 65536, &va);
    evaluates_side33(p, 1, 65536, &vb);
    ProxyUdpCounters c1, c2, c3;
    proxy_udp_counters(px1, 0, &c1);
    proxy_udp_counters(px2, 0, &c2);
    proxy_udp_counters(px3, 0, &c3);
    int channel_live = p->l[0].channel_closed == 0 && p->l[1].channel_closed == 0;
    long long failures_srtp = sa2.failures_srtp + sb2.failures_srtp;

    if (verbose())
        printf("  network switch: px1=%lld px2=%lld px3=%lld delivered, video=%d+%d, msgs=%d+%d\n",
               c1.deliveredCount, c2.deliveredCount, c3.deliveredCount, va.n_video, vb.n_video, va.n_msg, vb.n_msg);

    par33_destroy(p);
    proxy_udp_destroy(px1);
    proxy_udp_destroy(px2);
    proxy_udp_destroy(px3);

    T_ASSERT(r, con1 && con2 && con3, "connected phases: %d %d %d", con1, con2, con3);
    T_ASSERT(r, sa1.local.port != sa0.local.port && sa2.restarts_ice == 2 && sb2.restarts_ice == 2,
             "new socket on A (%u -> %u) and 2 ICE restarts (%d/%d)",
             sa0.local.port, sa1.local.port, sa2.restarts_ice, sb2.restarts_ice);
    T_ASSERT(r, sa2.dtls_client == sa0.dtls_client && sb2.dtls_client == sb0.dtls_client && channel_live && failures_srtp == 0,
             "DTLS, SRTP and DataChannel kept (dtls %d/%d, channel_alive %d, srtp %lld)",
             sa2.dtls_client, sb2.dtls_client, channel_live, failures_srtp);
    T_ASSERT(r, c1.deliveredCount > 0 && c2.deliveredCount > 0 && c3.deliveredCount > 0,
             "traffic went through the three routes: %lld, %lld, %lld", c1.deliveredCount, c2.deliveredCount, c3.deliveredCount);
    T_ASSERT(r, va.video_ok && vb.video_ok && va.n_video >= 40 && vb.n_video >= 40,
             "video intact on the three routes: %d and %d (%s%s)", va.n_video, vb.n_video, va.reason, vb.reason);
    T_ASSERT(r, va.audio_ok && vb.audio_ok && va.n_audio >= 60 && vb.n_audio >= 60,
             "Opus audio intact on the three routes: %d and %d (%s%s)", va.n_audio, vb.n_audio, va.reason, vb.reason);
    T_ASSERT(r, va.msg_ok && vb.msg_ok && va.n_msg >= 18 && vb.n_msg >= 18,
             "all DataChannel messages of the 3 phases delivered in order: %d and %d (%s%s)",
             va.n_msg, vb.n_msg, va.reason, vb.reason);
}

/* Auditoria 3.3: manter o produtor ativo enquanto a rota muda, incluindo DataChannel. */
static int wait_route_with_production33(Par33* p, const WrtcAddress* old, int ms)
{
    uint64_t now = wrtc_now_us(), end = now + (uint64_t)ms * 1000u;
    uint64_t pv = now, pa = now, pm = now;
    while (now < end)
    {
        for (int k = 0; k < 2; k++)
        {
            if (now >= pv) send_video33(p, k, pv, 0);
            if (now >= pa) send_audio33(p, k, pa);
            if (now >= pm) send_msg33(p, k, 65536);
        }
        if (now >= pv) pv += VIDEO_US;
        if (now >= pa) pa += AUDIO_US;
        if (now >= pm) pm += 80000u;
        wrtc_engine_events(p->m, 2);
        passes_candidates33(p);
        if (both_connected33(p))
        {
            WrtcConnectionStats sa, sb;
            memset(&sa, 0, sizeof sa); memset(&sb, 0, sizeof sb);
            wrtc_connection_stats(p->l[0].c, &sa);
            wrtc_connection_stats(p->l[1].c, &sb);
            if (sa.remote.port && sb.remote.port && !wrtc_address_equal(&sa.remote, old)) return 1;
        }
        now = wrtc_now_us();
    }
    return 0;
}

void test_integration_switch_network_continuous(TestResult* r)
{
    /* Sessao transmitindo pelo Proxy 1 -> rota 1 cortada -> A troca de rede (novo socket UDP) e
     * renegocia pelo Proxy 2 -> continua transmitindo -> rota 2 cortada -> B inicia reinicio do ICE
     * pelo Proxy 3 -> continua transmitindo, sem refazer DTLS, SRTP nem fechar o DataChannel. */
    t_start(r);
    ProxyUdp* px1 = proxy_udp_create(101);
    ProxyUdp* px2 = proxy_udp_create(202);
    ProxyUdp* px3 = proxy_udp_create(303);
    Par33* p = par33_create(px1, NULL, 0);
    if (!px1 || !px2 || !px3 || !p)
    {
        par33_destroy(p);
        proxy_udp_destroy(px1);
        proxy_udp_destroy(px2);
        proxy_udp_destroy(px3);
        T_ASSERT(r, 0, "create pair/proxies");
    }

    WrtcConnectionStats sa0, sb0, sa1, sb1, sa2, sb2;
    memset(&sa0, 0, sizeof sa0); memset(&sb0, 0, sizeof sb0);
    memset(&sa1, 0, sizeof sa1); memset(&sb1, 0, sizeof sb1);
    memset(&sa2, 0, sizeof sa2); memset(&sb2, 0, sizeof sb2);

    /* Fase 1: conecta e transmite pelo Proxy 1. */
    int con1 = connect33(p, 10000);
    if (con1)
    {
        wrtc_connection_stats(p->l[0].c, &sa0);
        wrtc_connection_stats(p->l[1].c, &sb0);
        transmits33(p, 550, 6, 65536, 1);
        run33(p, all_entregue33, 5000);
    }

    /* Fase 2: Proxy 1 morre; A troca de rede (socket novo) e renegocia pelo Proxy 2. */
    proxy_udp_block(px1, 1);
    p->px = px2;
    p->l[0].n_cand = p->l[1].n_cand = 0;
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    int con2 = con1 && wrtc_connection_change_network(p->l[0].c, &lo, 1) == WRTC_OK &&
               negotiates33_of(p, 0) == WRTC_OK && wait_route_with_production33(p, &sa0.remote, 10000);
    if (con2)
    {
        wrtc_connection_stats(p->l[0].c, &sa1);
        wrtc_connection_stats(p->l[1].c, &sb1);
        transmits33(p, 600, 6, 65536, 1);
        run33(p, all_msgs33, 5000);
        run33(p, NULL, 150);
    }

    /* Fase 3: Proxy 2 morre; B (quem respondeu na 1a troca) inicia reinicio do ICE pelo Proxy 3. */
    proxy_udp_block(px2, 1);
    p->px = px3;
    p->l[0].n_cand = p->l[1].n_cand = 0;
    int con3 = con2 && wrtc_connection_restart_ice(p->l[1].c) == WRTC_OK &&
               negotiates33_of(p, 1) == WRTC_OK && wait_route_with_production33(p, &sa1.remote, 10000);
    if (con3)
    {
        wrtc_connection_stats(p->l[0].c, &sa2);
        wrtc_connection_stats(p->l[1].c, &sb2);
        transmits33(p, 600, 6, 65536, 1);
        run33(p, all_msgs33, 5000);
        run33(p, NULL, 150);
    }

    /* Estatisticas depois do trafego final, incluindo falhas na terceira rota. */
    wrtc_connection_stats(p->l[0].c, &sa2);
    wrtc_connection_stats(p->l[1].c, &sb2);
    Verif33 va, vb;
    evaluates_side33(p, 0, 65536, &va);
    evaluates_side33(p, 1, 65536, &vb);
    ProxyUdpCounters c1, c2, c3;
    proxy_udp_counters(px1, 0, &c1);
    proxy_udp_counters(px2, 0, &c2);
    proxy_udp_counters(px3, 0, &c3);
    int channel_live = p->l[0].channel_closed == 0 && p->l[1].channel_closed == 0;
    long long failures_srtp = sa2.failures_srtp + sb2.failures_srtp;

    if (verbose())
        printf("  network switch: px1=%lld px2=%lld px3=%lld delivered, video=%d+%d, msgs=%d+%d\n",
               c1.deliveredCount, c2.deliveredCount, c3.deliveredCount, va.n_video, vb.n_video, va.n_msg, vb.n_msg);

    par33_destroy(p);
    proxy_udp_destroy(px1);
    proxy_udp_destroy(px2);
    proxy_udp_destroy(px3);

    T_ASSERT(r, con1 && con2 && con3, "connected phases: %d %d %d", con1, con2, con3);
    T_ASSERT(r, sa1.local.port != sa0.local.port && sa2.restarts_ice == 2 && sb2.restarts_ice == 2,
             "new socket on A (%u -> %u) and 2 ICE restarts (%d/%d)",
             sa0.local.port, sa1.local.port, sa2.restarts_ice, sb2.restarts_ice);
    T_ASSERT(r, sa2.dtls_client == sa0.dtls_client && sb2.dtls_client == sb0.dtls_client && channel_live && failures_srtp == 0,
             "DTLS, SRTP and DataChannel kept (dtls %d/%d, channel_alive %d, srtp %lld)",
             sa2.dtls_client, sb2.dtls_client, channel_live, failures_srtp);
    T_ASSERT(r, c1.deliveredCount > 0 && c2.deliveredCount > 0 && c3.deliveredCount > 0,
             "traffic went through the three routes: %lld, %lld, %lld", c1.deliveredCount, c2.deliveredCount, c3.deliveredCount);
    T_ASSERT(r, va.video_ok && vb.video_ok && va.n_video >= 40 && vb.n_video >= 40,
             "video intact on the three routes: %d and %d (%s%s)", va.n_video, vb.n_video, va.reason, vb.reason);
    T_ASSERT(r, va.audio_ok && vb.audio_ok && va.n_audio >= 60 && vb.n_audio >= 60,
             "Opus audio intact on the three routes: %d and %d (%s%s)", va.n_audio, vb.n_audio, va.reason, vb.reason);
    T_ASSERT(r, va.msg_ok && vb.msg_ok && va.n_msg >= 18 && vb.n_msg >= 18,
             "all DataChannel messages of the 3 phases delivered in order: %d and %d (%s%s)",
             va.n_msg, vb.n_msg, va.reason, vb.reason);
}

/* ================================================================== radio (6.8): prazos configuraveis */

static void cfg_failure_short(WrtcConnectionConfig* c) { c->ice_consent_ms = 1000; c->ice_disconnected_ms = 2000; c->ice_failure_ms = 3000; }
static void cfg_failure_long(WrtcConnectionConfig* c) { c->ice_consent_ms = 1000; c->ice_disconnected_ms = 2000; c->ice_failure_ms = 20000; }
static void cfg_rto_default(WrtcConnectionConfig* c) { c->ice_consent_ms = 1000; }
static void cfg_radio(WrtcConnectionConfig* c) { wrtc_connection_config_radio(c); }

static int any_failed33(Par33* p) { return p->l[0].state == WRTC_CONNECTION_FAILED || p->l[1].state == WRTC_CONNECTION_FAILED; }
static int msg_arrived33(Par33* p) { return p->l[1].nmsg > 0; }

/* Corte de 'corte_ms' no proxy depois de conectar. 'msg': manda uma mensagem do canal 500 ms depois
 * do comeco do corte e devolve, em *chegou_ms, quanto depois da volta da rede ela chegou. */
static int cut33(void (*adjust)(WrtcConnectionConfig*), int cut_ms, int msg, int* failed, int* voltou, int* arrived_ms)
{
    *failed = *voltou = 0;
    *arrived_ms = -1;
    ProxyUdp* px = proxy_udp_create(68u);
    g_adjust33 = adjust;
    Par33* p = px ? par33_create(px, NULL, 0) : NULL;
    g_adjust33 = NULL;
    int ok = p && connect33(p, 8000);
    if (ok)
    {
        run33(p, NULL, 300);
        proxy_udp_block(px, 1);
        uint64_t t0 = wrtc_now_us();
        if (msg)
        {
            run33(p, NULL, 500);
            static const uint8_t m[] = "during the cut";
            wrtc_connection_channel_send(p->l[0].c, (uint16_t)p->l[0].channel, 1, m, sizeof m);
        }
        while (wrtc_now_us() - t0 < (uint64_t)cut_ms * 1000u)
        {
            run33(p, NULL, 50);
            if (any_failed33(p)) *failed = 1;
        }
        proxy_udp_block(px, 0);
        uint64_t t1 = wrtc_now_us();
        if (msg && run33(p, msg_arrived33, 15000)) *arrived_ms = (int)((wrtc_now_us() - t1) / 1000u);
        *voltou = !*failed && !any_failed33(p) && run33(p, both_connected33, 6000);
        if (any_failed33(p)) *failed = 1;
    }
    par33_destroy(p);
    proxy_udp_destroy(px);
    return ok;
}

void test_integration_radio_deadlines(TestResult* r)
{
    /* os prazos de radio da conexao WebRTC (6.8) mudam o que acontece numa queda: com o ICE
     * falhando em 3 s, um corte de 5 s derruba a conexao (FALHOU); com 20 s, ela volta a
     * CONECTADA. SCTP: mensagem do canal mandada durante um corte de 16 s; com o RTO maximo padrao
     * (60 s) o reenvio dobrado so sai uns 3 s depois da volta; com o de radio (2 s), em menos de
     * 1,5 s */
    int f1, v1, c1, f2, v2, c2, f3, v3, c3, f4, v4, c4;
    t_start(r);
    int ok1 = cut33(cfg_failure_short, 5000, 0, &f1, &v1, &c1);
    int ok2 = cut33(cfg_failure_long, 5000, 0, &f2, &v2, &c2);
    int ok3 = cut33(cfg_rto_default, 16000, 1, &f3, &v3, &c3);
    int ok4 = cut33(cfg_radio, 16000, 1, &f4, &v4, &c4);
    if (verbose()) printf("  5 s cut: failure at 3 s -> failed %d; failure at 20 s -> came back %d. Message in the 7 s cut: default RTO %d ms, radio %d ms after the return\n",
                          f1, v2, c3, c4);
    T_ASSERT(r, ok1 && ok2 && ok3 && ok4, "connections %d %d %d %d", ok1, ok2, ok3, ok4);
    T_ASSERT(r, f1 && !f2 && v2, "ICE: with failure at 3 s the 5 s cut should drop (%d); with 20 s, come back (failed %d, came back %d)", f1, f2, v2);
    T_ASSERT(r, !f3 && v3 && !f4 && v4, "7 s cut: default failed %d came back %d; radio failed %d came back %d", f3, v3, f4, v4);
    T_ASSERT(r, c4 >= 0 && c4 < 1500 && c3 > c4 + 2000, "SCTP: message arrived %d ms after the return with the default RTO and %d ms with the radio one", c3, c4);
}
