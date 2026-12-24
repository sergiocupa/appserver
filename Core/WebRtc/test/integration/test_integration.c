//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Integracao (etapa 3.2): duas conexoes nossas no mesmo processo, por UDP em loopback,
//  com tudo junto -- ICE, DTLS, SRTP, video H.264 da amostra (test/data/media/h264.264), audio
//  Opus real (os pacotes que o Chrome 155 mandou, test/data/rtp/chrome155_vp8_capture.bin) e o
//  canal de dados. Cada quadro, cada pacote de audio e cada mensagem chegam identicos e na ordem;
//  o tempo ate o primeiro quadro e medido; pausar e retomar nao derruba a conexao; encerrar
//  libera tudo (blocos vivos do pool, threads e contadores voltam ao valor inicial).
//
//  Os dois lados mandam no ritmo real: video a 30 quadros/s (a amostra de 30 quadros em volta,
//  quadro-chave no 0 e no 15), audio a cada 20 ms, mensagens de 0 a 128 KB. Os callbacks rodam
//  na thread do teste (a que chama wrtc_engine_events), entao o estado de cada lado e simples.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "run_case.h"
#include "test_samples.h"
#include "connection/wrtc_connection.h"
#include "base/wrtc_time.h"
#include "connection/wrtc_connection_diag.h"
#ifdef _WIN32
#include "mem_leak_watch.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SDP_CAP   (64 * 1024)
#define MAX_RX    1024
#define MAX_MSG   256
#define VIDEO_US  33333u                  /* 30 quadros/s */
#define AUDIO_US  20000u                  /* Opus: 20 ms por pacote */
#define V         0                       /* indice da trilha de video nos dois lados */
#define A         1                       /* indice da trilha de audio */
#define F_VIDEO   1
#define F_AUDIO   2
#define F_MSG     4

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== os dois lados */

typedef struct Rx { uint8_t* d; size_t n; int key, binary; uint32_t ts; } Rx;
typedef struct Par Par;

typedef struct Side
{
    Par*         par;
    int          k;
    WrtcConnection* c;
    int          state, is_connected, has_remote, left;     /* saiu: estados depois de CONECTADA */
    char         cand[32][256];
    int          n_cand;
    uint64_t     t_connected, t_rx1[2];                    /* primeiro quadro recebido de cada trilha */
    Rx           rx[2][MAX_RX];
    int          nrx[2];
    int          request_key, tracks_new;
    int          channel, channel_open, channel_closed;
    Rx           msg[MAX_MSG];
    int          nmsg;
} Side;

struct Par
{
    WrtcEngine* m;
    Side       l[2];
    int        long_buf, long_errors;
    Sample*   long_video;
    SampleOpus* long_audio;
};

static void store(Rx* x, const uint8_t* d, size_t n, int key, int binary)
{
    x->d = n ? (uint8_t*)malloc(n) : NULL;
    if (x->d) memcpy(x->d, d, n);
    x->n = x->d || !n ? n : 0;
    x->key = key;
    x->binary = binary;
}

static void cb(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    Side* l = (Side*)user;
    Side* o = &l->par->l[1 - l->k];
    (void)c;
    switch (e->type)
    {
        case WRTC_CONNECTION_EV_STATE:
            l->state = e->state;
            if (e->state == WRTC_CONNECTION_CONNECTED) { if (!l->is_connected) l->t_connected = wrtc_now_us(); l->is_connected = 1; }
            else if (l->is_connected) l->left++;
            break;
        case WRTC_CONNECTION_EV_CANDIDATE:
            if (o->c && o->has_remote) wrtc_connection_remote_candidate(o->c, e->text);
            else if (l->n_cand < 32) snprintf(l->cand[l->n_cand++], sizeof l->cand[0], "%s", e->text);
            break;
        case WRTC_CONNECTION_EV_TRACK: l->tracks_new++; break;
        case WRTC_CONNECTION_EV_FRAME:
            if (e->track == V || e->track == A)
            {
                if (!l->nrx[e->track]) l->t_rx1[e->track] = wrtc_now_us();
                if (l->par->long_buf)
                {
                    int i = l->nrx[e->track]++;
                    if (e->track == V)
                    {
                        Sample* v = l->par->long_video;
                        char reason[96] = "";
                        int j = i % v->nq;
                        if (!same_frame(WRTC_FMT_H264, v->q[j], v->tq[j], e->data, e->n, reason, sizeof reason))
                            l->par->long_errors++;
                    }
                    else
                    {
                        SampleOpus* a = l->par->long_audio;
                        int j = i % a->np;
                        if (a->tp[j] != e->n || memcmp(a->p[j], e->data, e->n))
                            l->par->long_errors++;
                    }
                    break;
                }
                if (l->nrx[e->track] < MAX_RX)
                {
                    store(&l->rx[e->track][l->nrx[e->track]], e->data, e->n, e->key, 0);
                    l->rx[e->track][l->nrx[e->track]++].ts = e->ts;
                }
            }
            break;
        case WRTC_CONNECTION_EV_REQUEST_KEYFRAME: l->request_key++; break;
        case WRTC_CONNECTION_EV_CHANNEL_OPEN: l->channel = e->channel; l->channel_open++; break;
        case WRTC_CONNECTION_EV_CHANNEL_CLOSED: l->channel_closed++; break;
        case WRTC_CONNECTION_EV_CHANNEL_MESSAGE:
            if (l->par->long_buf)
            {
                uint8_t expected[32];
                int j = l->nmsg++;
                for (int i = 0; i < 32; i++) expected[i] = (uint8_t)((1 - l->k) * 53 + j * 7 + i);
                if (e->n != sizeof expected || !e->binary || memcmp(expected, e->data, sizeof expected))
                    l->par->long_errors++;
                break;
            }
            if (l->nmsg < MAX_MSG) store(&l->msg[l->nmsg++], e->data, e->n, 0, e->binary);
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
        if (!o->has_remote || !o->c) continue;
        for (int i = 0; i < l->n_cand; i++) wrtc_connection_remote_candidate(o->c, l->cand[i]);
        l->n_cand = 0;
    }
}

/* Atende os eventos por ate 'ms', ou ate 'cond' valer. */
typedef int (*Cond)(Par* p);
static int run(Par* p, Cond cond, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        if (cond && cond(p)) return 1;
        wrtc_engine_events(p->m, 2);
        passes_candidates(p);
    }
    return cond ? cond(p) : 1;
}

static int connectedCount(Par* p) { return p->l[0].is_connected && p->l[1].is_connected; }
static int channels_open(Par* p) { return p->l[0].channel_open && p->l[1].channel_open; }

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
    p->l[k].channel = -1;
    p->l[k].c = wrtc_connection_create(p->m, &cfg);
    return p->l[k].c;
}

static void free_rx(Par* p)
{
    if (p->long_buf)
    {
        for (int k = 0; k < 2; k++)
        {
            p->l[k].nrx[V] = p->l[k].nrx[A] = 0;
            p->l[k].nmsg = 0;
        }
        return; /* no modo longo o callback confere sem guardar copias */
    }
    for (int k = 0; k < 2; k++)
    {
        Side* l = &p->l[k];
        for (int t = 0; t < 2; t++) { for (int i = 0; i < l->nrx[t]; i++) free(l->rx[t][i].d); l->nrx[t] = 0; }
        for (int i = 0; i < l->nmsg; i++) free(l->msg[i].d);
        l->nmsg = 0;
    }
}

static void par_destroy(Par* p)
{
    if (!p) return;
    for (int k = 0; k < 2; k++) if (p->l[k].c) wrtc_connection_close(p->l[k].c);
    wrtc_engine_destroy(p->m);
    free_rx(p);
    free(p);
}

/* Motor, duas conexoes, video H.264 e audio Opus nos dois sentidos e a secao de dados. */
static Par* par_create(void)
{
    Par* p = (Par*)calloc(1, sizeof *p);
    if (!p) return NULL;
    p->m = wrtc_engine_create(NULL);
    if (!p->m || !is_new(p, 0) || !is_new(p, 1)) { par_destroy(p); return NULL; }
    WrtcFormat h264 = WRTC_FMT_H264, opus = WRTC_FMT_OPUS;
    WrtcTrackConfig tv = { WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, "flow", "video" };
    WrtcTrackConfig ta = { WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &opus, 1, "flow", "audio" };
    for (int k = 0; k < 2; k++)
        if (wrtc_connection_track(p->l[k].c, &tv) != V || wrtc_connection_track(p->l[k].c, &ta) != A || wrtc_connection_data(p->l[k].c) != WRTC_OK)
        {
            par_destroy(p);
            return NULL;
        }
    return p;
}

/* A oferece, B responde (o SDP em texto, como na signaling). */
static int negotiates(Par* p)
{
    static char sdp[SDP_CAP];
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

/* Negocia, conecta e abre o canal de dados (A abre; B o ve como novo). */
static int connect_to(Par* p, int channel)
{
    if (negotiates(p) != WRTC_OK || !run(p, connectedCount, 10000)) return 0;
    if (!channel) return 1;
    WrtcDcChannelConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.label = "data";
    p->l[0].channel = wrtc_connection_channel(p->l[0].c, &cc);
    return p->l[0].channel >= 0 && run(p, channels_open, 5000);
}

/* ================================================================== o que cada lado manda */

typedef struct Send
{
    Par*         p;
    Sample*     v;
    SampleOpus* a;
    int          nv[2], na[2], nm[2];     /* quantos video/audio/mensagens cada lado ja mandou */
    int          refusals;                 /* envios que a API recusou */
} Send;

static const size_t TAM_MSG[] = { 0, 1, 7, 100, 1100, 1300, 4096, 16384, 65536, 131072 };
#define N_TAM (sizeof TAM_MSG / sizeof TAM_MSG[0])
static uint8_t g_msg[131072];

/* Mensagem j do lado k: tamanho em volta de TAM_MSG, texto (j par) ou binario (j impar). */
static size_t msg_generate(int k, int j, int* binary)
{
    size_t n = TAM_MSG[j % (int)N_TAM];
    *binary = j & 1;
    for (size_t i = 0; i < n; i++)
        g_msg[i] = *binary ? (uint8_t)(k * 31 + j * 7 + (int)i * 13) : (uint8_t)('a' + (k * 7 + j + (int)i) % 26);
    return n;
}

static void send_video(Send* x, int k, uint64_t capture)
{
    int i = x->nv[k] % x->v->nq;
    if (wrtc_connection_send_frame(x->p->l[k].c, V, x->v->q[i], x->v->tq[i], 0, capture) == WRTC_OK) x->nv[k]++;
    else x->refusals++;
}

static void send_audio(Send* x, int k, uint64_t capture)
{
    int i = x->na[k] % x->a->np;
    if (wrtc_connection_send_frame(x->p->l[k].c, A, x->a->p[i], x->a->tp[i], 0, capture) == WRTC_OK) x->na[k]++;
    else x->refusals++;
}

static void send_message(Send* x, int k)
{
    int bin;
    size_t n = msg_generate(k, x->nm[k], &bin);
    if (wrtc_connection_channel_send(x->p->l[k].c, (uint16_t)x->p->l[k].channel, bin, g_msg, n) == WRTC_OK) x->nm[k]++;
    else x->refusals++;
}

/* Manda no ritmo real por 'ms' (o que 'flags' pedir, dos lados em 'lados': bit k = lado k);
 * video ate 'video_ate' quadros por lado (0 = sem limite); mensagem a cada 100 ms. */
static void transmits(Send* x, int ms, int flags, int lados, int video_ate)
{
    uint64_t now = wrtc_now_us(), end = now + (uint64_t)ms * 1000u, pv = now, pa = now, pm = now;
    while (now < end)
    {
        for (int k = 0; k < 2; k++)
        {
            if (!(lados & (1 << k))) continue;
            if ((flags & F_VIDEO) && now >= pv && (!video_ate || x->nv[k] < video_ate)) send_video(x, k, pv);
            if ((flags & F_AUDIO) && now >= pa) send_audio(x, k, pa);
            if ((flags & F_MSG) && now >= pm && x->p->l[k].channel >= 0) send_message(x, k);
        }
        if (now >= pv) pv += VIDEO_US;
        if (now >= pa) pa += AUDIO_US;
        if (now >= pm) pm += 100000u;
        wrtc_engine_events(x->p->m, 1);
        passes_candidates(x->p);
        now = wrtc_now_us();
    }
}

static Send* g_send;
static int all_arrived(Par* p)
{
    for (int k = 0; k < 2; k++)
    {
        const Side* o = &p->l[1 - k];
        if (o->nrx[V] < g_send->nv[k] || o->nrx[A] < g_send->na[k] || o->nmsg < g_send->nm[k]) return 0;
    }
    return 1;
}

typedef struct Checked { int video, audio, msg; char reason[160]; } Checked;

/* O que o lado k mandou chegou ao outro identico e na ordem? */
static void check(const Send* x, int k, Checked* c)
{
    const Side* o = &x->p->l[1 - k];
    memset(c, 0, sizeof *c);
    for (int i = 0; i < o->nrx[V] && i < x->nv[k]; i++)
    {
        int q = i % x->v->nq;
        char m[96] = "";
        if (same_frame(WRTC_FMT_H264, x->v->q[q], x->v->tq[q], o->rx[V][i].d, o->rx[V][i].n, m, sizeof m)) c->video++;
        else if (!c->reason[0]) snprintf(c->reason, sizeof c->reason, "video %d: %s", i, m);
    }
    for (int i = 0; i < o->nrx[A] && i < x->na[k]; i++)
    {
        int q = i % x->a->np;
        if (o->rx[A][i].n == x->a->tp[q] && !memcmp(o->rx[A][i].d, x->a->p[q], x->a->tp[q])) c->audio++;
        else if (!c->reason[0]) snprintf(c->reason, sizeof c->reason, "audio %d: %zu bytes, expected %zu", i, o->rx[A][i].n, x->a->tp[q]);
    }
    for (int j = 0; j < o->nmsg && j < x->nm[k]; j++)
    {
        int bin;
        size_t n = msg_generate(k, j, &bin);
        if (o->msg[j].n == n && o->msg[j].binary == bin && (!n || !memcmp(o->msg[j].d, g_msg, n))) c->msg++;
        else if (!c->reason[0]) snprintf(c->reason, sizeof c->reason, "message %d: %zu bytes (bin %d), expected %zu (bin %d)", j, o->msg[j].n, o->msg[j].binary, n, bin);
    }
}

typedef struct Resources { Sample* v; SampleOpus* a; } Resources;

static int resources_read(Resources* rc)
{
    rc->v = sample_read(WRTC_FMT_H264);
    rc->a = sample_opus_read();
    return rc->v && rc->v->nq >= 30 && rc->a && rc->a->np >= 100;
}

static void resources_free(Resources* rc)
{
    sample_free(rc->v);
    sample_opus_free(rc->a);
}

/* ================================================================== tudo junto */

void test_integration_all_together(TestResult* r)
{
    /* Os dois lados mandam ao mesmo tempo, por 3 s: video H.264 (90 quadros), Opus real (150
     * pacotes) e uma mensagem a cada 100 ms (0 a 128 KB, texto e binario). Tudo chega identico e
     * na ordem, sem perda, sem pedido de quadro-chave e sem a conexao sair de CONECTADA */
    Resources rc;
    t_start(r);
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "samples: H.264 (test/data/media/h264.264) and Opus (test/data/rtp/chrome155_vp8_*)"); }
    Par* p = par_create();
    if (!p) { resources_free(&rc); T_ASSERT(r, 0, "connection pair"); }
    int con = connect_to(p, 1);
    Send x;
    memset(&x, 0, sizeof x);
    x.p = p; x.v = rc.v; x.a = rc.a;
    if (con)
    {
        transmits(&x, 3000, F_VIDEO | F_AUDIO | F_MSG, 3, 0);
        g_send = &x;
        run(p, all_arrived, 5000);
        run(p, NULL, 1100);                                   /* um RTCP depois do fim */
    }
    Checked cf[2];
    check(&x, 0, &cf[0]);
    check(&x, 1, &cf[1]);
    WrtcConnectionStats s[2];
    wrtc_connection_stats(p->l[0].c, &s[0]);
    wrtc_connection_stats(p->l[1].c, &s[1]);
    int left = p->l[0].left + p->l[1].left, key = p->l[0].request_key + p->l[1].request_key, new_count = p->l[0].tracks_new + p->l[1].tracks_new;
    int rv[2] = { p->l[1].nrx[V], p->l[0].nrx[V] }, ra[2] = { p->l[1].nrx[A], p->l[0].nrx[A] }, rm[2] = { p->l[1].nmsg, p->l[0].nmsg };
    par_destroy(p);
    resources_free(&rc);
    if (verbose())
        for (int k = 0; k < 2; k++)
            printf("  %c -> %c: video %d/%d identical (%d received), audio %d/%d (%d), messages %d/%d (%d); RTT %u us, lost %lld, NACKs %lld\n",
                   'A' + k, 'B' - k, cf[k].video, x.nv[k], rv[k], cf[k].audio, x.na[k], ra[k], cf[k].msg, x.nm[k], rm[k], s[k].rtt_us,
                   s[1 - k].tracks[V].lost_count + s[1 - k].tracks[A].lost_count, s[1 - k].tracks[V].nacks_sent);
    T_ASSERT(r, con, "did not connect or the channel did not open");
    T_ASSERT(r, x.refusals == 0 && x.nv[0] >= 85 && x.na[0] >= 140 && x.nm[0] >= 28, "sends: %d refused; A sent %d frames, %d of audio, %d messages", x.refusals, x.nv[0], x.na[0], x.nm[0]);
    for (int k = 0; k < 2; k++)
        T_ASSERT(r, cf[k].video == x.nv[k] && rv[k] == x.nv[k] && cf[k].audio == x.na[k] && ra[k] == x.na[k] && cf[k].msg == x.nm[k] && rm[k] == x.nm[k],
                 "%c -> %c: video %d identical of %d (%d received), audio %d of %d (%d), messages %d of %d (%d); %s", 'A' + k, 'B' - k,
                 cf[k].video, x.nv[k], rv[k], cf[k].audio, x.na[k], ra[k], cf[k].msg, x.nm[k], rm[k], cf[k].reason);
    T_ASSERT(r, !left && !key && !new_count, "the connection left CONNECTED %d time(s); %d keyframe requests; %d new tracks", left, key, new_count);
    for (int k = 0; k < 2; k++)
        T_ASSERT(r, s[k].failures_srtp == 0 && s[k].tracks[V].lost_count == 0 && s[k].tracks[A].lost_count == 0 && s[k].tracks[V].frames_received == x.nv[1 - k],
                 "statistics of %c: SRTP %lld failures, lost %lld/%lld, %lld frames received (sent %d)", 'A' + k, s[k].failures_srtp,
                 s[k].tracks[V].lost_count, s[k].tracks[A].lost_count, s[k].tracks[V].frames_received, x.nv[1 - k]);
}

/* ================================================================== tempo ate o primeiro quadro */

#define RODADAS_1Q 5

static int first(Par* p) { return p->l[0].nrx[V] && p->l[1].nrx[V] && p->l[0].nrx[A] && p->l[1].nrx[A]; }

static int cmp_d(const void* a, const void* b) { double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y; }

void test_integration_first_frame(TestResult* r)
{
    /* Do inicio da negociacao ao primeiro quadro de video e de audio, nos dois sentidos: cada lado
     * manda o quadro-chave (o 0 da amostra) e o audio assim que se ve CONECTADA, e depois segue a
     * 30 quadros/s. O primeiro quadro que chega tem de ser esse quadro-chave: perder o comeco
     * (SRTP antes de o outro lado ter as chaves) faria esperar o proximo quadro-chave */
    Resources rc;
    double neg[RODADAS_1Q], con[RODADAS_1Q], q1[RODADAS_1Q], after[RODADAS_1Q], a1[RODADAS_1Q];
    int failed = 0, key_first = 1, rodadas = 0;
    char reason[160] = "";
    t_start(r);
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "H.264 and Opus samples"); }
    for (int n = 0; n < RODADAS_1Q && !failed; n++)
    {
        Par* p = par_create();
        if (!p) { failed = 1; snprintf(reason, sizeof reason, "connection pair"); break; }
        Send x;
        memset(&x, 0, sizeof x);
        x.p = p; x.v = rc.v; x.a = rc.a;
        uint64_t t0 = wrtc_now_us();
        int ok = negotiates(p) == WRTC_OK;
        uint64_t t_neg = wrtc_now_us();
        uint64_t end = t0 + 5000000u, pv[2] = { 0, 0 };
        while (ok && !first(p) && wrtc_now_us() < end)
        {
            wrtc_engine_events(p->m, 1);
            passes_candidates(p);
            uint64_t now = wrtc_now_us();
            for (int k = 0; k < 2; k++)
            {
                if (!p->l[k].is_connected) continue;
                if (!pv[k] || now >= pv[k])
                {
                    send_video(&x, k, now);
                    send_audio(&x, k, now);
                    pv[k] = (pv[k] ? pv[k] : now) + VIDEO_US;
                }
            }
        }
        ok = ok && first(p);
        if (ok)
        {
            /* A -> B (A oferece e e o servidor DTLS); o sentido B -> A vai no 'depois' */
            uint64_t ca = p->l[0].t_connected, cb_ = p->l[1].t_connected;
            neg[rodadas] = (double)(t_neg - t0) / 1000.0;
            con[rodadas] = (double)((ca > cb_ ? ca : cb_) - t0) / 1000.0;
            q1[rodadas] = (double)(p->l[1].t_rx1[V] - t0) / 1000.0;
            double d1 = (double)(p->l[1].t_rx1[V] - ca) / 1000.0, d2 = (double)(p->l[0].t_rx1[V] - cb_) / 1000.0;
            after[rodadas] = d1 > d2 ? d1 : d2;
            double e1 = (double)(p->l[1].t_rx1[A] - ca) / 1000.0, e2 = (double)(p->l[0].t_rx1[A] - cb_) / 1000.0;
            a1[rodadas] = e1 > e2 ? e1 : e2;
            char m[96] = "";
            for (int k = 0; k < 2; k++)
                if (!p->l[k].rx[V][0].key || !same_frame(WRTC_FMT_H264, rc.v->q[0], rc.v->tq[0], p->l[k].rx[V][0].d, p->l[k].rx[V][0].n, m, sizeof m))
                {
                    key_first = 0;
                    snprintf(reason, sizeof reason, "round %d: the first frame %c received is not the keyframe sent on connect (%s)", n, 'A' + k, m);
                }
            rodadas++;
        }
        else
        {
            failed = 1;
            snprintf(reason, sizeof reason, "round %d: connected %d/%d, first video %d/%d audio %d/%d", n, p->l[0].is_connected, p->l[1].is_connected,
                     p->l[0].nrx[V], p->l[1].nrx[V], p->l[0].nrx[A], p->l[1].nrx[A]);
        }
        par_destroy(p);
    }
    resources_free(&rc);
    T_ASSERT(r, !failed, "%s", reason);
    T_ASSERT(r, key_first, "%s", reason);
    qsort(neg, (size_t)rodadas, sizeof neg[0], cmp_d);
    qsort(con, (size_t)rodadas, sizeof con[0], cmp_d);
    qsort(q1, (size_t)rodadas, sizeof q1[0], cmp_d);
    qsort(after, (size_t)rodadas, sizeof after[0], cmp_d);
    qsort(a1, (size_t)rodadas, sizeof a1[0], cmp_d);
    int md = rodadas / 2;
    if (verbose())
        printf("  %d rounds, median [min, max] in ms: SDP %.1f [%.1f, %.1f]; connected %.1f [%.1f, %.1f]; 1st frame A->B %.1f [%.1f, %.1f];"
               "connected -> 1st frame %.1f [%.1f, %.1f]; connected -> 1st audio %.1f [%.1f, %.1f]\n",
               rodadas, neg[md], neg[0], neg[rodadas - 1], con[md], con[0], con[rodadas - 1], q1[md], q1[0], q1[rodadas - 1],
               after[md], after[0], after[rodadas - 1], a1[md], a1[0], a1[rodadas - 1]);
#ifndef WRTC_SANITIZAR
    /* loopback: o handshake e o que custa; o quadro sai na hora em que a conexao fica pronta */
    T_ASSERT(r, con[rodadas - 1] < 1500.0, "connected within %.0f ms on loopback", con[rodadas - 1]);
    T_ASSERT(r, after[rodadas - 1] < 100.0, "from CONNECTED to the 1st frame: up to %.1f ms (median %.1f)", after[rodadas - 1], after[md]);
#endif
}

/* ================================================================== pausa e retomada */

static int b_saw_messages(Par* p) { return g_send && p->l[1].nmsg >= g_send->nm[0] && p->l[0].nmsg >= g_send->nm[1]; }

void test_integration_pause(TestResult* r)
{
    /* A manda video e audio a B; os dois trocam mensagens.
     *   1. 10 quadros (o 0 e chave) e audio;
     *   2. o video PARA por 2 s, o audio segue;
     *   3. o video volta com o quadro 10 da amostra (nao e chave): 30 quadros;
     *   4. TUDO para por 12 s -- mais que os 10 s sem consentimento que derrubam o ICE: so as
     *      verificacoes de consentimento mantem a conexao;
     *   5. video, audio e mensagens voltam por 1 s.
     * Nada se perde, B nao pede quadro-chave, nenhum NACK, e a conexao nunca sai de CONECTADA */
    Resources rc;
    t_start(r);
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "H.264 and Opus samples"); }
    Par* p = par_create();
    if (!p) { resources_free(&rc); T_ASSERT(r, 0, "connection pair"); }
    int con = connect_to(p, 1);
    Send x;
    memset(&x, 0, sizeof x);
    x.p = p; x.v = rc.v; x.a = rc.a;
    g_send = &x;
    int v1 = 0, v3 = 0, a2 = 0, m4 = 0, m_before = 0, msg_pause = 0;
    uint64_t t_pause = 0;
    if (con)
    {
        transmits(&x, 400, F_VIDEO | F_AUDIO | F_MSG, 1, 10);              /* 1 */
        v1 = x.nv[0];
        int a_before = x.na[0];
        transmits(&x, 2000, F_AUDIO, 1, 0);                                /* 2 */
        a2 = x.na[0] - a_before;
        int v_before = x.nv[0];
        transmits(&x, 1000, F_VIDEO | F_AUDIO, 1, 0);                      /* 3 */
        v3 = x.nv[0] - v_before;
        run(p, NULL, 200);
        m4 = p->l[1].nmsg;
        m_before = x.nm[0];
        uint64_t t = wrtc_now_us();
        run(p, NULL, 12000);                                              /* 4 */
        t_pause = wrtc_now_us() - t;
        transmits(&x, 1000, F_VIDEO | F_AUDIO | F_MSG, 3, 0);              /* 5 */
        msg_pause = run(p, b_saw_messages, 3000);
        run(p, all_arrived, 3000);
    }
    Checked cf;
    check(&x, 0, &cf);
    WrtcConnectionStats s[2];
    wrtc_connection_stats(p->l[0].c, &s[0]);
    wrtc_connection_stats(p->l[1].c, &s[1]);
    int left = p->l[0].left + p->l[1].left, key = p->l[0].request_key, est0 = p->l[0].state, est1 = p->l[1].state;
    int rv = p->l[1].nrx[V], ra = p->l[1].nrx[A], rm = p->l[1].nmsg, rm_a = p->l[0].nmsg;
    Checked cf_b;
    check(&x, 1, &cf_b);
    par_destroy(p);
    resources_free(&rc);
    if (verbose())
        printf("  video %d before, %d after the 2 s pause (audio %d during it); total pause of %.1f s; B received %d/%d identical frames, %d/%d audio, %d/%d messages;"
               "NACKs %lld, lost %lld, RTT %u us\n", v1, v3, a2, (double)t_pause / 1e6, cf.video, x.nv[0], cf.audio, x.na[0], cf.msg, x.nm[0],
               s[1].tracks[V].nacks_sent, s[1].tracks[V].lost_count + s[1].tracks[A].lost_count, s[0].rtt_us);
    T_ASSERT(r, con, "did not connect or the channel did not open");
    T_ASSERT(r, x.refusals == 0 && v1 == 10 && v3 >= 28 && a2 >= 95, "sends: %d refused; video %d before and %d after the pause; audio %d during the video pause", x.refusals, v1, v3, a2);
    T_ASSERT(r, !left && est0 == WRTC_CONNECTION_CONNECTED && est1 == WRTC_CONNECTION_CONNECTED,
             "the connection left CONNECTED %d time(s) (final state %s/%s) with %.1f s without media", left, wrtc_connection_state_text((WrtcConnectionState)est0),
             wrtc_connection_state_text((WrtcConnectionState)est1), (double)t_pause / 1e6);
    T_ASSERT(r, cf.video == x.nv[0] && rv == x.nv[0] && cf.audio == x.na[0] && ra == x.na[0], "B: video %d identical of %d (%d received), audio %d of %d (%d); %s",
             cf.video, x.nv[0], rv, cf.audio, x.na[0], ra, cf.reason);
    T_ASSERT(r, msg_pause && cf.msg == x.nm[0] && rm == x.nm[0] && cf_b.msg == x.nm[1] && rm_a == x.nm[1] && m_before >= 3 && m4 == m_before,
             "messages: B received %d identical of %d (%d), A %d of %d (%d); before the long pause %d of %d; %s", cf.msg, x.nm[0], rm, cf_b.msg, x.nm[1], rm_a, m4, m_before,
             cf.reason[0] ? cf.reason : cf_b.reason);
    T_ASSERT(r, !key && s[1].tracks[V].nacks_sent == 0 && s[1].tracks[V].lost_count == 0 && s[1].tracks[A].lost_count == 0,
             "resume: %d keyframe requests, %lld NACKs, lost %lld/%lld", key, s[1].tracks[V].nacks_sent, s[1].tracks[V].lost_count, s[1].tracks[A].lost_count);
}

/* ================================================================== encerrar libera tudo */

static int threads_of_network(void) { const WrtcCounter* c = wrtc_counter_find("WrtcEngine net"); return c ? (int)wrtc_counter_live(c) : 0; }
static int b_closed(Par* p) { return p->l[1].state == WRTC_CONNECTION_CLOSED; }

/* Soma dos objetos vivos de todos os tipos com contador (e quantos tipos tem algum vivo). */
static long long objects_live(int* types)
{
    long long s = 0;
    *types = 0;
    for (const WrtcCounter* c = wrtc_counters(); c; c = c->next)
    {
        long long v = wrtc_counter_live(c);
        s += v;
        *types += v != 0;
    }
    return s;
}

void test_integration_shutdown(TestResult* r)
{
    /* Tudo rodando (video, audio e mensagens nos dois sentidos por 1 s); A fecha com B vivo: B
     * ve FECHADA (close_notify do DTLS) e o canal dele fecha (ABORT do SCTP); B fecha; o motor e
     * destruido. Os blocos vivos do pool do xplatbase, as threads de rede e os objetos com
     * contador voltam ao que eram antes */
    Resources rc;
    t_start(r);
    /* a foto antes de tudo: as amostras tambem usam o pool (o SDP da captura do Opus) */
    int types0, types1;
    long long blocks0 = wrtc_test_live_blocks(), obj0 = objects_live(&types0);
    int thr0 = threads_of_network();
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "H.264 and Opus samples"); }
    Par* p = par_create();
    if (!p) { resources_free(&rc); T_ASSERT(r, 0, "connection pair"); }
    int con = connect_to(p, 1);
    Send x;
    memset(&x, 0, sizeof x);
    x.p = p; x.v = rc.v; x.a = rc.a;
    long long blocks_running = 0, obj_running = 0;
    int thr_running = 0, types_running = 0, closed_b = 0, channel_b = 0, state_b = 0;
    double t_close = 0;
    if (con)
    {
        transmits(&x, 1000, F_VIDEO | F_AUDIO | F_MSG, 3, 0);
        blocks_running = wrtc_test_live_blocks();
        obj_running = objects_live(&types_running);
        thr_running = threads_of_network();
        uint64_t t = wrtc_now_us();
        wrtc_connection_close(p->l[0].c);
        p->l[0].c = NULL;
        closed_b = run(p, b_closed, 3000);
        t_close = (double)(wrtc_now_us() - t) / 1000.0;
        channel_b = p->l[1].channel_closed;
        state_b = p->l[1].state;
    }
    wrtc_connection_close(p->l[1].c);
    p->l[1].c = NULL;
    wrtc_engine_destroy(p->m);
    p->m = NULL;
    par_destroy(p);
    resources_free(&rc);
    long long blocks1 = wrtc_test_live_blocks(), obj1 = objects_live(&types1);
    int thr1 = threads_of_network();
    if (verbose())
        printf("  running: %lld more pool blocks, %lld objects with counter (%d types), %d network thread(s); B saw CLOSED in %.1f ms (channel closed %d);"
               "at the end: blocks %+lld, objects %+lld, threads %d\n", blocks_running - blocks0, obj_running - obj0, types_running, thr_running, t_close, channel_b,
               blocks1 - blocks0, obj1 - obj0, thr1);
    T_ASSERT(r, con && x.nv[0] >= 25 && x.nm[0] >= 8, "did not connect or did not send (%d frames, %d messages)", x.nv[0], x.nm[0]);
#ifdef WRTC_SANITIZAR
    int pool_count = 0;     /* alocacao pelo malloc do sistema: o pool nao ve os blocos (o LeakSanitizer acha vazamento) */
#else
    int pool_count = 1;
#endif
    T_ASSERT(r, (!pool_count || blocks_running > blocks0) && obj_running > obj0 && thr_running == thr0 + 1, "running: %lld more blocks and %lld objects, %d network threads (before %d)",
             blocks_running - blocks0, obj_running - obj0, thr_running, thr0);
    T_ASSERT(r, closed_b, "A closed and B did not see CLOSED in 3 s (B state: %s)", wrtc_connection_state_text((WrtcConnectionState)state_b));
    T_ASSERT(r, channel_b == 1, "A closed and B's channel received %d CHANNEL_CLOSED (expected 1, like the browser's close)", channel_b);
    T_ASSERT(r, blocks1 == blocks0 && obj1 == obj0 && types1 == types0 && thr1 == thr0, "after shutdown: %+lld pool blocks, %+lld objects with counter, %d network threads (before %d)",
             blocks1 - blocks0, obj1 - obj0, thr1, thr0);
}

/* ================================================================== 3.4: voltas e longa duracao */

typedef struct SnapshotTypeLong { const WrtcCounter* c; long long alive; } SnapshotTypeLong;

static int snapshot_types_long(SnapshotTypeLong* f, int cap)
{
    int n = 0;
    for (const WrtcCounter* c = wrtc_counters(); c && n < cap; c = c->next)
    {
        f[n].c = c;
        f[n++].alive = wrtc_counter_live(c);
    }
    return n;
}

static int difference_types_long(const SnapshotTypeLong* f, int n)
{
    int d = 0;
    for (const WrtcCounter* c = wrtc_counters(); c; c = c->next)
    {
        long long before = 0;
        for (int i = 0; i < n; i++) if (f[i].c == c) { before = f[i].alive; break; }
        if (wrtc_counter_live(c) != before) d++;
    }
    return d;
}

static void transmits_long(Send* x, int ms)
{
    uint64_t now = wrtc_now_us(), end = now + (uint64_t)ms * 1000u;
    uint64_t pv = now, pa = now, pm = now;
    while (now < end)
    {
        for (int k = 0; k < 2; k++)
        {
            if (now >= pv) send_video(x, k, pv);
            if (now >= pa) send_audio(x, k, pa);
            if (now >= pm)
            {
                uint8_t msg[32];
                for (int i = 0; i < 32; i++) msg[i] = (uint8_t)(k * 53 + x->nm[k] * 7 + i);
                if (wrtc_connection_channel_send(x->p->l[k].c, (uint16_t)x->p->l[k].channel, 1, msg, sizeof msg) == WRTC_OK)
                    x->nm[k]++;
                else x->refusals++;
            }
        }
        if (now >= pv) pv += VIDEO_US;
        if (now >= pa) pa += AUDIO_US;
        if (now >= pm) pm += 100000u;
        wrtc_engine_events(x->p->m, 1);
        passes_candidates(x->p);
        now = wrtc_now_us();
    }
}

void test_integration_long_duration(TestResult* r)
{
    Resources rc = { 0 };
    SnapshotTypeLong types[64];
    WrtcConnectionWraps start[2] = { 0 }, end[2] = { 0 };
    WrtcConnectionStats est[2] = { 0 };
    long long blocks0, blocks20 = 0, blocks65 = 0, blocks1;
    int nt = 0, differences = -1, connected = 0, entregue = 0;
    int v[2] = { 0 }, a[2] = { 0 }, m[2] = { 0 }, errors = 0, left = 0;
    Send x;
    memset(&x, 0, sizeof x);
    t_start(r);
    blocks0 = wrtc_test_live_blocks();
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "H.264 and Opus samples"); }
    Par* p = par_create();
    if (!p) { resources_free(&rc); T_ASSERT(r, 0, "connection pair"); }
    int prepared = wrtc_connection_diag_near_wrap(p->l[0].c) == WRTC_OK &&
                    wrtc_connection_diag_near_wrap(p->l[1].c) == WRTC_OK;
    if (prepared) connected = connect_to(p, 1);
    x.p = p; x.v = rc.v; x.a = rc.a;
    if (connected)
    {
        p->long_video = rc.v;
        p->long_audio = rc.a;
        p->long_buf = 1;
        for (int k = 0; k < 2; k++) wrtc_connection_diag_wraps(p->l[k].c, &start[k]);
#ifdef _WIN32
        mem_leak_watch_scan_now();
#endif
        transmits_long(&x, 20000);
        g_send = &x;
        run(p, all_arrived, 3000);
        blocks20 = wrtc_test_live_blocks();
        nt = snapshot_types_long(types, 64);
        transmits_long(&x, 45000);
        entregue = run(p, all_arrived, 3000);
        run(p, NULL, 300);
        blocks65 = wrtc_test_live_blocks();
        differences = difference_types_long(types, nt);
        for (int k = 0; k < 2; k++)
        {
            wrtc_connection_diag_wraps(p->l[k].c, &end[k]);
            wrtc_connection_stats(p->l[k].c, &est[k]);
            v[k] = p->l[1 - k].nrx[V];
            a[k] = p->l[1 - k].nrx[A];
            m[k] = p->l[1 - k].nmsg;
            left += p->l[k].left;
        }
        errors = p->long_errors;
#ifdef _WIN32
        mem_leak_watch_scan_now();
#endif
    }
    par_destroy(p);
    resources_free(&rc);
    blocks1 = wrtc_test_live_blocks();
    if (verbose())
        printf("  65 s: video %d/%d, audio %d/%d, data %d/%d; consents %d/%d and %d/%d;"
               "blocks %+lld, different types %d, blocks after closing %+lld\n",
               v[0], x.nv[0], a[0], x.na[0], m[0], x.nm[0],
               end[0].consents_ok, end[0].consents_sent,
               end[1].consents_ok, end[1].consents_sent,
               blocks65 - blocks20, differences, blocks1 - blocks0);
    T_ASSERT(r, prepared && connected, "did not prepare the rounds or did not connect");
    T_ASSERT(r, entregue && !x.refusals && !errors && !left, "delivery %d, refusals %d, divergences %d, connection exits %d", entregue, x.refusals, errors, left);
    for (int k = 0; k < 2; k++)
    {
        T_ASSERT(r, v[k] == x.nv[k] && a[k] == x.na[k] && m[k] == x.nm[k] && v[k] > 1900 && a[k] > 3200 && m[k] > 640,
                 "side %d: video %d/%d, audio %d/%d, data %d/%d", k, v[k], x.nv[k], a[k], x.na[k], m[k], x.nm[k]);
        T_ASSERT(r, start[k].next_seq[V] >= 65520 && end[k].next_seq[V] < 10000 &&
                 start[k].next_ts[V] > 0xff000000u && end[k].next_ts[V] < 0x01000000u &&
                 end[k].roc[V] >= 1 && end[k].roc[A] >= 1 &&
                 start[k].next_tsn >= 0xffffffe0u && end[k].next_tsn < 10000u,
                 "side %d: wraps SEQ %u->%u, TS %u->%u, ROC %lld/%lld, TSN %u->%u", k,
                 start[k].next_seq[V], end[k].next_seq[V], start[k].next_ts[V], end[k].next_ts[V],
                 end[k].roc[V], end[k].roc[A], start[k].next_tsn, end[k].next_tsn);
        T_ASSERT(r, end[k].consents_ok >= start[k].consents_ok + 8 &&
                 end[k].consents_sent >= end[k].consents_ok &&
                 est[k].state == WRTC_CONNECTION_CONNECTED && !est[k].failures_srtp &&
                 !est[k].tracks[V].lost_count && !est[k].tracks[A].lost_count,
                 "side %d: consents %d->%d/%d, state %d, SRTP failures %lld, lost %lld/%lld",
                 k, start[k].consents_ok, end[k].consents_ok, end[k].consents_sent,
                 est[k].state, est[k].failures_srtp, est[k].tracks[V].lost_count, est[k].tracks[A].lost_count);
    }
#ifndef WRTC_SANITIZAR
    /* Uma fila de RTP/RTCP ou evento pode estar em voo em qualquer das duas fotos.
     * Quatro blocos entre ~2.200 representam essa oscilacao; crescimento persistente
     * e barrado pela foto por tipo e pela exigencia de voltar a zero no fechamento. */
    T_ASSERT(r, blocks65 <= blocks20 + 4, "pool blocks grew from %lld to %lld", blocks20, blocks65);
#endif
    T_ASSERT(r, differences == 0 && blocks1 == blocks0, "objects of %d types varied; blocks after closing %+lld", differences, blocks1 - blocks0);
}

/* ================================================================== PTS pela API (4.7) */

void test_integration_pts(TestResult* r)
{
    /* wrtc_connection_rtp_ts da a aplicacao o timestamp RTP de cada quadro que ela manda -- o PTS
     * que vai junto nos metadados pelo canal (legendas e objetos, 4.7). A manda 30 quadros de
     * video e 50 de audio; o ts que a API devolveu para cada instante de captura e o mesmo que B
     * recebe no evento do quadro. Antes de negociar e com trilha invalida, a API recusa */
    Resources rc;
    t_start(r);
    if (!resources_read(&rc)) { resources_free(&rc); T_ASSERT(r, 0, "H.264 and Opus samples"); }
    Par* p = par_create();
    if (!p) { resources_free(&rc); T_ASSERT(r, 0, "connection pair"); }
    uint32_t garbage = 0;
    int before = wrtc_connection_rtp_ts(p->l[0].c, V, wrtc_now_us(), &garbage);
    int con = connect_to(p, 0);
    int nonexistent = wrtc_connection_rtp_ts(p->l[0].c, 7, wrtc_now_us(), &garbage), invalid = wrtc_connection_rtp_ts(p->l[0].c, -1, wrtc_now_us(), &garbage), null = wrtc_connection_rtp_ts(p->l[0].c, V, 0, NULL);
    static uint32_t ts_v[30], ts_a[50];
    int failures = 0, nv = 0, na = 0;
    uint64_t base = wrtc_now_us();
    for (int i = 0; con && i < 50; i++)
    {
        uint64_t cap_a = base + (uint64_t)i * AUDIO_US, cap_v = base + (uint64_t)i * VIDEO_US;
        if (wrtc_connection_rtp_ts(p->l[0].c, A, cap_a, &ts_a[i]) != WRTC_OK) failures++;
        if (wrtc_connection_send_frame(p->l[0].c, A, rc.a->p[i % rc.a->np], rc.a->tp[i % rc.a->np], 0, cap_a) == WRTC_OK) na++;
        if (i < 30)
        {
            if (wrtc_connection_rtp_ts(p->l[0].c, V, cap_v, &ts_v[i]) != WRTC_OK) failures++;
            if (wrtc_connection_send_frame(p->l[0].c, V, rc.v->q[i % rc.v->nq], rc.v->tq[i % rc.v->nq], 0, cap_v) == WRTC_OK) nv++;
        }
        run(p, NULL, 20);
    }
    run(p, NULL, 1000);
    int equal_v = 0, equal_a = 0, rv = p->l[1].nrx[V], ra = p->l[1].nrx[A];
    uint32_t first_v = rv ? p->l[1].rx[V][0].ts : 0;
    for (int i = 0; i < rv && i < 30; i++) equal_v += p->l[1].rx[V][i].ts == ts_v[i];
    for (int i = 0; i < ra && i < 50; i++) equal_a += p->l[1].rx[A][i].ts == ts_a[i];
    par_destroy(p);
    resources_free(&rc);
    if (verbose())
        printf("  video %d/%d with the API ts (1st %u, API %u); audio %d/%d; video step %u, audio step %u\n", equal_v, rv, first_v, ts_v[0],
               equal_a, ra, ts_v[1] - ts_v[0], ts_a[1] - ts_a[0]);
    T_ASSERT(r, before == WRTC_ERROR_STATE && nonexistent == WRTC_ERROR_STATE && invalid == WRTC_ERROR_ARGUMENT && null == WRTC_ERROR_ARGUMENT,
             "before negotiating %d, missing track 7 %d, track -1 %d, null output %d", before, nonexistent, invalid, null);
    T_ASSERT(r, con && !failures && nv == 30 && na == 50, "connected %d; %d API failures; sent %d video and %d audio", con, failures, nv, na);
    T_ASSERT(r, ts_v[1] - ts_v[0] >= 2999 && ts_v[1] - ts_v[0] <= 3000 && ts_a[1] - ts_a[0] == 960, "ts step: video %u (33.3 ms at 90 kHz), audio %u (960 at 48 kHz)", ts_v[1] - ts_v[0], ts_a[1] - ts_a[0]);
    T_ASSERT(r, rv == 30 && ra == 50 && equal_v == 30 && equal_a == 50, "B received %d video (%d with the API ts) and %d audio (%d)", rv, equal_v, ra, equal_a);
}
