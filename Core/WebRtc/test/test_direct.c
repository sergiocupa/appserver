//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Direto (etapa 6.6): a sessao direta inteira (direct/wrtc_direct), com o motor de verdade:
//  servidor e clientes no mesmo motor, TCP e UDP em loopback; o proxy UDP no meio quando o caso
//  precisa de perda ou de queda. Os callbacks rodam na thread do teste.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_samples.h"
#include "test_proxy_udp.h"
#include "direct/wrtc_direct.h"
#include "direct/wrtc_direct_diag.h"
#include "direct/wrtc_direct_msg.h"
#include "srtp/wrtc_protection.h"
#include "media/wrtc_format.h"
#include "base/wrtc_tcp.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXQ    400
#define MAXM    200
#define MAX_LADOS 4

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

typedef struct Rec { uint8_t* d; size_t n; uint32_t ts, ts_ref; int key; uint8_t ot; int64_t cap; } Rec;
typedef struct Scene Scene;

typedef struct Side
{
    Scene*       c;
    WrtcDirect* d;
    int         state, reason, flows, without_traffic, voltou, channel0, channel1, request_key, rates, thread_wrong, events;
    uint32_t    rate;
    uint64_t    t_without, t_return;
    int         nq[WRTC_DIRECT_MAX_FLOWS];
    Rec         q[WRTC_DIRECT_MAX_FLOWS][MAXQ];
    int         nm;
    char        m[MAXM][24];
} Side;

struct Scene
{
    WrtcEngine*          m;
    WrtcDirectServer* srv;
    WrtcAddress        end_srv;
    Side                s[MAX_LADOS];     /* sessoes do servidor, na ordem do SESSAO_NOVA */
    int                 ns;
    Side                cl[MAX_LADOS];    /* clientes */
    ProxyUdp*           px;
    int                 srv_follows;
    uint64_t            thread_app;
};

typedef struct SceneCfg
{
    int                     tls, modes_srv, modes_cli, fec_srv, fec_cli, fixed_srv, fixed_cli, proxy;
    const WrtcDirectRequest* env_srv;
    int                     n_srv;
    uint32_t                rec_srv;
    const WrtcDirectRequest* env_cli;
    int                     n_cli;
    uint32_t                rec_cli;
    uint32_t                no_traffic_ms, seed, resume_ms;
    uint32_t                rate_max_srv;   /* 0 = o padrao */
    int                     srv_follows;    /* proxy: o servidor nao fixa o destino (segue a origem) */
    const char*             fingerprint;    /* NULL = a do servidor (se tiver TLS); "" = cliente sem TLS */
} SceneCfg;

static void handles(Side* l, const WrtcDirectEvent* e)
{
    l->events++;
    if (wrtc_thread_id() != l->c->thread_app) l->thread_wrong++;
    switch (e->type)
    {
        case WRTC_DIRECT_EV_STATE:
            l->state = e->state;
            l->reason = e->reason;
            if (e->state == WRTC_DIRECT_NO_TRAFFIC) { l->without_traffic++; l->t_without = wrtc_now_us(); }
            else if (e->state == WRTC_DIRECT_ACTIVE && l->without_traffic > l->voltou) { l->voltou++; l->t_return = wrtc_now_us(); }
            break;
        case WRTC_DIRECT_EV_FLOWS: l->flows++; break;
        case WRTC_DIRECT_EV_FRAME:
        case WRTC_DIRECT_EV_OBJECT:
            if (e->flow >= 0 && e->flow < WRTC_DIRECT_MAX_FLOWS && l->nq[e->flow] < MAXQ)
            {
                Rec* q = &l->q[e->flow][l->nq[e->flow]++];
                q->d = (uint8_t*)malloc(e->n ? e->n : 1);
                if (q->d && e->n) memcpy(q->d, e->data, e->n);
                q->n = e->n;
                q->ts = e->ts;
                q->ts_ref = e->ts_ref;
                q->key = e->key;
                q->ot = e->object_type;
                q->cap = e->capture_ntp_us;
            }
            break;
        case WRTC_DIRECT_EV_MESSAGE:
            if (l->nm < MAXM) snprintf(l->m[l->nm], sizeof l->m[0], "%.*s", (int)(e->n < 23 ? e->n : 23), (const char*)e->data);
            l->nm++;
            break;
        case WRTC_DIRECT_EV_REQUEST_KEYFRAME: l->request_key++; break;
        case WRTC_DIRECT_EV_RATE: l->rates++; l->rate = e->rate_bps; break;
        case WRTC_DIRECT_EV_CHANNEL: if (e->channel_ok) l->channel1++; else l->channel0++; break;
        default: break;
    }
}

static void cb_client(WrtcDirect* d, const WrtcDirectEvent* e, void* u) { (void)d; handles((Side*)u, e); }

static void cb_server(WrtcDirect* d, const WrtcDirectEvent* e, void* u)
{
    Scene* c = (Scene*)u;
    Side* l = NULL;
    for (int i = 0; i < c->ns; i++) if (c->s[i].d == d) l = &c->s[i];
    if (!l && e->type == WRTC_DIRECT_EV_SESSION_NEW && c->ns < MAX_LADOS)
    {
        l = &c->s[c->ns++];
        l->c = c;
        l->d = d;
        if (c->px)
        {
            /* a midia do servidor passa pelo proxy (lado 1) */
            WrtcAddress ul;
            if (wrtc_direct_diag_udp_local(d, &ul) == WRTC_OK) proxy_udp_destination(c->px, 1, &ul);
            if (!c->srv_follows) wrtc_direct_diag_fixed_destination(d, proxy_udp_address(c->px, 1));
        }
    }
    if (l) handles(l, e);
}

static Scene* scene_create(const SceneCfg* k)
{
    Scene* c = (Scene*)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->thread_app = wrtc_thread_id();
    c->m = wrtc_engine_create(NULL);
    if (k->proxy) c->px = proxy_udp_create(k->seed ? k->seed : 7);
    WrtcDirectConfig sc;
    memset(&sc, 0, sizeof sc);
    sc.callback = cb_server;
    sc.user = c;
    sc.modes = k->modes_srv;
    sc.fec = k->fec_srv;
    sc.fec_fixed = k->fixed_srv;
    sc.do_send = k->env_srv;
    sc.n_send = k->n_srv;
    sc.receive = k->rec_srv;
    sc.no_traffic_ms = k->no_traffic_ms;
    sc.resume_ms = k->resume_ms;
    if (k->rate_max_srv) { sc.rate_initial = k->rate_max_srv; sc.rate_max = k->rate_max_srv; }
    c->srv_follows = k->srv_follows;
    WrtcAddress e;
    wrtc_address_loopback(&e, 4, 0);
    c->srv = c->m ? wrtc_direct_server_create(c->m, &e, k->tls, &sc) : NULL;
    if (c->srv) wrtc_direct_server_local(c->srv, &c->end_srv);
    return c;
}

static WrtcDirect* scene_client(Scene* c, int i, const SceneCfg* k)
{
    Side* l = &c->cl[i];
    l->c = c;
    WrtcDirectConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.callback = cb_client;
    cc.user = l;
    cc.modes = k->modes_cli;
    cc.fec = k->fec_cli;
    cc.fec_fixed = k->fixed_cli;
    cc.do_send = k->env_cli;
    cc.n_send = k->n_cli;
    cc.receive = k->rec_cli;
    cc.no_traffic_ms = k->no_traffic_ms;
    cc.resume_ms = k->resume_ms;
    cc.fingerprint_server = k->fingerprint ? (k->fingerprint[0] ? k->fingerprint : NULL) : (c->srv ? wrtc_direct_server_fingerprint(c->srv) : NULL);
    l->d = wrtc_direct_connect(c->m, &c->end_srv, &cc);
    if (l->d && c->px)
    {
        WrtcAddress ul, lo;
        if (wrtc_direct_diag_udp_local(l->d, &ul) == WRTC_OK) { wrtc_address_loopback(&lo, 4, ul.port); proxy_udp_destination(c->px, 0, &lo); }
        wrtc_direct_diag_fixed_destination(l->d, proxy_udp_address(c->px, 0));
    }
    return l->d;
}

static void side_clear(Side* l)
{
    for (int f = 0; f < WRTC_DIRECT_MAX_FLOWS; f++)
    {
        for (int i = 0; i < l->nq[f]; i++) free(l->q[f][i].d);
        l->nq[f] = 0;
    }
}

/* fecha = 1: fecha as sessoes e o servidor antes de destruir o motor; 0: o motor fecha o que sobrou */
static void scene_destroy(Scene* c, int do_close)
{
    if (!c) return;
    for (int i = 0; i < MAX_LADOS; i++)
    {
        if (do_close && c->cl[i].d) wrtc_direct_close(c->cl[i].d);
        if (do_close && c->s[i].d) wrtc_direct_close(c->s[i].d);
        side_clear(&c->cl[i]);
        side_clear(&c->s[i]);
    }
    if (do_close && c->srv) wrtc_direct_server_close(c->srv);
    if (c->m) wrtc_engine_destroy(c->m);
    if (c->px) proxy_udp_destroy(c->px);
    free(c);
}

typedef int (*Cond)(Scene* c);
static int run(Scene* c, Cond f, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        if (f && f(c)) return 1;
        wrtc_engine_events(c->m, 5);
    }
    return f ? f(c) : 1;
}

static int opened(Scene* c) { return c->cl[0].flows && c->ns && c->s[0].flows; }
static int opened_ou_failed(Scene* c) { return opened(c) || c->cl[0].state == WRTC_DIRECT_FAILED || c->cl[0].state == WRTC_DIRECT_CLOSED; }

/* Opus de mentira (o conteudo nao importa ao transporte): o mesmo padrao dos dois lados. */
static void opus(uint8_t* b, int k) { for (int i = 0; i < 80; i++) b[i] = (uint8_t)(k + i * 3); }

static int same_opus(const Rec* q, int k)
{
    uint8_t b[80];
    opus(b, k);
    return q->n == 80 && !memcmp(q->d, b, 80);
}

/* Um "quadro" do lado: video (amostra, em volta), 2 de audio e um objeto JSON {"q":i} do mesmo
 * instante. Fluxo < 0 = nao manda. */
static void send_msg(Side* l, const Sample* am, int v, int a, int o, int i, uint64_t cap, int* ok)
{
    if (v >= 0) ok[0] += wrtc_direct_send_frame(l->d, v, am->q[i % am->nq], am->tq[i % am->nq], 0, cap) == WRTC_OK;
    if (a >= 0)
        for (int j = 0; j < 2; j++)
        {
            uint8_t b[80];
            opus(b, i * 2 + j);
            ok[1] += wrtc_direct_send_frame(l->d, a, b, sizeof b, 0, cap + (uint64_t)j * 20000u) == WRTC_OK;
        }
    if (o >= 0)
    {
        char t[32];
        int n = snprintf(t, sizeof t, "{\"q\":%d}", i);
        ok[2] += wrtc_direct_send_object(l->d, o, WRTC_OBJECT_JSON, cap, t, (size_t)n) == WRTC_OK;
    }
}

/* Quantos dos 'n' videos chegaram iguais e quantos objetos casam com o quadro de referencia (o
 * objeto {"q":i} tem ts_ref = ts do i-esimo video). */
static int videos_equal(const Side* l, int fv, const Sample* am, int n)
{
    int equal = 0;
    char reason[96];
    for (int i = 0; i < l->nq[fv] && i < n; i++)
        equal += same_frame(WRTC_FMT_H264, am->q[i % am->nq], am->tq[i % am->nq], l->q[fv][i].d, l->q[fv][i].n, reason, sizeof reason) != 0;
    return equal;
}

/* Com perda: cada quadro recebido e procurado a partir do ultimo que casou (um que faltou nao
 * desalinha os seguintes). */
static int videos_aligned(const Side* l, int fv, const Sample* am, int sent)
{
    int equal = 0, j = 0;
    char reason[96];
    for (int i = 0; i < l->nq[fv]; i++)
        for (int t = 0; t < 8 && j + t < sent; t++)
        {
            int q = (j + t) % am->nq;
            if (!same_frame(WRTC_FMT_H264, am->q[q], am->tq[q], l->q[fv][i].d, l->q[fv][i].n, reason, sizeof reason)) continue;
            equal++;
            j += t + 1;
            break;
        }
    return equal;
}

static int objects_matched(const Side* l, int fo, int fv)
{
    int matched = 0;
    for (int k = 0; k < l->nq[fo]; k++)
    {
        const Rec* o = &l->q[fo][k];
        int i = -1;
        char t[32];
        snprintf(t, sizeof t, "%.*s", (int)(o->n < 31 ? o->n : 31), (const char*)o->d);
        if (sscanf(t, "{\"q\":%d}", &i) != 1 || o->ot != WRTC_OBJECT_JSON || i < 0 || i >= l->nq[fv]) continue;
        matched += l->q[fv][i].ts == o->ts_ref;
    }
    return matched;
}

/* ================================================================== os quatro modos */

typedef struct ResMode
{
    int opened, mode_s, mode_c, env[2][3], equal_v[2], equal_a[2], matched[2], n_obj[2], msgs_ok[2], thr, refused_count;
    int my_s[3], my_c[3];
    long long dg_c, dg_s;
} ResMode;

static const WrtcDirectRequest P_SRV[3] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_AUDIO, WRTC_FMT_OPUS, 2 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
static const WrtcDirectRequest P_CLI[3] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_AUDIO, WRTC_FMT_OPUS, 1 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };

static int arrived_all(Scene* c)
{
    return c->cl[0].nq[0] >= 20 && c->cl[0].nq[1] >= 40 && c->cl[0].nq[2] >= 20 && c->s[0].nq[3] >= 20 && c->s[0].nq[4] >= 40 && c->s[0].nq[5] >= 20 &&
           c->cl[0].nm >= 5 && c->s[0].nm >= 5;
}

static void run_mode(int tls, int modes, const Sample* am, ResMode* x)
{
    memset(x, 0, sizeof *x);
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.tls = tls;
    k.modes_srv = modes;
    k.env_srv = P_SRV; k.n_srv = 3;
    k.env_cli = P_CLI; k.n_cli = 3;
    Scene* c = scene_create(&k);
    if (!c || !c->srv || !scene_client(c, 0, &k)) { scene_destroy(c, 1); return; }
    x->opened = run(c, opened_ou_failed, 5000) && opened(c);
    Side* cl = &c->cl[0];
    Side* sv = &c->s[0];
    if (x->opened)
    {
        for (int i = 0; i < 3; i++) x->my_s[i] = wrtc_direct_my_flow(sv->d, i);
        for (int i = 0; i < 3; i++) x->my_c[i] = wrtc_direct_my_flow(cl->d, i);
        uint64_t t0 = wrtc_now_us();
        for (int i = 0; i < 20; i++)
        {
            uint64_t cap = t0 + (uint64_t)i * 33333u;
            send_msg(sv, am, x->my_s[0], x->my_s[1], x->my_s[2], i, cap, x->env[0]);
            send_msg(cl, am, x->my_c[0], x->my_c[1], x->my_c[2], i, cap, x->env[1]);
            if (i % 4 == 0)
            {
                char t[16];
                int n = snprintf(t, sizeof t, "s%d", i / 4);
                wrtc_direct_message(sv->d, t, (size_t)n);
                n = snprintf(t, sizeof t, "c%d", i / 4);
                wrtc_direct_message(cl->d, t, (size_t)n);
            }
            run(c, NULL, 33);
        }
        run(c, arrived_all, 4000);
        x->equal_v[0] = videos_equal(cl, 0, am, 20);
        x->equal_v[1] = videos_equal(sv, 3, am, 20);
        for (int i = 0; i < cl->nq[1] && i < 40; i++) x->equal_a[0] += same_opus(&cl->q[1][i], i);
        for (int i = 0; i < sv->nq[4] && i < 40; i++) x->equal_a[1] += same_opus(&sv->q[4][i], i);
        x->matched[0] = objects_matched(cl, 2, 0);
        x->matched[1] = objects_matched(sv, 5, 3);
        x->n_obj[0] = cl->nq[2];
        x->n_obj[1] = sv->nq[5];
        for (int i = 0; i < 5; i++)
        {
            char t[16];
            snprintf(t, sizeof t, "s%d", i);
            x->msgs_ok[0] += i < cl->nm && !strcmp(cl->m[i], t);
            snprintf(t, sizeof t, "c%d", i);
            x->msgs_ok[1] += i < sv->nm && !strcmp(sv->m[i], t);
        }
        WrtcDirectStats es, ec;
        wrtc_direct_stats(sv->d, &es);
        wrtc_direct_stats(cl->d, &ec);
        x->mode_s = es.mode;
        x->mode_c = ec.mode;
        x->refused_count = (int)(es.refused_count + ec.refused_count);
        x->dg_c = ec.dg_env;
        x->dg_s = es.dg_env;
    }
    x->thr = cl->thread_wrong + sv->thread_wrong;
    scene_destroy(c, 1);
}

void test_direct_session_four_modes(TestResult* r)
{
    /* servidor e cliente mandam video H.264, audio Opus e objetos. Nos quatro modos (cifrado e
     * autenticado com TLS no canal; verificado e aberto em TCP simples): em cada sentido, 20
     * quadros de video iguais, 40 de audio, 20 objetos cada um casado com o seu quadro de video
     * (ts_ref igual ao timestamp do quadro: desvio 0), 5 comandos em ordem; nenhum pacote recusado */
    static const struct { int tls, modes, expected; const char* name; } M[4] = {
        { 1, WRTC_PROTECTION_CIPHERED, WRTC_PROTECTION_CIPHERED, "ciphered" },
        { 1, WRTC_PROTECTION_AUTHENTICATED, WRTC_PROTECTION_AUTHENTICATED, "authenticated" },
        { 0, WRTC_PROTECTION_VERIFIED, WRTC_PROTECTION_VERIFIED, "verified" },
        { 0, WRTC_PROTECTION_OPEN, WRTC_PROTECTION_OPEN, "open" } };
    ResMode x[4];
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 20, "H.264 sample");
    for (int i = 0; i < 4; i++) run_mode(M[i].tls, M[i].modes, am, &x[i]);
    sample_free(am);
    for (int i = 0; i < 4; i++)
    {
        const ResMode* y = &x[i];
        if (verbose())
            printf("  %-11s: video %d/%d identical, audio %d/%d, objects %d/%d matched, commands %d/%d; datagrams %lld (server) %lld (client)\n", M[i].name,
                   y->equal_v[0], y->equal_v[1], y->equal_a[0], y->equal_a[1], y->matched[0], y->matched[1], y->msgs_ok[0], y->msgs_ok[1], y->dg_s, y->dg_c);
        T_ASSERT(r, y->opened, "%s: the session did not open", M[i].name);
        T_ASSERT(r, y->mode_s == M[i].expected && y->mode_c == M[i].expected, "%s: mode %d/%d (expected %d)", M[i].name, y->mode_s, y->mode_c, M[i].expected);
        T_ASSERT(r, y->my_s[0] == 0 && y->my_s[1] == 1 && y->my_s[2] == 2 && y->my_c[0] == 3 && y->my_c[1] == 4 && y->my_c[2] == 5,
                 "%s: tabela %d %d %d / %d %d %d", M[i].name, y->my_s[0], y->my_s[1], y->my_s[2], y->my_c[0], y->my_c[1], y->my_c[2]);
        T_ASSERT(r, y->env[0][0] == 20 && y->env[0][1] == 40 && y->env[0][2] == 20 && y->env[1][0] == 20 && y->env[1][1] == 40 && y->env[1][2] == 20,
                 "%s: envios %d %d %d / %d %d %d", M[i].name, y->env[0][0], y->env[0][1], y->env[0][2], y->env[1][0], y->env[1][1], y->env[1][2]);
        T_ASSERT(r, y->equal_v[0] == 20 && y->equal_v[1] == 20 && y->equal_a[0] == 40 && y->equal_a[1] == 40, "%s: video %d and %d of 20, audio %d and %d of 40",
                 M[i].name, y->equal_v[0], y->equal_v[1], y->equal_a[0], y->equal_a[1]);
        T_ASSERT(r, y->n_obj[0] == 20 && y->n_obj[1] == 20 && y->matched[0] == 20 && y->matched[1] == 20, "%s: objects %d/%d, matched with the frame %d/%d",
                 M[i].name, y->n_obj[0], y->n_obj[1], y->matched[0], y->matched[1]);
        T_ASSERT(r, y->msgs_ok[0] == 5 && y->msgs_ok[1] == 5, "%s: commands in order %d and %d of 5", M[i].name, y->msgs_ok[0], y->msgs_ok[1]);
        T_ASSERT(r, y->refused_count == 0 && y->thr == 0, "%s: %d packets refused, %d callbacks outside the thread", M[i].name, y->refused_count, y->thr);
    }
}

/* ================================================================== escolha do modo e recusas */

static int mode_chosen(int tls, int modes_srv, int modes_cli, const char* fingerprint, int* state_cli, int* reason)
{
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.tls = tls;
    k.modes_srv = modes_srv;
    k.modes_cli = modes_cli;
    k.fingerprint = fingerprint;
    k.env_srv = P_SRV; k.n_srv = 1;
    Scene* c = scene_create(&k);
    int mode = -1;
    if (c && c->srv && scene_client(c, 0, &k))
    {
        run(c, opened_ou_failed, 8000);
        WrtcDirectStats s;
        if (opened(c) && wrtc_direct_stats(c->cl[0].d, &s) == WRTC_OK) mode = s.mode;
        *state_cli = c->cl[0].state;
        *reason = c->cl[0].reason;
    }
    scene_destroy(c, 1);
    return mode;
}

/* Le uma mensagem inteira do TCP (ate 'ms'): tipo, ou 0 se o servidor fechou, -1 no prazo. */
static int read_msg(WrtcTcp* t, int ms, uint8_t* body0)
{
    uint8_t b[256];
    size_t n = 0;
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        int k = wrtc_tcp_receive(t, b + n, sizeof b - n);
        if (k < 0) return 0;
        if (k == 0) { wrtc_sleep_ms(2); continue; }
        n += (size_t)k;
        uint8_t type;
        const uint8_t* body;
        size_t nc;
        if (wrtc_dmsg_next(b, n, &type, &body, &nc) > 0) { if (body0 && nc) *body0 = body[0]; return type; }
    }
    return -1;
}

static int was_closed(WrtcTcp* t, int ms)
{
    uint8_t b[256];
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        int k = wrtc_tcp_receive(t, b, sizeof b);
        if (k < 0) return 1;
        if (k == 0) wrtc_sleep_ms(2);
    }
    return 0;
}

void test_direct_opening(TestResult* r)
{
    /* escolha do modo: com TLS e todos permitidos, cifrado; sem TLS, verificado; o cliente pode
     * restringir (so aberto). Recusas: impressao errada e TLS contra servidor sem TLS falham; sem
     * modo em comum o servidor manda FIM (motivo 1); porta sem servidor falha. Pelo TCP cru:
     * RETOMA de sessao que nao existe recebe FIM (motivo 2), e tambem o de uma sessao viva com o
     * segredo errado (a sessao nao perde o canal); lixo fecha a conexao */
    int e = 0, mo = 0;
    t_start(r);
    int m1 = mode_chosen(1, 0, 0, NULL, &e, &mo);
    int m2 = mode_chosen(0, 0, 0, NULL, &e, &mo);
    int m3 = mode_chosen(1, 0, WRTC_PROTECTION_OPEN, NULL, &e, &mo);
    int e4 = 0, mo4 = 0, e5 = 0, mo5 = 0, e6 = 0, mo6 = 0;
    uint64_t t0 = wrtc_now_us();
    int m4 = mode_chosen(1, 0, 0, "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF", &e4, &mo4);
    uint64_t t4 = wrtc_now_us() - t0;
    t0 = wrtc_now_us();
    int m5 = mode_chosen(0, 0, 0, "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF", &e5, &mo5);
    uint64_t t5 = wrtc_now_us() - t0;
    int m6 = mode_chosen(0, WRTC_PROTECTION_CIPHERED, 0, NULL, &e6, &mo6);
    T_ASSERT(r, m1 == WRTC_PROTECTION_CIPHERED && m2 == WRTC_PROTECTION_VERIFIED && m3 == WRTC_PROTECTION_OPEN, "chosen modes %d %d %d (expected 1 4 8)", m1, m2, m3);
    T_ASSERT(r, m4 < 0 && e4 == WRTC_DIRECT_FAILED && t4 < 4000000, "wrong fingerprint: mode %d, state %d in %.0f ms", m4, e4, (double)t4 / 1000.0);
    T_ASSERT(r, m5 < 0 && e5 == WRTC_DIRECT_FAILED && t5 < 4000000, "TLS against a server without TLS: mode %d, state %d in %.0f ms", m5, e5, (double)t5 / 1000.0);
    T_ASSERT(r, m6 < 0 && e6 == WRTC_DIRECT_FAILED && mo6 == WRTC_DIRECT_END_NO_MODE, "no common mode: mode %d, state %d, reason %d", m6, e6, mo6);
    (void)mo4; (void)mo5;
    /* porta sem servidor */
    {
        SceneCfg k;
        memset(&k, 0, sizeof k);
        k.fingerprint = "";
        Scene* c = scene_create(&k);
        int state = 0;
        uint64_t t1 = wrtc_now_us();
        if (c && c->srv)
        {
            wrtc_direct_server_close(c->srv);
            c->srv = NULL;
            if (scene_client(c, 0, &k)) { run(c, opened_ou_failed, 5000); state = c->cl[0].state; }
        }
        t1 = wrtc_now_us() - t1;
        scene_destroy(c, 1);
        T_ASSERT(r, state == WRTC_DIRECT_FAILED && t1 < 4000000, "port without a server: state %d in %.0f ms", state, (double)t1 / 1000.0);
    }
    /* TCP cru */
    {
        SceneCfg k;
        memset(&k, 0, sizeof k);
        k.env_srv = P_SRV; k.n_srv = 1;
        Scene* c = scene_create(&k);
        int type = -9, reason = -1, garbage = 0, type2 = -9, reason2 = -1, alive = 0;
        if (c && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c))
        {
            int error = 0;
            WrtcTcp* t = wrtc_tcp_connect(&c->end_srv, 2000, &error);
            uint8_t seg[16] = { 0 }, b[64];
            int n = wrtc_dmsg_resume(0x12345678u, seg, 0, b, sizeof b);
            if (t && n > 0 && wrtc_tcp_send(t, b, (size_t)n) == n)
            {
                uint8_t mo1 = 255;
                type = read_msg(t, 2000, &mo1);
                reason = mo1;
            }
            if (t) wrtc_tcp_close(t);
            WrtcDirectStats es;
            wrtc_direct_stats(c->cl[0].d, &es);
            t = wrtc_tcp_connect(&c->end_srv, 2000, &error);
            seg[3] = 0x5A;
            n = wrtc_dmsg_resume(es.id, seg, 0, b, sizeof b);
            if (es.id && t && n > 0 && wrtc_tcp_send(t, b, (size_t)n) == n)
            {
                uint8_t mo1 = 255;
                type2 = read_msg(t, 2000, &mo1);
                reason2 = mo1;
            }
            if (t) wrtc_tcp_close(t);
            wrtc_direct_message(c->cl[0].d, "still", 5);
            run(c, NULL, 200);
            alive = c->s[0].nm == 1 && c->s[0].channel0 == 0 && c->cl[0].channel0 == 0;
            t = wrtc_tcp_connect(&c->end_srv, 2000, &error);
            if (t && wrtc_tcp_send(t, "GET / HTTP/1.1\r\n\r\n", 18) == 18) garbage = was_closed(t, 2000);
            if (t) wrtc_tcp_close(t);
            run(c, NULL, 100);                               /* as provisorias se fecham pela fila de eventos */
        }
        int ns = c ? c->ns : -1;
        scene_destroy(c, 1);
        T_ASSERT(r, type == WRTC_DMSG_END && reason == WRTC_DIRECT_END_NO_SESSION, "RESUME without a session: response %d, reason %d", type, reason);
        T_ASSERT(r, type2 == WRTC_DMSG_END && reason2 == WRTC_DIRECT_END_NO_SESSION && alive, "RESUME with a wrong secret: response %d, reason %d; the session went on %d", type2,
                 reason2, alive);
        T_ASSERT(r, garbage && ns == 1, "junk on the channel: closed %d, announced sessions %d (only the real client's)", garbage, ns);
    }
}

/* ================================================================== varias pistas */

static int arrived_tracks(Scene* c)
{
    return c->cl[0].nq[0] >= 10 && c->cl[0].nq[1] >= 20 && c->cl[0].nq[2] >= 20 && c->cl[0].nq[3] >= 10 && c->cl[0].nq[4] >= 10 && c->s[0].nq[5] >= 10;
}

void test_direct_several_tracks(TestResult* r)
{
    /* o servidor oferece H.264, VP8, Opus estereo, G.711 e dois fluxos de objetos; o cliente nao
     * aceita VP8 e manda H.265. Tabela: 6 fluxos (o VP8 fica de fora: meu_fluxo -1), PT e SSRC
     * unicos, RTX e FEC so no video e no objeto, os dois objetos com referencia no H.264 do
     * servidor. Cada fluxo chega inteiro e so no seu indice, e video, audios e objetos do mesmo
     * instante chegam com o mesmo instante de captura (pelo SR, menos de 300 us de diferenca: o
     * arredondamento do relogio de 8 kHz do G.711 e de 125 us) */
    static const WrtcDirectRequest S[6] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_VIDEO, WRTC_FMT_VP8, 0 }, { WRTC_DIRECT_AUDIO, WRTC_FMT_OPUS, 2 },
                                           { WRTC_DIRECT_AUDIO, WRTC_FMT_G711, 1 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    static const WrtcDirectRequest C[1] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H265, 0 } };
    t_start(r);
    Sample* av = sample_read(WRTC_FMT_H264);
    Sample* ah = sample_read(WRTC_FMT_H265);
    T_ASSERT(r, av && ah && av->nq >= 10 && ah->nq >= 10, "samples");
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = S; k.n_srv = 6;
    k.env_cli = C; k.n_cli = 1;
    k.rec_cli = (1u << WRTC_FMT_H264) | (1u << WRTC_FMT_OPUS) | (1u << WRTC_FMT_G711) | (1u << WRTC_FMT_OBJECT);
    k.fec_srv = k.fec_cli = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    Scene* c = scene_create(&k);
    int ok = c && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    WrtcDirectFlow f[WRTC_DIRECT_MAX_FLOWS];
    int nf = 0, my_s[6], my_c = -1, unique = 1, rtx_fec = 1, refs = 0, channels = 0, env = 0, equal_h264 = 0, equal_h265 = 0, g711 = 0, objs = 0, out_of_window = 0;
    int syncs = 0, sync_ok = 0;
    long long worst_us = 0;
    char reason[96];
    if (ok)
    {
        nf = wrtc_direct_flows(c->cl[0].d, f, WRTC_DIRECT_MAX_FLOWS);
        for (int i = 0; i < 6; i++) my_s[i] = wrtc_direct_my_flow(c->s[0].d, i);
        my_c = wrtc_direct_my_flow(c->cl[0].d, 0);
        for (int i = 0; i < nf; i++)
        {
            for (int j = 0; j < nf; j++)
                if (i != j && (f[i].pt == f[j].pt || f[i].ssrc == f[j].ssrc || (f[i].ssrc_rtx && f[i].ssrc_rtx == f[j].ssrc_rtx))) unique = 0;
            int media_with_rtx = f[i].type != WRTC_DIRECT_AUDIO;
            if ((f[i].pt_rtx != 0) != media_with_rtx || (f[i].pt_fec != 0) != media_with_rtx || (media_with_rtx && f[i].pt_fec != 63)) rtx_fec = 0;
            if (f[i].type == WRTC_DIRECT_OBJECT) refs += f[i].reference == 0;
        }
        channels = nf >= 3 ? f[1].channels * 10 + f[2].channels : 0;
        uint64_t t0 = wrtc_now_us();
        for (int i = 0; i < 10; i++)
        {
            uint64_t cap = t0 + (uint64_t)i * 33333u;
            uint8_t b[160];
            env += wrtc_direct_send_frame(c->s[0].d, my_s[0], av->q[i], av->tq[i], 0, cap) == WRTC_OK;
            for (int j = 0; j < 2; j++)
            {
                opus(b, i * 2 + j);
                env += wrtc_direct_send_frame(c->s[0].d, my_s[2], b, 80, 0, cap + (uint64_t)j * 20000u) == WRTC_OK;
                memset(b, 0xD5 ^ (i * 2 + j), 160);
                env += wrtc_direct_send_frame(c->s[0].d, my_s[3], b, 160, 0, cap + (uint64_t)j * 20000u) == WRTC_OK;
            }
            env += wrtc_direct_send_object(c->s[0].d, my_s[4], WRTC_OBJECT_TEXT, cap, "a", 1) == WRTC_OK;
            env += wrtc_direct_send_object(c->s[0].d, my_s[5], WRTC_OBJECT_KLV, cap, "bb", 2) == WRTC_OK;
            env += wrtc_direct_send_frame(c->cl[0].d, my_c, ah->q[i], ah->tq[i], 0, cap) == WRTC_OK;
            run(c, NULL, 33);
        }
        run(c, arrived_tracks, 4000);
        Side* l = &c->cl[0];
        for (int i = 0; i < l->nq[0] && i < 10; i++) equal_h264 += same_frame(WRTC_FMT_H264, av->q[i], av->tq[i], l->q[0][i].d, l->q[0][i].n, reason, sizeof reason) != 0;
        for (int i = 0; i < c->s[0].nq[5] && i < 10; i++)
            equal_h265 += same_frame(WRTC_FMT_H265, ah->q[i], ah->tq[i], c->s[0].q[5][i].d, c->s[0].q[5][i].n, reason, sizeof reason) != 0;
        for (int i = 0; i < l->nq[2] && i < 20; i++) g711 += l->q[2][i].n == 160 && l->q[2][i].d[0] == (uint8_t)(0xD5 ^ i);
        for (int i = 0; i < l->nq[3] && i < 10; i++) objs += l->q[3][i].ot == WRTC_OBJECT_TEXT && l->q[3][i].n == 1;
        for (int i = 0; i < l->nq[4] && i < 10; i++) objs += l->q[4][i].ot == WRTC_OBJECT_KLV && l->q[4][i].n == 2;
        /* sincronia: o video i, os audios 2i (Opus e G.711) e os objetos i foram capturados no mesmo
         * instante; o instante de captura que o receptor reconstroi pelo SR tem de bater */
        for (int i = 0; i < 10 && i < l->nq[0] && 2 * i < l->nq[1] && 2 * i < l->nq[2] && i < l->nq[3] && i < l->nq[4]; i++)
        {
            int64_t v = l->q[0][i].cap, a[4] = { l->q[1][2 * i].cap, l->q[2][2 * i].cap, l->q[3][i].cap, l->q[4][i].cap };
            if (v < 0) continue;
            syncs++;
            int good = 1;
            for (int j = 0; j < 4; j++)
            {
                long long dif = a[j] < 0 ? 1000000 : (long long)(a[j] > v ? a[j] - v : v - a[j]);
                if (dif > worst_us) worst_us = dif;
                if (dif > 300) good = 0;
            }
            sync_ok += good;
        }
        for (int i = 5; i < WRTC_DIRECT_MAX_FLOWS; i++) out_of_window += l->nq[i];
        for (int i = 0; i < 5; i++) out_of_window += c->s[0].nq[i];
    }
    int s0 = ok ? my_s[0] : -9, s1 = ok ? my_s[1] : -9, s5 = ok ? my_s[5] : -9;
    scene_destroy(c, 1);
    sample_free(av);
    sample_free(ah);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, nf == 6 && s0 == 0 && s1 == -1 && s5 == 4 && my_c == 5, "table: %d flows, server my_flow %d %d .. %d, client %d", nf, s0, s1, s5, my_c);
    T_ASSERT(r, unique && rtx_fec && refs == 2 && channels == 21, "unique PT/SSRC %d, RTX and FEC only on video/object %d, references %d of 2, channels %d", unique, rtx_fec, refs, channels);
    T_ASSERT(r, env == 80, "sends accepted %d of 80", env);
    T_ASSERT(r, equal_h264 == 10 && equal_h265 == 10 && g711 == 20 && objs == 20 && out_of_window == 0, "H.264 %d, H.265 %d, G.711 %d, objects %d; %d frames on the wrong flow",
             equal_h264, equal_h265, g711, objs, out_of_window);
    if (verbose()) printf("  sync: %d of %d instants with everything within 300 us (worst %lld us)\n", sync_ok, syncs, worst_us);
    T_ASSERT(r, syncs >= 8 && sync_ok == syncs, "sync between video, audios and objects: %d of %d instants within 300 us (worst %lld us)", sync_ok, syncs, worst_us);
}

/* ================================================================== queda sem trafego */

typedef struct Fio { Scene* c; const Sample* am; int fv, i, key; uint64_t t0; } Fio;

/* Roda 'ms' mandando video a 30 quadros/s; depois de um PEDE_CHAVE o proximo e o quadro-chave. */
static void run_with_video(Fio* f, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u, next = wrtc_now_us();
    while (wrtc_now_us() < end)
    {
        uint64_t now = wrtc_now_us();
        if (now >= next)
        {
            Side* s = &f->c->s[0];
            int q = f->i % f->am->nq;
            if (s->request_key > f->key) { f->key = s->request_key; q = 0; f->i = 0; }
            wrtc_direct_send_frame(s->d, f->fv, f->am->q[q], f->am->tq[q], 0, now);
            f->i++;
            next += 33333;
        }
        wrtc_engine_events(f->c->m, 5);
    }
}

void test_direct_crash_without_traffic(TestResult* r)
{
    /* video do servidor pelo proxy, sem_trafego = 600 ms. Corte de 300 ms: nada muda. Cortes de
     * 1 s e 4 s (e 40 s com WRTC_TEST_LONG): os dois lados vao a SEM_TRAFEGO (600 ms depois do
     * ultimo pacote: 450 a 900 ms depois do corte) e voltam a ATIVA sozinhos (ate 1,5 s depois da volta); o video
     * continua chegando depois de cada volta e no segundo segundo ja esta no ritmo (25 ou mais); o
     * canal de controle nao cai; o cliente repete o PLI enquanto espera, mas a aplicacao recebe no
     * maximo 3 pedidos de quadro-chave por corte (1 a cada 300 ms ou 1,2 RTT); a taxa nao cai com
     * o corte (o apagao nao e congestionamento: 0,8 da de antes, ao menos, 2 s depois da volta) */
    int cuts[3] = { 1000, 4000, 40000 };
    int ncortes = getenv("WRTC_TEST_LONG") ? 3 : 2;
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = P_SRV; k.n_srv = 1;
    k.no_traffic_ms = 600;
    k.proxy = 1;
    Scene* c = scene_create(&k);
    int ok = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    int short_one = -1, silence[3][2] = { { 0 } }, run_loop[3][2] = { { 0 } }, after[3] = { 0 }, end_seg[3] = { 0 }, channel0 = -1, keys[3] = { 0 };
    uint32_t rate0[3] = { 0 }, rate1[3] = { 0 };
    long long plis[3] = { 0 };
    double det[3][2] = { { 0 } }, rec[3][2] = { { 0 } };
    if (ok)
    {
        Fio f = { c, am, 0, 0, 0, 0 };
        run_with_video(&f, 1000);
        proxy_udp_block(c->px, 1);
        run_with_video(&f, 300);
        proxy_udp_block(c->px, 0);
        run_with_video(&f, 800);
        short_one = c->s[0].without_traffic + c->cl[0].without_traffic;
        for (int k2 = 0; k2 < ncortes; k2++)
        {
            Side* l[2] = { &c->s[0], &c->cl[0] };
            int s0[2] = { l[0]->without_traffic, l[1]->without_traffic }, v0[2] = { l[0]->voltou, l[1]->voltou }, ch0 = c->s[0].request_key;
            WrtcDirectStats e0;
            wrtc_direct_stats(c->s[0].d, &e0);
            uint64_t tb = wrtc_now_us();
            proxy_udp_block(c->px, 1);
            run_with_video(&f, cuts[k2]);
            uint64_t tu = wrtc_now_us();
            proxy_udp_block(c->px, 0);
            int before = c->cl[0].nq[0], middle[4];
            for (int z = 0; z < 4; z++) { int a0 = c->cl[0].nq[0]; run_with_video(&f, 500); middle[z] = c->cl[0].nq[0] - a0; }
            after[k2] = c->cl[0].nq[0] - before;
            end_seg[k2] = middle[2] + middle[3];
            WrtcDirectStats es;
            wrtc_direct_stats(c->s[0].d, &es);
            keys[k2] = c->s[0].request_key - ch0;
            rate0[k2] = e0.rate_bps;
            rate1[k2] = es.rate_bps;
            plis[k2] = es.flows[0].plis_rx - e0.flows[0].plis_rx;
            for (int j = 0; j < 2; j++)
            {
                silence[k2][j] = l[j]->without_traffic - s0[j];
                run_loop[k2][j] = l[j]->voltou - v0[j];
                det[k2][j] = (double)(l[j]->t_without - tb) / 1000.0;
                rec[k2][j] = (double)(l[j]->t_return - tu) / 1000.0;
            }
            if (verbose())
                printf("  %d ms cut: NO_TRAFFIC in %.0f/%.0f ms (server/client), ACTIVE again in %.0f/%.0f ms; %d frames later (%d %d %d %d every 500 ms;"
                       " paced discards %lld, rate %u -> %u kbit/s, PLI %lld, keyframe requests %d)\n", cuts[k2], det[k2][0], det[k2][1], rec[k2][0], rec[k2][1],
                       after[k2], middle[0], middle[1], middle[2], middle[3], es.dropped_pacer, e0.rate_bps / 1000u, es.rate_bps / 1000u, plis[k2], keys[k2]);
        }
        channel0 = c->s[0].channel0 + c->cl[0].channel0;
    }
    scene_destroy(c, 1);
    sample_free(am);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, short_one == 0, "a 300 ms cut led to NO_TRAFFIC %d time(s)", short_one);
    for (int k2 = 0; k2 < ncortes; k2++)
        for (int j = 0; j < 2; j++)
        {
            T_ASSERT(r, silence[k2][j] == 1 && det[k2][j] >= 450 && det[k2][j] < 900, "%d ms cut, %s: NO_TRAFFIC %d time(s), in %.0f ms", cuts[k2],
                     j ? "client" : "server", silence[k2][j], det[k2][j]);
            T_ASSERT(r, run_loop[k2][j] == 1 && rec[k2][j] < 1500, "%d ms cut, %s: came back %d time(s), in %.0f ms", cuts[k2], j ? "client" : "server",
                     run_loop[k2][j], rec[k2][j]);
        }
    for (int k2 = 0; k2 < ncortes; k2++)
        T_ASSERT(r, after[k2] >= 30 && end_seg[k2] >= 25, "%d ms cut: %d frames in the 2 s after the return, %d in the second second (the video did not stabilize)", cuts[k2],
                 after[k2], end_seg[k2]);
    T_ASSERT(r, channel0 == 0, "the control channel dropped %d time(s) with UDP cut", channel0);
    for (int k2 = 0; k2 < ncortes; k2++)
        T_ASSERT(r, keys[k2] >= 1 && keys[k2] <= 3, "%d ms cut: %d keyframe requests to the application (%lld PLI)", cuts[k2], keys[k2], plis[k2]);
    for (int k2 = 0; k2 < ncortes; k2++)
        T_ASSERT(r, rate1[k2] >= rate0[k2] / 5u * 4u, "%d ms cut: the rate fell from %u to %u bit/s (the blackout counted as congestion)", cuts[k2], rate0[k2], rate1[k2]);
}

/* ================================================================== pedidos de quadro-chave */

static int frame_idr(const uint8_t* q, size_t n)
{
    WrtcUnit u[64];
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, 64);
    for (int i = 0; i < k; i++) if ((q[u[i].pos] & 0x1F) == 5) return 1;
    return 0;
}

/* Video a 30 quadros/s por 'ms'; com so_p, so os quadros que nao sao IDR (a aplicacao nao atende
 * o pedido de quadro-chave). */
static void send_video(Scene* c, const Sample* am, int* i, int only_p, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u, next = wrtc_now_us();
    while (wrtc_now_us() < end)
    {
        uint64_t now = wrtc_now_us();
        if (now >= next)
        {
            int q = *i % am->nq;
            for (int t = 0; only_p && t < am->nq && frame_idr(am->q[q], am->tq[q]); t++) q = ++(*i) % am->nq;
            wrtc_direct_send_frame(c->s[0].d, 0, am->q[q], am->tq[q], 0, now);
            (*i)++;
            next += 33333;
        }
        wrtc_engine_events(c->m, 5);
    }
}

void test_direct_requests_of_key(TestResult* r)
{
    /* rede de radio (6.8): RTT de 300 ms pelo proxy; corte de 600 ms e, depois, a aplicacao so manda
     * quadros que nao sao IDR por 3 s. O cliente espera o quadro-chave e repete o PLI a cada 200 ms;
     * a sessao passa a aplicacao no maximo um pedido a cada 300 ms ou 1,2 RTT: no maximo a metade
     * dos PLI (+1). Antes, cada PLI virava um quadro-chave: depois de uma queda no radio, cinco por
     * segundo, a fonte passava da taxa e o ritmo descartava os proprios quadros-chave */
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    int idr = 0;
    for (int q = 0; am && q < am->nq; q++) idr += frame_idr(am->q[q], am->tq[q]);
    T_ASSERT(r, am && am->nq >= 10 && idr >= 1 && idr < am->nq, "sample (%d frames, %d IDR)", am ? am->nq : 0, idr);
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = P_SRV; k.n_srv = 1;
    k.proxy = 1;
    Scene* c = scene_create(&k);
    int ok = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    int keys = -1;
    long long plis = -1;
    uint32_t rtt = 0;
    if (ok)
    {
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.delay_us = 150000;
        proxy_udp_link(c->px, 0, &e);
        proxy_udp_link(c->px, 1, &e);
        int i = 0;
        send_video(c, am, &i, 0, 2500);                      /* o RTT ja medido pelo SR/RR */
        WrtcDirectStats e0, e1;
        wrtc_direct_stats(c->s[0].d, &e0);
        int ch0 = c->s[0].request_key;
        proxy_udp_block(c->px, 1);
        send_video(c, am, &i, 1, 600);
        proxy_udp_block(c->px, 0);
        send_video(c, am, &i, 1, 3000);
        wrtc_direct_stats(c->s[0].d, &e1);
        keys = c->s[0].request_key - ch0;
        plis = e1.flows[0].plis_rx - e0.flows[0].plis_rx;
        rtt = e1.rtt_us;
        if (verbose()) printf("  RTT %u ms: %lld client PLI, %d keyframe requests passed to the application\n", rtt / 1000u, plis, keys);
    }
    scene_destroy(c, 1);
    sample_free(am);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, plis >= 6, "the client sent %lld PLI waiting for the keyframe (expected 6 or more)", plis);
    T_ASSERT(r, keys >= 2 && (long long)keys * 2 <= plis + 2, "%d keyframe requests to the application with %lld PLI (RTT %u ms)", keys, plis, rtt / 1000u);
}

/* ================================================================== retomada do canal */

static int channels_returned(Scene* c) { return c->s[0].channel1 >= c->s[0].channel0 && c->cl[0].channel1 >= c->cl[0].channel0 && c->s[0].channel0 && c->cl[0].channel0; }
static int g_expected;
static int all_msgs(Scene* c) { return c->s[0].nm >= g_expected && c->cl[0].nm >= g_expected; }

static int send_msgs(Scene* c, int from, int ate)
{
    int ok = 0;
    for (int i = from; i < ate; i++)
    {
        char t[16];
        int n = snprintf(t, sizeof t, "s%d", i);
        ok += wrtc_direct_message(c->s[0].d, t, (size_t)n) == WRTC_OK;
        n = snprintf(t, sizeof t, "c%d", i);
        ok += wrtc_direct_message(c->cl[0].d, t, (size_t)n) == WRTC_OK;
    }
    return ok;
}

static int msgs_in_order(const Side* l, char p, int n)
{
    int ok = 0;
    for (int i = 0; i < n && i < l->nm; i++)
    {
        char t[16];
        snprintf(t, sizeof t, "%c%d", p, i);
        ok += !strcmp(l->m[i], t);
    }
    return ok;
}

void test_direct_resume_channel(TestResult* r)
{
    /* com TLS (cifrado): 30 comandos em cada sentido; mais 10 e, 15 ms depois (antes de sair a
     * confirmacao, que espera 50 ms), o cliente derruba o TCP; mais 10 de cada lado com o canal
     * caido. O cliente religa sozinho (RETOMA com quantos recebeu) e cada lado manda de novo so o
     * que o outro nao recebeu. Depois o mesmo com o servidor derrubando (5 + 5). Cada lado recebe
     * os 60 do outro uma vez so e em ordem, nada fica guardado sem confirmacao; EV_CANAL 0 e 1
     * duas vezes em cada lado; retomadas = 2; o video continua chegando com o canal caido */
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.tls = 1;
    k.env_srv = P_SRV; k.n_srv = 1;
    Scene* c = scene_create(&k);
    int ok = c && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    int env = 0, fase1 = 0, stored = -1, voltou1 = 0, voltou2 = 0, video_down = 0, ord_s = 0, ord_c = 0, ns = 0, nc = 0, c0s = 0, c1s = 0, c0c = 0, c1c = 0, ret_s = 0, ret_c = 0;
    double t_return1 = 0;
    if (ok)
    {
        Fio f = { c, am, 0, 0, 0, 0 };
        env += send_msgs(c, 0, 30);
        run_with_video(&f, 200);
        env += send_msgs(c, 30, 40);
        run(c, NULL, 15);
        int before = c->cl[0].nq[0];
        uint64_t t0 = wrtc_now_us();
        wrtc_direct_diag_kill_channel(c->cl[0].d);
        env += send_msgs(c, 40, 50);
        uint64_t end = wrtc_now_us() + 4000000u;
        while (wrtc_now_us() < end && !channels_returned(c)) run_with_video(&f, 20);
        voltou1 = channels_returned(c);
        t_return1 = (double)(wrtc_now_us() - t0) / 1000.0;
        video_down = c->cl[0].nq[0] - before;
        g_expected = 50;
        fase1 = run(c, all_msgs, 2000) && c->s[0].nm == 50 && c->cl[0].nm == 50;
        env += send_msgs(c, 50, 55);
        run(c, NULL, 15);
        wrtc_direct_diag_kill_channel(c->s[0].d);
        env += send_msgs(c, 55, 60);
        end = wrtc_now_us() + 4000000u;
        while (wrtc_now_us() < end && !(c->s[0].channel1 >= 2 && c->cl[0].channel1 >= 2)) run_with_video(&f, 20);
        voltou2 = c->s[0].channel1 >= 2 && c->cl[0].channel1 >= 2;
        g_expected = 60;
        run(c, all_msgs, 3000);
        run(c, NULL, 300);                                   /* nada repetido chega depois; as confirmacoes saem */
        ord_s = msgs_in_order(&c->s[0], 'c', 60);
        ord_c = msgs_in_order(&c->cl[0], 's', 60);
        ns = c->s[0].nm;
        nc = c->cl[0].nm;
        c0s = c->s[0].channel0; c1s = c->s[0].channel1; c0c = c->cl[0].channel0; c1c = c->cl[0].channel1;
        WrtcDirectStats es, ec;
        wrtc_direct_stats(c->s[0].d, &es);
        wrtc_direct_stats(c->cl[0].d, &ec);
        ret_s = es.resumptions;
        ret_c = ec.resumptions;
        stored = es.stored + ec.stored;
        if (verbose()) printf("  first resume in %.0f ms; %d video frames with the channel down\n", t_return1, video_down);
    }
    scene_destroy(c, 1);
    sample_free(am);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, env == 120, "commands accepted %d of 120 (with the channel down they wait in the queue)", env);
    T_ASSERT(r, fase1, "after the first resume (without sending anything more) the 50 from each side did not arrive");
    T_ASSERT(r, voltou1 && voltou2 && t_return1 < 3000, "channel came back %d/%d (the first in %.0f ms)", voltou1, voltou2, t_return1);
    T_ASSERT(r, ord_s == 60 && ord_c == 60 && ns == 60 && nc == 60, "server received %d (%d in order), client %d (%d in order); expected 60", ns, ord_s, nc, ord_c);
    T_ASSERT(r, stored == 0, "%d command(s) still kept without confirmation at the end", stored);
    T_ASSERT(r, c0s == 2 && c1s == 2 && c0c == 2 && c1c == 2 && ret_s == 2 && ret_c == 2, "EV_CHANNEL server %d/%d, client %d/%d; resumes %d/%d", c0s, c1s, c0c, c1c,
             ret_s, ret_c);
    T_ASSERT(r, video_down >= 5, "only %d video frames with the channel down", video_down);
}

/* ================================================================== FEC com perda */

typedef struct ResFec { int opened, mode, frames, equal, level_max, t_level1, t_level2; uint32_t rate, announced; long long recovered, bad, repairs_env, repairs_rec, nacks, desc, given_up, plis, resends, received_count; } ResFec;

static void run_fec(int tls, int fixed, uint32_t loss_pm, int ms, uint32_t rate_max, const Sample* am, ResFec* x)
{
    static const WrtcDirectRequest S[2] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    memset(x, 0, sizeof *x);
    x->t_level1 = x->t_level2 = -1;
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = S; k.n_srv = 2;
    k.fec_srv = k.fec_cli = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    k.fixed_srv = fixed;
    k.tls = tls;
    k.proxy = 1;
    k.seed = 1234;
    k.rate_max_srv = rate_max;
    Scene* c = scene_create(&k);
    x->opened = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    if (x->opened)
    {
        /* 60 ms em cada sentido (RTT de 120 ms, como num radio): o reparo do FEC chega antes do
         * reenvio pedido pelo NACK, e o FEC e quem recupera (em loopback puro o NACK ganhava quase
         * sempre e um FEC errado passava sem ser visto) */
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.delay_us = 60000;
        proxy_udp_link(c->px, 0, &e);                       /* cliente -> servidor */
        e.loss_pm = loss_pm;
        proxy_udp_link(c->px, 1, &e);                       /* servidor -> cliente */
        uint64_t t0 = wrtc_now_us(), next = t0, end = t0 + (uint64_t)ms * 1000u, next_stats = t0;
        int i = 0;
        while (wrtc_now_us() < end)
        {
            uint64_t now = wrtc_now_us();
            if (now >= next)
            {
                wrtc_direct_send_frame(c->s[0].d, 0, am->q[i % am->nq], am->tq[i % am->nq], 0, now);
                char t[16];
                int n = snprintf(t, sizeof t, "{\"q\":%d}", i);
                wrtc_direct_send_object(c->s[0].d, 1, WRTC_OBJECT_JSON, now, t, (size_t)n);
                i++;
                next += 33333;
            }
            if (now >= next_stats)
            {
                WrtcDirectStats s;
                wrtc_direct_stats(c->s[0].d, &s);
                int nv = s.flows[0].level_fec;
                if (nv > x->level_max) x->level_max = nv;
                int ms_ = (int)((now - t0) / 1000u);
                if (nv >= 1 && x->t_level1 < 0) x->t_level1 = ms_;
                if (nv >= 2 && x->t_level2 < 0) x->t_level2 = ms_;
                next_stats += 100000;
            }
            wrtc_engine_events(c->m, 5);
        }
        /* sem perda, mais 15 quadros (contam so os da fase com perda): a perda do ultimo pacote so
         * aparece, e e pedida, quando chega um pacote depois dele */
        e.loss_pm = 0;
        proxy_udp_link(c->px, 1, &e);
        x->frames = i;
        for (int k2 = 0; k2 < 15; k2++, i++)
        {
            wrtc_direct_send_frame(c->s[0].d, 0, am->q[i % am->nq], am->tq[i % am->nq], 0, wrtc_now_us());
            run(c, NULL, 33);
        }
        run(c, NULL, 1000);
        x->equal = videos_aligned(&c->cl[0], 0, am, x->frames);
        WrtcDirectStats es, ec;
        wrtc_direct_stats(c->s[0].d, &es);
        wrtc_direct_stats(c->cl[0].d, &ec);
        x->recovered = ec.flows[0].recovered_fec + ec.flows[1].recovered_fec;
        x->bad = ec.flows[0].fec_bad + ec.flows[1].fec_bad;
        x->repairs_env = es.flows[0].repairs_env + es.flows[1].repairs_env;
        x->repairs_rec = ec.flows[0].repairs_rec + ec.flows[1].repairs_rec;
        x->nacks = ec.flows[0].nacks_tx;
        x->given_up = ec.flows[0].lost_count;
        x->plis = es.flows[0].plis_rx;
        x->resends = es.flows[0].resends;
        x->received_count = c->cl[0].nq[0];
        x->mode = es.mode;
        x->desc = es.dropped_pacer;
        x->rate = es.rate_bps;
        x->announced = c->s[0].rate;
    }
    scene_destroy(c, 1);
}

void test_direct_fec_with_loss(TestResult* r)
{
    /* video e objetos do servidor pelo proxy com perda aleatoria e 60 ms de atraso em cada sentido.
     * FEC sempre em 2-D com 5% (modo
     * cifrado): o cliente recupera pacotes pelo FEC, todo quadro chega igual e a taxa anunciada a
     * quem codifica e a do controle menos o FEC (50/65). FEC desligado com 5% (verificado): nada
     * recuperado pelo FEC (o NACK cobre) e a taxa anunciada e a do controle. Automatico com 8%
     * (verificado: o FEC cobre o pacote com o CRC): a media sobe rapido, liga so linhas em ate
     * 2,5 s e linhas e colunas em ate 5,5 s, e recupera, todos com o CRC conferindo. Automatico com
     * 8% e a taxa presa em 400 kbit/s (radio, 6.8): so linhas (o 2-D tira 23% da taxa da midia) */
    ResFec a, b, x, y;
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    run_fec(1, WRTC_DIRECT_FEC_ALWAYS_2D, 50, 2500, 0, am, &a);
    run_fec(0, WRTC_DIRECT_FEC_NEVER, 50, 2500, 0, am, &b);
    run_fec(0, WRTC_DIRECT_FEC_AUTO, 80, 6000, 0, am, &x);
    run_fec(0, WRTC_DIRECT_FEC_AUTO, 80, 5000, 400000, am, &y);
    sample_free(am);
    if (verbose())
    {
        printf("  2-D, 5%%: %d/%d identical frames, %lld recovered by FEC, %lld repairs (%lld arrived), %lld NACK\n", a.equal, a.frames, a.recovered, a.repairs_env,
               a.repairs_rec, a.nacks);
        printf("  without FEC, 5%%: %d/%d identical, %lld NACK\n", b.equal, b.frames, b.nacks);
        printf("  rate: 2-D %u of %u bps announced (%.2f); without FEC %u of %u (%.2f)\n", a.announced, a.rate, a.rate ? (double)a.announced / a.rate : 0.0,
               b.announced, b.rate, b.rate ? (double)b.announced / b.rate : 0.0);
        printf("  automatic, 8%%: rows only at %d ms, 2-D at %d ms; %d/%d identical (%lld delivered), %lld recovered (%lld with wrong CRC); paced discards %lld/%lld/%lld;"
               " given up %lld, PLI %lld, NACK %lld, retransmits %lld\n", x.t_level1, x.t_level2, x.equal, x.frames, x.received_count, x.recovered, x.bad, a.desc, b.desc, x.desc,
               x.given_up, x.plis, x.nacks, x.resends);
        printf("  automatic, 8%%, 400 kbit/s rate: max level %d (rows at %d ms); %d/%d identical, %lld recovered\n", y.level_max, y.t_level1, y.equal,
               y.frames, y.recovered);
    }
    T_ASSERT(r, a.opened && b.opened && x.opened && y.opened, "sessions %d %d %d %d", a.opened, b.opened, x.opened, y.opened);
    T_ASSERT(r, y.level_max == 1 && y.t_level1 >= 0 && y.equal == y.frames, "automatic, 400 kbit/s: max level %d (expected 1, rows only), %d of %d identical frames",
             y.level_max, y.equal, y.frames);
    T_ASSERT(r, a.recovered > 0 && a.repairs_env > 0 && a.repairs_rec > 0 && a.level_max == 2, "2-D: %lld recovered, %lld repairs sent, %lld received, level %d",
             a.recovered, a.repairs_env, a.repairs_rec, a.level_max);
    T_ASSERT(r, a.equal == a.frames && a.mode == WRTC_PROTECTION_CIPHERED, "2-D: %d of %d identical frames (mode %d)", a.equal, a.frames, a.mode);
    double ra = a.rate ? (double)a.announced / a.rate : 0, rb = b.rate ? (double)b.announced / b.rate : 0;
    T_ASSERT(r, ra > 0.65 && ra < 0.85 && rb > 0.9 && rb < 1.1, "announced rate / control rate: %.2f with 2-D (expected ~0.77), %.2f without FEC", ra, rb);
    T_ASSERT(r, b.recovered == 0 && b.repairs_env == 0 && b.level_max == 0 && b.equal == b.frames, "without FEC: %lld recovered, %lld repairs, level %d, %d of %d identical",
             b.recovered, b.repairs_env, b.level_max, b.equal, b.frames);
    T_ASSERT(r, x.t_level1 >= 0 && x.t_level1 < 2500 && x.t_level2 >= 0 && x.t_level2 < 5500 && x.recovered > 0 && x.bad == 0 && x.equal == x.frames,
             "automatic: rows at %d ms, 2-D at %d ms, %lld recovered, %lld with wrong CRC, %d of %d identical frames", x.t_level1, x.t_level2, x.recovered,
             x.bad, x.equal, x.frames);
}

/* ================================================================== fim e liberacao */

static int g_i0, g_i2;
static int states_end(Scene* c) { return c->s[g_i0].state == WRTC_DIRECT_CLOSED && c->cl[1].state == WRTC_DIRECT_CLOSED; }
static int three(Scene* c) { return c->ns == 3 && c->s[0].flows && c->s[1].flows && c->s[2].flows && c->cl[0].flows && c->cl[1].flows && c->cl[2].flows; }
static int msgs_2(Scene* c) { return c->s[g_i2].nm >= 1 && c->cl[2].nm >= 1; }
static int failed_3(Scene* c) { return c->cl[3].state == WRTC_DIRECT_FAILED; }

void test_direct_shutdown(TestResult* r)
{
    /* servidor (sem TLS) e 3 clientes. O cliente 0 fecha: a sessao dele no servidor vai a FECHADA
     * com motivo 0 (FIM). O servidor fecha a sessao do cliente 1: o cliente 1 vai a FECHADA. O
     * servidor para de escutar: a sessao 2 continua (comandos nos dois sentidos) e um cliente novo
     * falha. O motor e destruido com a sessao 2 aberta dos dois lados: nada sobra (o executor
     * confere os objetos vivos de cada tipo) */
    t_start(r);
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = P_SRV; k.n_srv = 1;
    Scene* c = scene_create(&k);
    int ok = c && c->srv;
    for (int i = 0; i < 3 && ok; i++) ok = scene_client(c, i, &k) != NULL;
    ok = ok && run(c, three, 5000);
    int end = 0, mo0 = -1, mo1 = -1, msgs = 0, fresh = 0;
    if (ok)
    {
        /* qual sessao do servidor e de qual cliente: pelo canal */
        wrtc_direct_message(c->cl[0].d, "whom", 4);
        run(c, NULL, 300);
        g_i0 = c->s[0].nm ? 0 : c->s[1].nm ? 1 : 2;
        wrtc_direct_message(c->cl[1].d, "whom", 4);
        run(c, NULL, 300);
        int i1 = -1;
        for (int i = 0; i < 3; i++) if (i != g_i0 && c->s[i].nm) i1 = i;
        g_i2 = 3 - g_i0 - (i1 < 0 ? 0 : i1);
        ok = i1 >= 0 && g_i2 >= 0 && g_i2 < 3 && g_i2 != g_i0;
    }
    if (ok)
    {
        wrtc_direct_close(c->cl[0].d);
        c->cl[0].d = NULL;
        int i1 = 3 - g_i0 - g_i2;
        wrtc_direct_close(c->s[i1].d);
        c->s[i1].d = NULL;
        end = run(c, states_end, 3000);
        mo0 = c->s[g_i0].reason;
        mo1 = c->cl[1].reason;
        wrtc_direct_close(c->s[g_i0].d);
        c->s[g_i0].d = NULL;
        wrtc_direct_server_close(c->srv);
        c->srv = NULL;
        c->s[g_i2].nm = c->cl[2].nm = 0;
        wrtc_direct_message(c->s[g_i2].d, "a", 1);
        wrtc_direct_message(c->cl[2].d, "b", 1);
        msgs = run(c, msgs_2, 2000);
        fresh = scene_client(c, 3, &k) != NULL && run(c, failed_3, 5000);
    }
    scene_destroy(c, 0);                                       /* o motor fecha o que sobrou */
    T_ASSERT(r, ok, "the three sessions did not open");
    T_ASSERT(r, end && mo0 == WRTC_DIRECT_END_NORMAL && mo1 == WRTC_DIRECT_END_NORMAL, "CLOSED on both sides %d (reasons %d and %d)", end, mo0, mo1);
    T_ASSERT(r, msgs, "with the server closed, the open session stopped exchanging commands");
    T_ASSERT(r, fresh, "a new client with the server closed did not fail");
}

/* ================================================================== caminho que segue a origem */

void test_direct_path_follows_origin(TestResult* r)
{
    /* o cliente fica atras do proxy (como atras de um NAT): o servidor comeca mandando para a porta
     * do OLA, direto, e passa a mandar para a origem do primeiro pacote valido (o proxy). Prova:
     * cortando no proxy so o sentido servidor -> cliente, o cliente vai a SEM_TRAFEGO; e volta
     * a ATIVA quando o corte acaba */
    t_start(r);
    Sample* am = sample_read(WRTC_FMT_H264);
    T_ASSERT(r, am && am->nq >= 10, "sample");
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = P_SRV; k.n_srv = 1;
    k.no_traffic_ms = 600;
    k.proxy = 1;
    k.srv_follows = 1;
    Scene* c = scene_create(&k);
    int ok = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    int silence = -1, run_loop = -1, before = 0;
    if (ok)
    {
        Fio f = { c, am, 0, 0, 0, 0 };
        run_with_video(&f, 1000);
        before = c->cl[0].without_traffic;
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.isBlocked = 1;
        proxy_udp_link(c->px, 1, &e);
        run_with_video(&f, 1500);
        silence = c->cl[0].without_traffic - before;
        e.isBlocked = 0;
        proxy_udp_link(c->px, 1, &e);
        run_with_video(&f, 1000);
        run_loop = c->cl[0].voltou;
    }
    scene_destroy(c, 1);
    sample_free(am);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, silence == 1 && run_loop == 1, "with the proxy cut in the server -> client direction: NO_TRAFFIC %d (expected 1: the server followed the source), came back %d", silence, run_loop);
}

/* ================================================================== FIM, BYE e prazo sem canal */

static Side* g_side;
static WrtcDirectState g_state;
static int state_e(Scene* c) { (void)c; return g_side->state == (int)g_state; }
static int two_closed(Scene* c) { return c->cl[2].state == WRTC_DIRECT_CLOSED && c->ns >= 3 && c->s[2].state == WRTC_DIRECT_CLOSED; }

static int open_mais(Scene* c, int i, const SceneCfg* k)
{
    int ns = c->ns;
    if (!scene_client(c, i, k)) return 0;
    uint64_t end = wrtc_now_us() + 5000000u;
    while (wrtc_now_us() < end && !(c->cl[i].flows && c->ns > ns && c->s[ns].flows)) wrtc_engine_events(c->m, 5);
    return c->cl[i].flows && c->ns > ns && c->s[ns].flows;
}

void test_direct_end_e_deadlines(TestResult* r)
{
    /* retoma_ms = 1500 nos dois lados. (a) UDP cortado no proxy e o cliente fecha: o FIM pelo canal
     * fecha a sessao do servidor (motivo 0) em menos de 1 s. (b) o cliente derruba o TCP e fecha
     * logo (sem canal): o BYE pelo RTCP fecha a do servidor (motivo 0) em menos de 1 s. (c) o
     * servidor para de escutar e derruba o canal: o cliente nao consegue religar e os dois lados
     * fecham sozinhos pelo prazo (1,5 s; um deles pelo prazo, motivo -1) */
    t_start(r);
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = P_SRV; k.n_srv = 1;
    k.proxy = 1;
    k.resume_ms = 1500;
    Scene* c = scene_create(&k);
    int ok_a = c && c->px && c->srv && open_mais(c, 0, &k);
    double ta = -1, tb = -1, tc = -1;
    int ea = 0, ma = -9, eb = 0, mb = -9, ok_b = 0, ok_c = 0, fc = 0, mc_s = -9, mc_c = -9;
    if (ok_a)
    {
        proxy_udp_block(c->px, 1);
        uint64_t t0 = wrtc_now_us();
        wrtc_direct_close(c->cl[0].d);
        c->cl[0].d = NULL;
        g_side = &c->s[0];
        g_state = WRTC_DIRECT_CLOSED;
        run(c, state_e, 3000);
        ta = (double)(wrtc_now_us() - t0) / 1000.0;
        ea = c->s[0].state;
        ma = c->s[0].reason;
        wrtc_direct_close(c->s[0].d);
        c->s[0].d = NULL;
        proxy_udp_block(c->px, 0);
        ok_b = open_mais(c, 1, &k);
    }
    if (ok_b)
    {
        run(c, NULL, 300);
        uint64_t t0 = wrtc_now_us();
        wrtc_direct_diag_kill_channel(c->cl[1].d);
        wrtc_direct_close(c->cl[1].d);
        c->cl[1].d = NULL;
        g_side = &c->s[1];
        run(c, state_e, 3000);
        tb = (double)(wrtc_now_us() - t0) / 1000.0;
        eb = c->s[1].state;
        mb = c->s[1].reason;
        wrtc_direct_close(c->s[1].d);
        c->s[1].d = NULL;
        ok_c = open_mais(c, 2, &k);
    }
    if (ok_c)
    {
        wrtc_direct_server_close(c->srv);
        c->srv = NULL;
        uint64_t t0 = wrtc_now_us();
        wrtc_direct_diag_kill_channel(c->s[2].d);
        fc = run(c, two_closed, 4000);
        tc = (double)(wrtc_now_us() - t0) / 1000.0;
        mc_s = c->s[2].reason;
        mc_c = c->cl[2].reason;
    }
    scene_destroy(c, 1);
    if (verbose()) printf("  END by the channel in %.0f ms; BYE in %.0f ms; no-channel timeout in %.0f ms (reasons %d/%d)\n", ta, tb, tc, mc_s, mc_c);
    T_ASSERT(r, ok_a && ok_b && ok_c, "sessions %d %d %d", ok_a, ok_b, ok_c);
    T_ASSERT(r, ea == WRTC_DIRECT_CLOSED && ma == WRTC_DIRECT_END_NORMAL && ta < 1000, "(a) END with UDP cut: state %d, reason %d, in %.0f ms", ea, ma, ta);
    T_ASSERT(r, eb == WRTC_DIRECT_CLOSED && mb == WRTC_DIRECT_END_NORMAL && tb < 1000, "(b) BYE without channel: state %d, reason %d, in %.0f ms", eb, mb, tb);
    T_ASSERT(r, fc && tc >= 1400 && tc < 3000 && (mc_s == -1 || mc_c == -1), "(c) no-channel timeout: closed %d in %.0f ms, reasons %d/%d", fc, tc, mc_s, mc_c);
}

/* ================================================================== amostras das ferramentas (6.7) */

#include "direct_sample.h"

static int full(Scene* c) { (void)c; return 0; }

/* A conferencia da midia real (a do direct_client contra o appserver, 6.9): quadro sem o SEI das
 * amostras e o objeto {"q","c"} com o CRC32c das NALs, no mesmo timestamp, chegando antes ou
 * depois do quadro. CRC que nao bate conta como corrompido. Sem este caso o caminho so rodava
 * fora da bateria (6.11: a conferencia sem comparar o CRC passava em todos os casos). */
void test_direct_check_media_real(TestResult* r)
{
    static const uint8_t q1[] = { 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0x10, 0, 0, 0, 1, 0x41, 0x9a, 0x02, 0x03 };
    static const uint8_t q2[] = { 0, 0, 0, 1, 0x41, 0x9a, 0x22, 0x33, 0x44, 0x55 };
    static const uint8_t q3[] = { 0, 0, 0, 1, 0x41, 0x9a, 0x66, 0x77 };
    char t[96];
    int m;
    t_start(r);
    DaCheck* c = (DaCheck*)calloc(1, sizeof *c);
    T_ASSERT(r, c != NULL, "memory");
    da_conf_init(c);
    da_conf_video(c, q1, sizeof q1, 3000, 0);                                    /* objeto depois do quadro */
    m = da_object_real(1, da_crc_nals(q1, sizeof q1), 0, t, sizeof t);
    da_conf_object(c, WRTC_OBJECT_JSON, 3000, (const uint8_t*)t, (size_t)m);
    da_conf_video(c, q2, sizeof q2, 6000, 0);                                    /* CRC trocado */
    m = da_object_real(2, da_crc_nals(q2, sizeof q2) ^ 1u, 0, t, sizeof t);
    da_conf_object(c, WRTC_OBJECT_JSON, 6000, (const uint8_t*)t, (size_t)m);
    m = da_object_real(3, da_crc_nals(q3, sizeof q3), 0, t, sizeof t);           /* objeto antes do quadro */
    da_conf_object(c, WRTC_OBJECT_JSON, 9000, (const uint8_t*)t, (size_t)m);
    da_conf_video(c, q3, sizeof q3, 9000, 0);
    DaCount ct = c->c;
    free(c);
    T_ASSERT(r, ct.video == 3 && ct.keys == 1, "frames %lld and keyframes %lld (expected 3 and 1)", ct.video, ct.keys);
    T_ASSERT(r, ct.matched == 2 && ct.corrompidos == 1, "matched %lld and corrupted %lld (expected 2 and 1)", ct.matched, ct.corrompidos);
}

void test_direct_tools_samples(TestResult* r)
{
    /* o que as ferramentas direct_server e direct_client fazem, no processo e pelo proxy (3% de
     * perda e 30 ms em cada sentido, FEC automatico): video marcado (SEI com numero e CRC,
     * preenchido ate 600 kbit/s), G.711 com bipes, um objeto por quadro e uma mensagem por
     * segundo, por 6 s. A conferencia nao acha quadro corrompido nem objeto fora do quadro, ve os
     * bipes (3 dos 5 comecos medidos, ao menos: o audio nao tem reenvio e a perda leva alguns) com defasagem bipe x video abaixo de 1 ms e as mensagens em ordem. E ela acusa o que
     * deve: um quadro com um byte trocado e um objeto com o ts_ref de outro quadro */
    static const WrtcDirectRequest S[3] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_AUDIO, WRTC_FMT_G711, 1 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    static uint8_t q[1 << 20];
    t_start(r);
    char file[600];
    snprintf(file, sizeof file, "%s/test/data/media/marked_h264_640.264", WEBRTC_ROOT);
    DaVideo* v = da_video_read(file);
    T_ASSERT(r, v && v->nq >= 30, "video marked_h264_640.264");
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = S; k.n_srv = 3;
    k.fec_srv = k.fec_cli = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    k.proxy = 1;
    k.seed = 99;
    Scene* c = scene_create(&k);
    int ok = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    DaCheck* conf = (DaCheck*)calloc(1, sizeof *conf);
    int env = 0, failures = 0, good = 0, flags_crc = 0, flags_obj = 0;
    char reason[96] = "";
    if (ok && conf)
    {
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.loss_pm = 30;
        e.delay_us = 30000;
        proxy_udp_both(c->px, &e);
        WrtcDirect* d = c->s[0].d;
        int fv = wrtc_direct_my_flow(d, 0), fa = wrtc_direct_my_flow(d, 1), fo = wrtc_direct_my_flow(d, 2);
        uint64_t t0 = wrtc_now_us(), pv = t0, pa = t0, ps = t0, end = t0 + 6000000u;
        uint32_t nv = 0, na = 0, seg = 0;
        int qa = 0;
        while (wrtc_now_us() < end)
        {
            uint64_t now = wrtc_now_us();
            while (now >= pv)
            {
                uint64_t cap = t0 + (uint64_t)nv * DA_FRAME_US;
                if (c->s[0].request_key) { c->s[0].request_key = 0; qa = da_video_next_key(v, qa); }
                int n = da_video_frame(v, qa, nv, 600000 / 8 / DA_FPS, q, sizeof q);
                env += n > 0 && wrtc_direct_send_frame(d, fv, q, (size_t)n, 0, cap) == WRTC_OK;
                char t[32];
                int m = da_object(nv, t, sizeof t);
                env += wrtc_direct_send_object(d, fo, WRTC_OBJECT_JSON, cap, t, (size_t)m) == WRTC_OK;
                nv++;
                qa = (qa + 1) % v->nq;
                pv += DA_FRAME_US;
            }
            while (now >= pa)
            {
                uint8_t b[DA_AUDIO_BYTES];
                da_audio_frame(na, b);
                env += wrtc_direct_send_frame(d, fa, b, sizeof b, 0, t0 + (uint64_t)na * DA_AUDIO_US) == WRTC_OK;
                na++;
                pa += DA_AUDIO_US;
            }
            if (now >= ps)
            {
                char t[32];
                int m = da_message(seg++, t, sizeof t);
                env += wrtc_direct_message(d, t, (size_t)m) == WRTC_OK;
                ps += 1000000u;
            }
            wrtc_engine_events(c->m, 2);
        }
        failures = (int)(nv * 2 + na + seg) - env;
        memset(&e, 0, sizeof e);
        proxy_udp_both(c->px, &e);
        run(c, full, 1500);
        /* conferencia, como a do direct_client: video, objetos, audio e mensagens recebidos */
        Side* l = &c->cl[0];
        da_conf_init(conf);
        for (int i = 0; i < l->nq[0]; i++) da_conf_video(conf, l->q[0][i].d, l->q[0][i].n, l->q[0][i].ts, l->q[0][i].cap);
        for (int i = 0; i < l->nq[2]; i++) da_conf_object(conf, l->q[2][i].ot, l->q[2][i].ts_ref, l->q[2][i].d, l->q[2][i].n);
        for (int i = 0; i < l->nq[1]; i++) da_conf_audio(conf, l->q[1][i].d, l->q[1][i].n, l->q[1][i].ts, l->q[1][i].cap);
        for (int i = 0; i < l->nm && i < MAXM; i++) da_conf_message(conf, (const uint8_t*)l->m[i], strlen(l->m[i]));
        da_conf_close(conf);
        good = da_conf_ok(conf, 1.0, reason, sizeof reason);
        if (verbose())
        {
            char j[600];
            da_conf_json(conf, j, sizeof j);
            printf("  %s\n", j);
        }
        /* a conferencia acusa: um byte trocado no meio de um quadro, e um objeto com o ts_ref de outro */
        if (l->nq[0] >= 2 && l->q[0][1].n > 100)
        {
            DaCheck* x = (DaCheck*)calloc(1, sizeof *x);
            if (x)
            {
                da_conf_init(x);
                l->q[0][1].d[l->q[0][1].n - 20] ^= 0x10;
                da_conf_video(x, l->q[0][1].d, l->q[0][1].n, l->q[0][1].ts, l->q[0][1].cap);
                da_conf_video(x, l->q[0][0].d, l->q[0][0].n, l->q[0][0].ts, l->q[0][0].cap);
                flags_crc = x->c.corrompidos == 1;
                char t[32];
                int m = da_object(x->c.first, t, sizeof t);
                da_conf_object(x, WRTC_OBJECT_JSON, l->q[0][0].ts + 3000u, (const uint8_t*)t, (size_t)m);
                flags_obj = x->c.object_wrong == 1;
                free(x);
            }
        }
    }
    DaCount ct;
    memset(&ct, 0, sizeof ct);
    if (conf) ct = conf->c;
    free(conf);
    scene_destroy(c, 1);
    da_video_free(v);
    T_ASSERT(r, ok, "the session did not open");
    T_ASSERT(r, failures == 0, "%d envios recusados", failures);
    T_ASSERT(r, good, "the check did not pass: %s", reason);
    T_ASSERT(r, ct.video >= 150 && ct.corrompidos == 0 && ct.matched >= ct.objects - ct.without_frame && ct.matched >= 150,
             "video %lld (corrupted %lld), objects %lld matched %lld without frame %lld", ct.video, ct.corrompidos, ct.objects, ct.matched, ct.without_frame);
    T_ASSERT(r, ct.bipes >= 3 && ct.pairs >= 3 && ct.skew_max_us < 1000.0, "beeps %lld, beep x video pairs %lld, max skew %.0f us", ct.bipes, ct.pairs,
             ct.skew_max_us);
    T_ASSERT(r, ct.messages >= 5 && ct.message_outside == 0, "messages %lld (out of order %lld)", ct.messages, ct.message_outside);
    T_ASSERT(r, flags_crc && flags_obj, "the check did not report the altered frame (%d) or the object outside its frame (%d)", flags_crc, flags_obj);
}

typedef struct ResBottleneck { int ok, level_max, with_fec, samples, corrompidos, frames; uint32_t rate_before, rate_end; long long probes; } ResBottleneck;

/* 2 Mbit/s e, dos 4 aos 12 s, a banda estreita; o video marcado segue a taxa anunciada (como um
 * codificador). Mede o FEC na banda estreita (a partir dos 6 s) e confere os quadros. */
static void run_bottleneck(const DaVideo* v, uint32_t narrow_bps, uint32_t loss_pm, uint32_t ge_p_ppm, uint32_t ge_r_ppm, uint32_t seed, ResBottleneck* x)
{
    static const WrtcDirectRequest S[2] = { { WRTC_DIRECT_VIDEO, WRTC_FMT_H264, 0 }, { WRTC_DIRECT_OBJECT, WRTC_FMT_OBJECT, 0 } };
    static uint8_t q[1 << 20];
    memset(x, 0, sizeof *x);
    x->level_max = -1;
    x->corrompidos = -1;
    x->probes = -1;
    SceneCfg k;
    memset(&k, 0, sizeof k);
    k.env_srv = S; k.n_srv = 2;
    k.fec_srv = k.fec_cli = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    k.proxy = 1;
    k.seed = seed;
    Scene* c = scene_create(&k);
    x->ok = c && c->px && c->srv && scene_client(c, 0, &k) && run(c, opened_ou_failed, 5000) && opened(c);
    if (x->ok)
    {
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.delay_us = 40000;
        proxy_udp_link(c->px, 0, &e);                       /* cliente -> servidor */
        e.rate_bps = 2000000;
        e.queue_ms = 300;
        e.loss_pm = loss_pm;
        e.ge_p_ppm = ge_p_ppm;
        e.ge_r_ppm = ge_r_ppm;
        proxy_udp_link(c->px, 1, &e);                       /* servidor -> cliente: o gargalo */
        WrtcDirect* d = c->s[0].d;
        int fv = wrtc_direct_my_flow(d, 0), fo = wrtc_direct_my_flow(d, 1), qa = 0, estreito = 0;
        uint64_t t0 = wrtc_now_us(), pv = t0, portrait = t0 + 6000000u, end = t0 + 12000000u;   /* a politica do FEC roda a cada RTCP (1 s) */
        uint32_t nv = 0;
        while (wrtc_now_us() < end)
        {
            uint64_t now = wrtc_now_us();
            if (!estreito && now >= t0 + 4000000u)
            {
                WrtcDirectStats es;
                wrtc_direct_stats(d, &es);
                x->rate_before = es.rate_bps;
                e.rate_bps = narrow_bps;
                proxy_udp_link(c->px, 1, &e);
                estreito = 1;
            }
            while (now >= pv)
            {
                /* como o direct_server: a taxa anunciada menos o audio, com 10% de folga */
                uint32_t rate = c->s[0].rate ? c->s[0].rate : 1000000u;
                uint32_t bps = rate > 135000u ? (rate - 80000u) / 10u * 9u : 50000u;
                if (c->s[0].request_key) { c->s[0].request_key = 0; qa = da_video_next_key(v, qa); }
                int n = da_video_frame(v, qa, nv, bps / 8u / DA_FPS, q, sizeof q);
                uint64_t cap = t0 + (uint64_t)nv * DA_FRAME_US;
                if (n > 0) wrtc_direct_send_frame(d, fv, q, (size_t)n, 0, cap);
                char t[32];
                int m = da_object(nv, t, sizeof t);
                wrtc_direct_send_object(d, fo, WRTC_OBJECT_JSON, cap, t, (size_t)m);
                nv++;
                qa = (qa + 1) % v->nq;
                pv += DA_FRAME_US;
            }
            if (now >= portrait)
            {
                WrtcDirectStats es;
                wrtc_direct_stats(d, &es);
                int level = es.flows[fv].level_fec;
                if (level > x->level_max) x->level_max = level;
                x->with_fec += level > 0;
                x->samples++;
                portrait += 100000u;
            }
            wrtc_engine_events(c->m, 2);
        }
        WrtcDirectStats es;
        wrtc_direct_stats(d, &es);
        x->rate_end = es.rate_bps;
        x->probes = es.probes;
        DaCheck* conf = (DaCheck*)calloc(1, sizeof *conf);
        if (conf)
        {
            Side* l = &c->cl[0];
            da_conf_init(conf);
            for (int i = 0; i < l->nq[0]; i++) da_conf_video(conf, l->q[0][i].d, l->q[0][i].n, l->q[0][i].ts, l->q[0][i].cap);
            da_conf_close(conf);
            x->corrompidos = (int)conf->c.corrompidos;
            x->frames = (int)conf->c.video;
            free(conf);
        }
    }
    scene_destroy(c, 1);
}

void test_direct_fec_outside_of_bottleneck(TestResult* r)
{
    /* rede de radio (6.8): 2 Mbit/s e, dos 4 aos 12 s, banda estreita (fila de 300 ms), 40 ms em
     * cada sentido; o video segue a taxa anunciada. Duas quedas: a do perfil banda (300 kbit/s, 1% de
     * perda: a fila transborda e a perda media passa de 5%) e a do perfil radio (500 kbit/s, perda
     * leve em rajada: a sobrecarga volta de tempos em tempos). Nas duas, a perda vem junto com
     * congestionamento e o reparo so disputaria a banda que falta: o FEC automatico fica desligado
     * na banda estreita (antes ligava as linhas). Nada chega corrompido, e a sessao manda as sondas
     * que o controle pede depois da queda grande */
    t_start(r);
    char file[600];
    snprintf(file, sizeof file, "%s/test/data/media/marked_h264_640.264", WEBRTC_ROOT);
    DaVideo* v = da_video_read(file);
    T_ASSERT(r, v && v->nq >= 30, "video marked_h264_640.264");
    ResBottleneck b, g;
    run_bottleneck(v, 300000, 10, 0, 0, 77, &b);
    run_bottleneck(v, 500000, 0, 5000, 300000, 78, &g);
    da_video_free(v);
    if (verbose())
        for (int k = 0; k < 2; k++)
        {
            const ResBottleneck* x = k ? &g : &b;
            printf("  %s: rate %u -> %u kbit/s; FEC on in %d of %d samples on the narrow band (max level %d); %d frames, %d corrupted; %lld probes\n",
                   k ? "2 Mbit/s -> 500 kbit/s, light bursty loss" : "2 Mbit/s -> 300 kbit/s, 1% loss", x->rate_before / 1000u, x->rate_end / 1000u, x->with_fec,
                   x->samples, x->level_max, x->frames, x->corrompidos, x->probes);
        }
    T_ASSERT(r, b.ok && g.ok, "the session did not open (%d %d)", b.ok, g.ok);
    T_ASSERT(r, b.samples > 50 && b.level_max == 0, "300 kbit/s: FEC on in %d of %d samples on the narrow band (max level %d; expected off)", b.with_fec,
             b.samples, b.level_max);
    T_ASSERT(r, g.samples > 50 && g.level_max == 0, "500 kbit/s with bursts: FEC on in %d of %d samples on the narrow band (max level %d; expected off)",
             g.with_fec, g.samples, g.level_max);
    T_ASSERT(r, b.frames > 100 && b.corrompidos == 0 && g.frames > 100 && g.corrompidos == 0, "frames %d and %d, corrupted %d and %d", b.frames, g.frames, b.corrompidos,
             g.corrompidos);
    T_ASSERT(r, b.probes >= 1 && g.probes >= 1, "%lld and %lld probe packets after the big bandwidth drop (the session sends those the control asks for)", b.probes, g.probes);
}
