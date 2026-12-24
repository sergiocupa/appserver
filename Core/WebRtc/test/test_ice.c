//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Ice (etapa 2.4): agente ICE (RFC 8445 / 8838 / 7675).
//
//  A maior parte roda numa rede simulada em memoria, com relogio virtual: dois agentes nossos
//  (A e B), latencia de 20 ms, perda por sorteio deterministico, NAT opcional (mapeamento
//  independente do destino e filtro dependente do endereco: so entra quem ja recebeu algo),
//  bloqueio do caminho direto, servidor STUN e o servidor TURN minimo dos testes. A
//  sinalizacao (credenciais e candidatos) tambem passa pela simulacao, com atraso ajustavel.
//  O ultimo caso usa sockets UDP reais em loopback.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_turn_server.h"
#include "test_util.h"
#include "ice/wrtc_ice.h"
#include "stun/wrtc_stun.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG          1000000ULL
#define MS           1000ULL
#define MAX_PACKETS  1024
#define MAX_SIGNALS   256
#define MAX_CAPTURE  600
#define MAX_BASES_S  3
#define MAX_LOG      64

enum { S_CAND = 0, S_END, S_CRED };

typedef struct Packet { uint64_t when, seq; WrtcAddress from, to; int n; uint8_t d[1600]; } Packet;
typedef struct Signal { uint64_t when, seq; int to, type; WrtcSdpCandidate c; char ufrag[65], pwd[129]; } Signal;
typedef struct Capture { uint64_t when; int in, base; WrtcAddress to; int n; uint8_t d[320]; } Capture;

typedef struct In
{
    WrtcIceAgent* ag;
    WrtcAddress   base[MAX_BASES_S];
    int            n_bases;
    int            nat;
    WrtcAddress   publico;
    WrtcAddress   releasedCount[32];
    int            n_lib;
    int            mdns, silent, without_end, without_cand;
    uint64_t       delay_signal;
    WrtcIceState  state_log[MAX_LOG];
    uint64_t       when_log[MAX_LOG];
    int            n_log;
    int            selections, papeis, fins;
    int            data_n;
    uint8_t        data[1600];
    size_t         data_tam;
    WrtcAddress   data_of;
} In;

typedef struct Sim
{
    uint64_t     now, seq;
    In           in[2];
    ServTurn*    turn;
    WrtcAddress stun, turn_end, relay;
    Packet*      queue;
    int          nf;
    Signal*       signals;
    int          ns;
    Capture*     cap;
    int          ncap;
    int          loss_pct;
    uint32_t     seed, seed_initial;
    int          block_direct, block_all;
    uint64_t     latency;
    int          spins;                      /* prazo vencido que nao andou: laco girando a toa */
    int          lost_count, filtered, blockedList, without_destination;
} Sim;

typedef struct Options
{
    int      ctl[2];
    uint64_t tb[2];
    int      nat[2], n_bases[2];
    int      stun, turn_a, mdns_a, block_direct, loss_pct;
    uint32_t seed;
    uint64_t delay_cred_a;                  /* A recebe as credenciais de B (a resposta) depois disto */
    uint64_t delay_signal[2];
    int      without_end[2], without_cand[2];
} Options;

static Options default_value(void)
{
    Options o;
    memset(&o, 0, sizeof o);
    o.ctl[0] = 1;
    o.n_bases[0] = o.n_bases[1] = 1;
    return o;
}

/* ------------------------------------------------------------------ rede */

static uint32_t draw(Sim* s) { s->seed = s->seed * 1103515245u + 12345u; return (s->seed >> 8) & 0xFFFFFF; }

static int is_in(const Sim* s, const WrtcAddress* e, int j)
{
    const In* in = &s->in[j];
    if (in->nat) return wrtc_address_equal(e, &in->publico);
    for (int b = 0; b < in->n_bases; b++) if (wrtc_address_equal(e, &in->base[b])) return 1;
    return 0;
}

static void put(Sim* s, const WrtcAddress* from, const WrtcAddress* to, const uint8_t* d, int n)
{
    if (s->loss_pct && (int)(draw(s) % 100) < s->loss_pct) { s->lost_count++; return; }
    if (s->nf == MAX_PACKETS || n > 1600 || n <= 0) { s->lost_count++; return; }
    Packet* p = &s->queue[s->nf++];
    p->when = s->now + s->latency;
    p->seq = s->seq++;
    p->from = *from;
    p->to = *to;
    p->n = n;
    memcpy(p->d, d, (size_t)n);
}

static void do_send(Sim* s, int i, int base, const WrtcAddress* to, const uint8_t* d, int n)
{
    In* in = &s->in[i];
    if (s->ncap < MAX_CAPTURE)
    {
        Capture* c = &s->cap[s->ncap++];
        c->when = s->now;
        c->in = i;
        c->base = base;
        c->to = *to;
        c->n = n;
        memcpy(c->d, d, (size_t)(n < 320 ? n : 320));
    }
    WrtcAddress from = in->nat ? in->publico : in->base[base];
    if (in->nat)
    {
        int ja = 0;
        for (int k = 0; k < in->n_lib; k++) if (wrtc_address_same_ip(&in->releasedCount[k], to)) ja = 1;
        if (!ja && in->n_lib < 32) in->releasedCount[in->n_lib++] = *to;
    }
    if (in->silent) { s->lost_count++; return; }
    if (s->block_all || (s->block_direct && is_in(s, to, 1 - i))) { s->blockedList++; return; }
    put(s, &from, to, d, n);
}

static void drain_turn(Sim* s)
{
    uint8_t buf[1600];
    WrtcAddress d;
    int pc, n;
    while ((n = serv_turn_output(s->turn, &d, &pc, buf, sizeof buf)) > 0) put(s, pc ? &s->turn_end : &s->relay, &d, buf, n);
}

static void register_state(In* in, WrtcIceState e, uint64_t now)
{
    if (in->n_log < MAX_LOG) { in->state_log[in->n_log] = e; in->when_log[in->n_log] = now; in->n_log++; }
}

static Signal* new_signal(Sim* s, int to, int type, uint64_t when)
{
    if (s->ns == MAX_SIGNALS) return NULL;
    Signal* g = &s->signals[s->ns++];
    memset(g, 0, sizeof *g);
    g->to = to;
    g->type = type;
    g->when = when;
    g->seq = s->seq++;
    return g;
}

static void handles_event(Sim* s, int i, const WrtcIceEvent* ev)
{
    In* in = &s->in[i];
    switch (ev->type)
    {
        case WRTC_ICE_EV_CANDIDATE:
        {
            if (in->without_cand) break;
            Signal* g = new_signal(s, 1 - i, S_CAND, s->now + in->delay_signal);
            if (!g) break;
            wrtc_ice_local_candidate(in->ag, ev->idx, &g->c);
            if (in->mdns && strcmp(g->c.type, "host") == 0) strcpy(g->c.address, "1f2e3d4c-5b6a-4789-9abc-def012345678.local");
            break;
        }
        case WRTC_ICE_EV_END_OF_CANDIDATES:
            in->fins++;
            if (!in->without_end) new_signal(s, 1 - i, S_END, s->now + in->delay_signal);
            break;
        case WRTC_ICE_EV_STATE: register_state(in, ev->state, s->now); break;
        case WRTC_ICE_EV_SELECTED: in->selections++; break;
        case WRTC_ICE_EV_ROLE: in->papeis++; break;
        default: break;
    }
}

static void drain_in(Sim* s, int i)
{
    uint8_t buf[1600];
    WrtcAddress d;
    WrtcIceEvent ev;
    int base, n;
    while ((n = wrtc_ice_next_send(s->in[i].ag, &base, &d, buf, sizeof buf)) > 0) do_send(s, i, base, &d, buf, n);
    while (wrtc_ice_next_event(s->in[i].ag, &ev)) handles_event(s, i, &ev);
}

static void deliver(Sim* s, const Packet* p)
{
    if (wrtc_address_equal(&p->to, &s->stun))
    {
        WrtcStunMsg m;
        uint8_t buf[128];
        WrtcStunWriter w;
        if (wrtc_stun_read(&m, p->d, (size_t)p->n) != WRTC_OK || m.cls != WRTC_STUN_REQUEST) return;
        wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_SUCCESS, m.tid);
        wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &p->from);
        int n = wrtc_stun_close(&w, NULL, 0, 1);
        if (n > 0) put(s, &s->stun, &p->from, buf, n);
        return;
    }
    if (s->turn && wrtc_address_equal(&p->to, &s->turn_end)) { serv_turn_of_client(s->turn, &p->from, p->d, (size_t)p->n, s->now); drain_turn(s); return; }
    if (s->turn && wrtc_address_equal(&p->to, &s->relay)) { serv_turn_of_par(s->turn, &p->from, p->d, (size_t)p->n, s->now); drain_turn(s); return; }
    for (int j = 0; j < 2; j++)
    {
        In* in = &s->in[j];
        int b = -1;
        if (in->nat) { if (wrtc_address_equal(&p->to, &in->publico)) b = 0; }
        else for (int k = 0; k < in->n_bases; k++) if (wrtc_address_equal(&p->to, &in->base[k])) b = k;
        if (b < 0) continue;
        if (in->nat)
        {
            int ok = 0;
            for (int k = 0; k < in->n_lib; k++) if (wrtc_address_same_ip(&in->releasedCount[k], &p->from)) ok = 1;
            if (!ok) { s->filtered++; return; }
        }
        WrtcIceEvent ev;
        if (wrtc_ice_receive(in->ag, b, &p->from, p->d, (size_t)p->n, s->now, &ev) == WRTC_OK && ev.type == WRTC_ICE_EV_DATA)
        {
            in->data_n++;
            in->data_tam = ev.n < sizeof in->data ? ev.n : sizeof in->data;
            memcpy(in->data, ev.data, in->data_tam);
            in->data_of = ev.origin;
        }
        return;
    }
    s->without_destination++;                                       /* endereco privado de outra rede, por exemplo */
}

static int apply_signals(Sim* s)
{
    int done = 0;
    for (;;)
    {
        int k = -1;
        for (int i = 0; i < s->ns; i++)
            if (s->signals[i].when <= s->now && (k < 0 || s->signals[i].seq < s->signals[k].seq)) k = i;
        if (k < 0) return done;
        Signal g = s->signals[k];
        memmove(&s->signals[k], &s->signals[k + 1], (size_t)(s->ns - k - 1) * sizeof(Signal));
        s->ns--;
        WrtcIceAgent* ag = s->in[g.to].ag;
        if (g.type == S_CAND) wrtc_ice_add_remote(ag, &g.c, s->now);
        else if (g.type == S_END) wrtc_ice_end_of_remote_candidates(ag);
        else wrtc_ice_remote_credentials(ag, g.ufrag, g.pwd, s->now);
        done = 1;
    }
}

static int packet_expired(const Sim* s)
{
    int k = -1;
    for (int i = 0; i < s->nf; i++)
    {
        const Packet* p = &s->queue[i];
        if (p->when > s->now) continue;
        if (k < 0 || p->when < s->queue[k].when || (p->when == s->queue[k].when && p->seq < s->queue[k].seq)) k = i;
    }
    return k;
}

static void of_step(Sim* s)
{
    static Packet p;                                        /* um por vez; fora da pilha */
    for (int run_loop = 0; run_loop < 1000; run_loop++)
    {
        int touched = 0;
        for (int i = 0; i < 2; i++) { wrtc_ice_tick(s->in[i].ag, s->now); drain_in(s, i); }
        if (apply_signals(s)) touched = 1;
        for (int k = packet_expired(s); k >= 0; k = packet_expired(s))
        {
            p = s->queue[k];
            s->queue[k] = s->queue[--s->nf];
            deliver(s, &p);
            drain_in(s, 0);
            drain_in(s, 1);
            touched = 1;
        }
        if (!touched) break;
    }
}

typedef int (*Condition)(Sim* s);

/* Roda ate 'limite' (absoluto) ou ate a condicao valer, pulando de prazo em prazo. */
static int run_ate(Sim* s, uint64_t limit, Condition cond)
{
    of_step(s);
    while (s->now < limit)
    {
        if (cond && cond(s)) return 1;
        uint64_t t = limit;
        for (int i = 0; i < 2; i++)
        {
            uint64_t q = wrtc_ice_deadline(s->in[i].ag);
            if (q <= s->now) { s->spins++; q = s->now + MS; }
            if (q < t) t = q;
        }
        for (int i = 0; i < s->nf; i++) if (s->queue[i].when < t) t = s->queue[i].when;
        for (int i = 0; i < s->ns; i++) if (s->signals[i].when < t) t = s->signals[i].when;
        if (t <= s->now) t = s->now + MS;
        s->now = t;
        of_step(s);
    }
    return cond ? cond(s) : 1;
}

static int connectedCount(Sim* s)
{
    return wrtc_ice_state(s->in[0].ag) == WRTC_ICE_CONNECTED && wrtc_ice_state(s->in[1].ag) == WRTC_ICE_CONNECTED;
}

static int any_failed(Sim* s)
{
    return wrtc_ice_state(s->in[0].ag) == WRTC_ICE_FAILED || wrtc_ice_state(s->in[1].ag) == WRTC_ICE_FAILED;
}

static int the_two_failed(Sim* s)
{
    return wrtc_ice_state(s->in[0].ag) == WRTC_ICE_FAILED && wrtc_ice_state(s->in[1].ag) == WRTC_ICE_FAILED;
}

static uint64_t when_state(const In* in, WrtcIceState e)
{
    for (int k = 0; k < in->n_log; k++) if (in->state_log[k] == e) return in->when_log[k];
    return 0;
}

static int passed_per(const In* in, WrtcIceState e) { return when_state(in, e) != 0; }

/* Resumo dos dois agentes para a mensagem de falha. */
static const char* diag(const Sim* s)
{
    static char b[400];
    const WrtcIceCounters* a = wrtc_ice_counters(s->in[0].ag);
    const WrtcIceCounters* c = wrtc_ice_counters(s->in[1].ag);
    snprintf(b, sizeof b, "t=%llums A[st %d ctl %d snd %d ret %d ok %d err %d nom %d failed %d] B[st %d ctl %d snd %d ret %d ok %d err %d nom %d failed %d] lost %d",
             (unsigned long long)(s->now / MS),
             (int)wrtc_ice_state(s->in[0].ag), wrtc_ice_controlando(s->in[0].ag), a->checks_sent, a->retransmissions, a->respostas_ok, a->respostas_error, a->nominations, a->pairs_failed,
             (int)wrtc_ice_state(s->in[1].ag), wrtc_ice_controlando(s->in[1].ag), c->checks_sent, c->retransmissions, c->respostas_ok, c->respostas_error, c->nominations, c->pairs_failed,
             s->lost_count);
    return b;
}

static int in_send(Sim* s, int i, const char* txt)
{
    WrtcIceRoute route;
    uint8_t tmp[1600];
    int rc = wrtc_ice_send(s->in[i].ag, txt, strlen(txt), tmp, sizeof tmp, &route);
    if (rc != WRTC_OK) return rc;
    do_send(s, i, route.base, &route.destination, route.data, (int)route.n);
    return WRTC_OK;
}

static int received(const In* in, const char* txt)
{
    return in->data_tam == strlen(txt) && memcmp(in->data, txt, in->data_tam) == 0;
}

static void sim_destroy(Sim* s)
{
    if (!s) return;
    for (int i = 0; i < 2; i++) wrtc_ice_destroy(s->in[i].ag);
    serv_turn_destroy(s->turn);
    free(s->queue);
    free(s->signals);
    free(s->cap);
    free(s);
}

static Sim* sim_create(const Options* o)
{
    Sim* s = (Sim*)calloc(1, sizeof(Sim));
    if (!s) return NULL;
    s->queue = (Packet*)calloc(MAX_PACKETS, sizeof(Packet));
    s->signals = (Signal*)calloc(MAX_SIGNALS, sizeof(Signal));
    s->cap = (Capture*)calloc(MAX_CAPTURE, sizeof(Capture));
    if (!s->queue || !s->signals || !s->cap) { sim_destroy(s); return NULL; }
    s->now = 1 * SEG;
    s->latency = 20 * MS;
    s->loss_pct = o->loss_pct;
    s->seed = s->seed_initial = o->seed ? o->seed : 1;
    s->block_direct = o->block_direct;
    wrtc_address_from_text(&s->stun, "198.51.100.50", 3478);
    wrtc_address_from_text(&s->turn_end, "198.51.100.1", 3478);
    wrtc_address_from_text(&s->relay, "198.51.100.1", 49152);
    for (int i = 0; i < 2; i++)
    {
        In* in = &s->in[i];
        in->nat = o->nat[i];
        in->n_bases = o->n_bases[i] > 0 && o->n_bases[i] <= MAX_BASES_S && !in->nat ? o->n_bases[i] : 1;
        in->delay_signal = o->delay_signal[i];
        in->mdns = i == 0 && o->mdns_a;
        in->without_end = o->without_end[i];
        in->without_cand = o->without_cand[i];
        const char* ip = i == 0 ? (in->nat ? "10.0.0.1" : "192.0.2.1") : (in->nat ? "10.1.0.1" : "192.0.2.2");
        for (int b = 0; b < in->n_bases; b++) wrtc_address_from_text(&in->base[b], ip, (uint16_t)((i == 0 ? 5000 : 6000) + b));
        if (in->nat) wrtc_address_from_text(&in->publico, i == 0 ? "203.0.113.1" : "203.0.113.2", (uint16_t)(i == 0 ? 40000 : 41000));
        WrtcIceConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.controlando = o->ctl[i];
        cfg.tiebreaker = o->tb[i];
        in->ag = wrtc_ice_create(&cfg);
        if (!in->ag) { sim_destroy(s); return NULL; }
        for (int b = 0; b < in->n_bases; b++) wrtc_ice_add_base(in->ag, &in->base[b]);
        if (o->stun) wrtc_ice_server_stun(in->ag, &s->stun);
    }
    if (o->turn_a)
    {
        s->turn = serv_turn_create(&s->turn_end, &s->relay, "example.org", "ana", "segredo");
        wrtc_ice_server_turn(s->in[0].ag, &s->turn_end, "ana", "segredo");
    }
    /* JSEP: B conhece as credenciais de A pela oferta; A conhece as de B pela resposta */
    wrtc_ice_remote_credentials(s->in[1].ag, wrtc_ice_ufrag(s->in[0].ag), wrtc_ice_pwd(s->in[0].ag), s->now);
    if (o->delay_cred_a)
    {
        Signal* g = new_signal(s, 0, S_CRED, s->now + o->delay_cred_a);
        strcpy(g->ufrag, wrtc_ice_ufrag(s->in[1].ag));
        strcpy(g->pwd, wrtc_ice_pwd(s->in[1].ag));
    }
    else wrtc_ice_remote_credentials(s->in[0].ag, wrtc_ice_ufrag(s->in[1].ag), wrtc_ice_pwd(s->in[1].ag), s->now);
    for (int i = 0; i < 2; i++) wrtc_ice_gather(s->in[i].ag, s->now);
    return s;
}

typedef void (*BodySim)(TestResult* r, Sim* s);

static void with_sim(TestResult* r, const Options* o, BodySim body)
{
    t_start(r);
    Sim* s = sim_create(o);
    T_ASSERT(r, s != NULL, "create the simulation");
    body(r, s);
    sim_destroy(s);
}

/* Mensagem STUN capturada de 'no' para 'para' (o k-esimo pedido que casa com o filtro). */
static int capture_stun(const Sim* s, int in, int cls, int with_use, int k, WrtcStunMsg* m)
{
    for (int i = 0; i < s->ncap; i++)
    {
        const Capture* c = &s->cap[i];
        if (c->in != in || c->n > 320) continue;
        if (wrtc_stun_read(m, c->d, (size_t)c->n) != WRTC_OK || m->metodo != WRTC_STUN_BINDING || m->cls != cls) continue;
        if (with_use >= 0 && wrtc_stun_has(m, WRTC_STUN_A_USE_CANDIDATE) != with_use) continue;
        if (k-- == 0) return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ formulas */

static void body_formulas(TestResult* r, WrtcIceAgent* x, WrtcIceAgent* y)
{
    WrtcAddress e;
    WrtcSdpCandidate c0, c1, c2;
    WrtcIceEvent ev;
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_HOST, 65535, 1) == 2130706431u, "host: (126<<24)|(65535<<8)|255 = 2130706431");
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_PRFLX, 65535, 1) == 1862270975u, "prflx: 110");
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_SRFLX, 65535, 1) == 1694498815u, "srflx: 100");
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_RELAY, 65535, 1) == 16777215u, "relay: 0");
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_HOST, 65535, 2) == 2130706430u, "componente 2 tira 1");
    T_ASSERT(r, wrtc_ice_priority(WRTC_ICE_HOST, 0, 1) == 2113929471u, "preferencia local 0");
    T_ASSERT(r, wrtc_ice_pair_priority(1, 2) == 4294967300ULL && wrtc_ice_pair_priority(2, 1) == 4294967301ULL,
             "par: 2^32*MIN + 2*MAX + (G>D)");
    uint64_t gd = wrtc_ice_pair_priority(2130706431u, 1694498815u);
    T_ASSERT(r, gd == ((uint64_t)1694498815u << 32) + 2ULL * 2130706431u + 1, "par host/srflx");
    T_ASSERT(r, gd - wrtc_ice_pair_priority(1694498815u, 2130706431u) == 1, "swapping G and D changes only the last bit");

    /* credenciais: 8 e 24 caracteres ice-char (RFC 8839 5.4 pede >= 4 e >= 22), diferentes por agente */
    const char* u = wrtc_ice_ufrag(x);
    const char* p = wrtc_ice_pwd(x);
    T_ASSERT(r, strlen(u) == 8 && strlen(p) == 24, "sizes ufrag %zu pwd %zu", strlen(u), strlen(p));
    for (const char* q = p; *q; q++)
        if (!((*q >= 'A' && *q <= 'Z') || (*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9') || *q == '+' || *q == '/'))
            T_ASSERT(r, 0, "character outside ice-char: %c", *q);
    T_ASSERT(r, strcmp(u, wrtc_ice_ufrag(y)) != 0 && strcmp(p, wrtc_ice_pwd(y)) != 0, "different agents, different credentials");
    T_ASSERT(r, wrtc_ice_remote_credentials(x, "abc", "1234567890123456789012", 0) == WRTC_ERROR_FORMAT, "short ufrag");
    T_ASSERT(r, wrtc_ice_remote_credentials(x, "abcd", "123456789012345678901", 0) == WRTC_ERROR_FORMAT, "short pwd");

    /* host por base: preferencia local cai por base; fundacao depende so do IP da base */
    wrtc_address_from_text(&e, "192.0.2.1", 5000);
    T_ASSERT(r, wrtc_ice_add_base(x, &e) == 0, "base 0");
    wrtc_address_from_text(&e, "192.0.2.1", 5001);
    T_ASSERT(r, wrtc_ice_add_base(x, &e) == 1, "base 1");
    wrtc_address_from_text(&e, "192.0.2.9", 5000);
    T_ASSERT(r, wrtc_ice_add_base(x, &e) == 2, "base 2");
    T_ASSERT(r, wrtc_ice_gather(x, 0) == WRTC_OK && wrtc_ice_gathering_done(x), "gathering without servers ends immediately");
    T_ASSERT(r, wrtc_ice_add_base(x, &e) == WRTC_ERROR_STATE, "base after gathering");
    T_ASSERT(r, wrtc_ice_n_locais(x) == 3, "3 hosts");
    wrtc_ice_local_candidate(x, 0, &c0);
    wrtc_ice_local_candidate(x, 1, &c1);
    wrtc_ice_local_candidate(x, 2, &c2);
    T_ASSERT(r, strcmp(c0.type, "host") == 0 && strcmp(c0.transport, "udp") == 0 && c0.component == 1 &&
             strcmp(c0.address, "192.0.2.1") == 0 && c0.port == 5000 && c0.priority == 2130706431u, "host candidate of base 0");
    T_ASSERT(r, c1.priority == 2130706175u, "base 1: preferencia 65534 -> %u", c1.priority);
    T_ASSERT(r, strcmp(c0.foundation, c1.foundation) == 0, "same base IP: same foundation");
    T_ASSERT(r, strcmp(c0.foundation, c2.foundation) != 0, "different base IP: different foundation");
    char line[300];
    WrtcSdpCandidate run_loop;
    T_ASSERT(r, wrtc_sdp_candidate_write(&c0, line, sizeof line) > 0, "the candidate becomes an SDP line");
    T_ASSERT(r, wrtc_sdp_candidate_read(line, &run_loop) == WRTC_OK && run_loop.priority == c0.priority && run_loop.port == 5000 &&
             strcmp(run_loop.foundation, c0.foundation) == 0, "and the line comes back identical through the SDP reader: %s", line);
    int cand = 0, end = 0;
    while (wrtc_ice_next_event(x, &ev))
    {
        if (ev.type == WRTC_ICE_EV_CANDIDATE) cand++;
        if (ev.type == WRTC_ICE_EV_END_OF_CANDIDATES) end++;
    }
    T_ASSERT(r, cand == 3 && end == 1, "events: 3 candidates and 1 end (%d, %d)", cand, end);
}

void test_ice_priority_e_foundation(TestResult* r)
{
    t_start(r);
    WrtcIceAgent* x = wrtc_ice_create(NULL);
    WrtcIceAgent* y = wrtc_ice_create(NULL);
    if (x && y) body_formulas(r, x, y);
    else t_failf(r, __FILE__, __LINE__, "create agents");
    wrtc_ice_destroy(x);
    wrtc_ice_destroy(y);
}

/* ------------------------------------------------------------------ mensagens */

static void body_messages(TestResult* r, Sim* s)
{
    WrtcStunMsg m, resp;
    char txt[200], expected[200];
    uint64_t tb = 0;
    WrtcAddress e;
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    WrtcIceAgent* A = s->in[0].ag;
    WrtcIceAgent* B = s->in[1].ag;

    int i = capture_stun(s, 0, WRTC_STUN_REQUEST, 0, 0, &m);
    T_ASSERT(r, i >= 0, "A's check captured");
    T_ASSERT(r, wrtc_address_equal(&s->cap[i].to, &s->in[1].base[0]), "goes to B's host");
    snprintf(expected, sizeof expected, "%s:%s", wrtc_ice_ufrag(B), wrtc_ice_ufrag(A));
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, txt, sizeof txt) == WRTC_OK && strcmp(txt, expected) == 0,
             "USERNAME = B's ufrag ':' A's ufrag (%s)", txt);
    uint32_t prio = 0;
    T_ASSERT(r, wrtc_stun_u32(&m, WRTC_STUN_A_PRIORITY, &prio) == WRTC_OK && prio == 1862270975u, "PRIORITY of prflx: %u", prio);
    T_ASSERT(r, wrtc_stun_u64(&m, WRTC_STUN_A_ICE_CONTROLLING, &tb) == WRTC_OK && tb == 0xA11CE0001ULL, "ICE-CONTROLLING with the tie-breaker");
    T_ASSERT(r, !wrtc_stun_has(&m, WRTC_STUN_A_ICE_CONTROLLED), "without ICE-CONTROLLED");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, wrtc_ice_pwd(B), strlen(wrtc_ice_pwd(B))) == WRTC_OK, "MI with B's password");
    T_ASSERT(r, m.has_fingerprint, "FINGERPRINT");

    /* a resposta de B a esse pedido */
    int k = 0, j;
    for (;;)
    {
        j = capture_stun(s, 1, WRTC_STUN_SUCCESS, -1, k++, &resp);
        if (j < 0 || memcmp(resp.tid, m.tid, 12) == 0) break;
    }
    T_ASSERT(r, j >= 0, "B answered the check");
    T_ASSERT(r, wrtc_stun_address(&resp, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &e) == WRTC_OK && wrtc_address_equal(&e, &s->in[0].base[0]),
             "XOR-MAPPED-ADDRESS = A's address");
    T_ASSERT(r, wrtc_stun_check_integrity(&resp, wrtc_ice_pwd(B), strlen(wrtc_ice_pwd(B))) == WRTC_OK && resp.has_fingerprint,
             "answer with MI (B's password) and FINGERPRINT");

    /* nomeacao: A manda USE-CANDIDATE; B nunca manda */
    T_ASSERT(r, capture_stun(s, 0, WRTC_STUN_REQUEST, 1, 0, &m) >= 0, "A nominated with USE-CANDIDATE");
    T_ASSERT(r, capture_stun(s, 1, WRTC_STUN_REQUEST, 1, 0, &m) < 0, "B (controlled) never uses USE-CANDIDATE");

    /* as verificacoes de B: ICE-CONTROLLED e a senha de A */
    T_ASSERT(r, capture_stun(s, 1, WRTC_STUN_REQUEST, 0, 0, &m) >= 0, "B tambem verificou");
    T_ASSERT(r, wrtc_stun_u64(&m, WRTC_STUN_A_ICE_CONTROLLED, &tb) == WRTC_OK && tb == 0xB0B0002ULL, "ICE-CONTROLLED with B's tie-breaker");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, wrtc_ice_pwd(A), strlen(wrtc_ice_pwd(A))) == WRTC_OK, "MI with A's password");
}

void test_ice_messages_of_check(TestResult* r)
{
    Options o = default_value();
    o.tb[0] = 0xA11CE0001ULL;
    o.tb[1] = 0xB0B0002ULL;
    with_sim(r, &o, body_messages);
}

/* ------------------------------------------------------------------ conexao por host */

static void check_connection(TestResult* r, Sim* s, const char* mode)
{
    WrtcIceParInfo pa, pb;
    T_ASSERT(r, wrtc_ice_selected_pair(s->in[0].ag, &pa) == WRTC_OK && wrtc_ice_selected_pair(s->in[1].ag, &pb) == WRTC_OK, "%s: pairs", mode);
    T_ASSERT(r, in_send(s, 0, "from A to B") == WRTC_OK && in_send(s, 1, "from B to A") == WRTC_OK, "%s: send", mode);
    run_ate(s, s->now + 200 * MS, NULL);
    T_ASSERT(r, received(&s->in[1], "from A to B") && received(&s->in[0], "from B to A"), "%s: data in both directions", mode);
    T_ASSERT(r, s->spins == 0, "%s: the deadline never stayed expired without moving (spins %d)", mode, s->spins);
}

static void body_host(TestResult* r, Sim* s)
{
    WrtcIceParInfo pa, pb;
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect by host (A %d, B %d)", (int)wrtc_ice_state(s->in[0].ag), (int)wrtc_ice_state(s->in[1].ag));
    uint64_t t = (when_state(&s->in[0], WRTC_ICE_CONNECTED) > when_state(&s->in[1], WRTC_ICE_CONNECTED) ?
                  when_state(&s->in[0], WRTC_ICE_CONNECTED) : when_state(&s->in[1], WRTC_ICE_CONNECTED)) - 1 * SEG;
    T_ASSERT(r, t < 1 * SEG, "connected in %llu ms (20 ms latency)", (unsigned long long)(t / MS));
    T_ASSERT(r, s->in[0].state_log[0] == WRTC_ICE_CHECKING && passed_per(&s->in[0], WRTC_ICE_CONNECTED), "A: CHECKING -> CONNECTED");
    wrtc_ice_selected_pair(s->in[0].ag, &pa);
    wrtc_ice_selected_pair(s->in[1].ag, &pb);
    T_ASSERT(r, pa.local_type == WRTC_ICE_HOST && pa.type_remote == WRTC_ICE_HOST && wrtc_address_equal(&pa.remote, &s->in[1].base[0]), "A: host -> B's host");
    T_ASSERT(r, pb.local_type == WRTC_ICE_HOST && wrtc_address_equal(&pb.remote, &s->in[0].base[0]), "B: host -> A");
    T_ASSERT(r, s->in[0].selections == 1 && s->in[1].selections == 1, "one selection on each side");
    T_ASSERT(r, s->in[0].fins == 1 && s->in[1].fins == 1, "end of gathering reported once");
    const WrtcIceCounters* ca = wrtc_ice_counters(s->in[0].ag);
    const WrtcIceCounters* cb = wrtc_ice_counters(s->in[1].ag);
    int ctl = wrtc_ice_controlando(s->in[0].ag) ? 0 : 1;
    T_ASSERT(r, wrtc_ice_counters(s->in[ctl].ag)->nominations >= 1 && wrtc_ice_counters(s->in[1 - ctl].ag)->nominations == 0, "only the controlling side nominates");
    T_ASSERT(r, ca->refusals_401 == 0 && cb->refusals_401 == 0 && ca->conflicts_487_sent == 0, "no refusal or conflict");
    check_connection(r, s, "host");
}

void test_ice_connect_per_host(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_host);
    if (!r->ok) return;
    TestResult r2;
    o.ctl[0] = 0;
    o.ctl[1] = 1;                                           /* papeis invertidos: B controla */
    with_sim(&r2, &o, body_host);
    if (!r2.ok) { *r = r2; return; }
}

/* ------------------------------------------------------------------ NAT + srflx */

static void body_nat(TestResult* r, Sim* s)
{
    WrtcIceParInfo pa;
    WrtcSdpCandidate c;
    T_ASSERT(r, run_ate(s, 10 * SEG, connectedCount), "connect behind NAT");
    int srflx = -1;
    for (int i = 0; i < wrtc_ice_n_locais(s->in[0].ag); i++)
    {
        wrtc_ice_local_candidate(s->in[0].ag, i, &c);
        if (strcmp(c.type, "srflx") == 0) srflx = i;
    }
    T_ASSERT(r, srflx >= 0, "A gathered srflx through STUN");
    wrtc_ice_local_candidate(s->in[0].ag, srflx, &c);
    T_ASSERT(r, strcmp(c.address, "203.0.113.1") == 0 && c.port == 40000 && strcmp(c.raddr, "10.0.0.1") == 0 && c.rport == 5000,
             "srflx = NAT public address, raddr = base (%s:%u raddr %s:%u)", c.address, c.port, c.raddr, c.rport);
    wrtc_ice_selected_pair(s->in[0].ag, &pa);
    T_ASSERT(r, pa.local_type == WRTC_ICE_HOST, "the pair local is the base (srflx does not form a pair)");
    T_ASSERT(r, wrtc_address_equal(&pa.remote, &s->in[1].publico) && (pa.type_remote == WRTC_ICE_SRFLX || pa.type_remote == WRTC_ICE_PRFLX),
             "the remote is B's public address (type %s)", wrtc_ice_type_text(pa.type_remote));
    T_ASSERT(r, s->without_destination > 0 || s->filtered > 0, "the simulation blocked something (private: %d, filtered: %d)", s->without_destination, s->filtered);
    check_connection(r, s, "nat");
}

void test_ice_connect_behind_of_nat(TestResult* r)
{
    Options o = default_value();
    o.nat[0] = o.nat[1] = 1;
    o.stun = 1;
    with_sim(r, &o, body_nat);
}

/* ------------------------------------------------------------------ relay */

static void body_relay(TestResult* r, Sim* s)
{
    WrtcIceParInfo pa, pb;
    T_ASSERT(r, run_ate(s, 10 * SEG, connectedCount), "connect by relay (A %d, B %d)", (int)wrtc_ice_state(s->in[0].ag), (int)wrtc_ice_state(s->in[1].ag));
    wrtc_ice_selected_pair(s->in[0].ag, &pa);
    wrtc_ice_selected_pair(s->in[1].ag, &pb);
    T_ASSERT(r, pa.via_relay && pa.local_type == WRTC_ICE_RELAY && wrtc_address_equal(&pa.local, &s->relay), "A uses the relay");
    T_ASSERT(r, pb.type_remote == WRTC_ICE_RELAY && wrtc_address_equal(&pb.remote, &s->relay), "B talks to A's relay address");
    T_ASSERT(r, s->blockedList > 0, "the direct path was blocked (%d)", s->blockedList);
    check_connection(r, s, "relay");
    run_ate(s, s->now + 1 * SEG, NULL);                 /* o canal fica pronto */
    T_ASSERT(r, in_send(s, 0, "by channel") == WRTC_OK, "send by channel");
    run_ate(s, s->now + 200 * MS, NULL);
    T_ASSERT(r, received(&s->in[1], "by channel"), "B received");
    const ServTurnCounters* ct = serv_turn_counters(s->turn);
    T_ASSERT(r, ct->channels >= 1 && ct->channeldata_of_client >= 1, "after the choice the relay uses ChannelData (channels %d, cd %d)", ct->channels, ct->channeldata_of_client);
    /* fecha: libera a alocacao */
    wrtc_ice_close(s->in[0].ag, s->now);
    run_ate(s, s->now + 500 * MS, NULL);
    T_ASSERT(r, ct->releases == 1 && !serv_turn_allocated(s->turn, s->now), "closing releases the TURN allocation");
    T_ASSERT(r, wrtc_ice_send(s->in[0].ag, "x", 1, NULL, 0, &(WrtcIceRoute){0}) == WRTC_ERROR_STATE, "closed does not send");
}

void test_ice_connect_per_relay(TestResult* r)
{
    Options o = default_value();
    o.turn_a = 1;
    o.block_direct = 1;
    with_sim(r, &o, body_relay);
}

/* ------------------------------------------------------------------ conflito de papel */

static void body_conflict(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 8 * SEG, connectedCount), "connect despite the conflict");
    int ca = wrtc_ice_controlando(s->in[0].ag), cb = wrtc_ice_controlando(s->in[1].ag);
    T_ASSERT(r, ca != cb, "end with different roles (A %d, B %d)", ca, cb);
    T_ASSERT(r, ca == 1, "the one with the larger tie-breaker (A) controls");
    T_ASSERT(r, s->in[0].papeis + s->in[1].papeis == 1, "only one switches role (A %d, B %d)", s->in[0].papeis, s->in[1].papeis);
    const WrtcIceCounters* x = wrtc_ice_counters(s->in[0].ag);
    const WrtcIceCounters* y = wrtc_ice_counters(s->in[1].ag);
    T_ASSERT(r, x->conflicts_487_sent + y->conflicts_487_sent >= 1 || x->swaps_de_role + y->swaps_de_role == 1,
             "conflict detected (487 sent A %d B %d)", x->conflicts_487_sent, y->conflicts_487_sent);
    check_connection(r, s, "conflict");
}

void test_ice_conflict_of_role(TestResult* r)
{
    Options o = default_value();
    o.ctl[0] = o.ctl[1] = 1;                                /* os dois controlando */
    o.tb[0] = 900000;
    o.tb[1] = 1000;
    with_sim(r, &o, body_conflict);
    if (!r->ok) return;
    TestResult r2;
    o.ctl[0] = o.ctl[1] = 0;                                /* os dois controlados */
    with_sim(&r2, &o, body_conflict);
    if (!r2.ok) *r = r2;
}

/* ------------------------------------------------------------------ perda */

static void body_loss(TestResult* r, Sim* s)
{
    /* 39,5 s e a vida de uma transacao (7 envios): passou disso, nao era perda, era defeito */
    T_ASSERT(r, run_ate(s, 41 * SEG, connectedCount), "connect with 30%% loss (seed %u): %s", s->seed_initial, diag(s));
    uint64_t start = s->now;
    if (getenv("WRTC_TEST_VERBOSE"))
        printf("  30%% loss seed %u: connected in %llu ms (%s)\n", s->seed_initial, (unsigned long long)((start - 1 * SEG) / MS), diag(s));
    run_ate(s, start + 120 * SEG, any_failed);
    T_ASSERT(r, !any_failed(s), "2 min with 30%% loss without losing consent");
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->consents_ok >= 10, "consentimento seguiu respondendo (%d)", wrtc_ice_counters(s->in[0].ag)->consents_ok);
    T_ASSERT(r, s->lost_count > 20, "the loss happened (%d)", s->lost_count);
    int arrived = 0;
    for (int i = 0; i < 20; i++)
    {
        int before = s->in[1].data_n;
        in_send(s, 0, "media");
        run_ate(s, s->now + 50 * MS, NULL);
        if (s->in[1].data_n > before) arrived++;
    }
    T_ASSERT(r, arrived >= 8 && arrived < 20, "data with loss: %d of 20", arrived);
    T_ASSERT(r, s->spins == 0, "spins %d", s->spins);
}

void test_ice_loss_of_30_per_percent(TestResult* r)
{
    static const uint32_t seeds[10] = { 1, 7, 42, 1234, 99991, 2026, 31337, 65537, 424242, 8675309 };
    for (int k = 0; k < 10; k++)
    {
        Options o = default_value();
        o.loss_pct = 30;
        o.seed = seeds[k];
        with_sim(r, &o, body_loss);
        if (!r->ok) return;
    }
}

/* ------------------------------------------------------------------ consentimento */

static void body_consent(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    run_ate(s, s->now + 60 * SEG, any_failed);
    T_ASSERT(r, connectedCount(s), "1 min conectado");
    int ok = wrtc_ice_counters(s->in[0].ag)->consents_ok;
    T_ASSERT(r, ok >= 10 && ok <= 16, "consent every ~5 s: %d in 60 s", ok);

    uint64_t t0 = s->now;
    s->in[1].silent = 1;                                /* B para de responder (e de mandar) */
    run_ate(s, t0 + 40 * SEG, the_two_failed);
    uint64_t desc = when_state(&s->in[0], WRTC_ICE_DISCONNECTED), failure = when_state(&s->in[0], WRTC_ICE_FAILED);
    T_ASSERT(r, desc > t0 && desc - t0 >= 4 * SEG && desc - t0 <= 10 * SEG + 50 * MS, "DISCONNECTED %lld ms after the silence", (long long)(desc - t0) / 1000);
    T_ASSERT(r, failure > t0 && failure - t0 >= 24 * SEG && failure - t0 <= 30 * SEG + 50 * MS, "FAILED %lld ms after the silence", (long long)(failure - t0) / 1000);
    T_ASSERT(r, failure - desc >= 20 * SEG - 50 * MS && failure - desc <= 20 * SEG + 50 * MS, "from 10 s to 30 s without response");
    WrtcIceRoute route;
    uint8_t tmp[64];
    T_ASSERT(r, wrtc_ice_send(s->in[0].ag, "x", 1, tmp, sizeof tmp, &route) == WRTC_ERROR_STATE, "consent expired: stops sending (RFC 7675)");
    T_ASSERT(r, s->spins == 0, "spins %d", s->spins);
}

void test_ice_consent_expires(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_consent);
}

static void body_return(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    uint64_t t0 = s->now;
    s->in[1].silent = 1;
    run_ate(s, t0 + 16 * SEG, NULL);
    T_ASSERT(r, wrtc_ice_state(s->in[0].ag) == WRTC_ICE_DISCONNECTED, "16 s of silence: DISCONNECTED");
    s->in[1].silent = 0;
    run_ate(s, s->now + 10 * SEG, NULL);
    T_ASSERT(r, connectedCount(s), "answered again before 30 s: CONNECTED again");
    T_ASSERT(r, !passed_per(&s->in[0], WRTC_ICE_FAILED) && !passed_per(&s->in[1], WRTC_ICE_FAILED), "without FAILED");
    check_connection(r, s, "back");
}

void test_ice_disconnected_return(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_return);
}

/* ------------------------------------------------------------------ reinicio */

static void body_restart(TestResult* r, Sim* s)
{
    char ua[65], ub[65];
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    run_ate(s, s->now + 2 * SEG, NULL);
    strcpy(ua, wrtc_ice_ufrag(s->in[0].ag));
    strcpy(ub, wrtc_ice_ufrag(s->in[1].ag));
    int sel_a = s->in[0].selections, sel_b = s->in[1].selections;

    /* oferta com credenciais novas (A) e resposta com credenciais novas (B) */
    T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK && wrtc_ice_restart(s->in[1].ag, s->now) == WRTC_OK, "reiniciar");
    T_ASSERT(r, strcmp(ua, wrtc_ice_ufrag(s->in[0].ag)) != 0 && strcmp(ub, wrtc_ice_ufrag(s->in[1].ag)) != 0, "credenciais novas");
    wrtc_ice_remote_credentials(s->in[1].ag, wrtc_ice_ufrag(s->in[0].ag), wrtc_ice_pwd(s->in[0].ag), s->now);
    Signal* g = new_signal(s, 0, S_CRED, s->now + 300 * MS);   /* a resposta chega 300 ms depois */
    strcpy(g->ufrag, wrtc_ice_ufrag(s->in[1].ag));
    strcpy(g->pwd, wrtc_ice_pwd(s->in[1].ag));

    /* a midia nao para durante o reinicio */
    int sent = 0, before = s->in[1].data_n;
    for (int i = 0; i < 100 && (s->in[0].selections == sel_a || s->in[1].selections == sel_b || i < 40); i++)
    {
        if (in_send(s, 0, "continua") == WRTC_OK) sent++;
        run_ate(s, s->now + 20 * MS, NULL);
    }
    run_ate(s, s->now + 100 * MS, NULL);
    T_ASSERT(r, s->in[0].selections == sel_a + 1 && s->in[1].selections == sel_b + 1, "pair chosen again on both sides");
    T_ASSERT(r, sent >= 40 && s->in[1].data_n - before == sent, "media continues: %d of %d arrived", s->in[1].data_n - before, sent);
    T_ASSERT(r, connectedCount(s) && !passed_per(&s->in[0], WRTC_ICE_FAILED) && !passed_per(&s->in[1], WRTC_ICE_FAILED), "the session goes on without dropping");
    T_ASSERT(r, s->in[0].n_log == 2 && s->in[1].n_log == 2, "the state did not even oscillate (A %d, B %d changes)", s->in[0].n_log, s->in[1].n_log);
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->restarts == 1, "restart counted");
    run_ate(s, s->now + 30 * SEG, any_failed);
    T_ASSERT(r, connectedCount(s), "consent resumed with the new credentials (30 s later)");
    check_connection(r, s, "restart");
}

void test_ice_restart_keeps_session(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_restart);
}

/* ------------------------------------------------------------------ mDNS */

static void body_mdns(TestResult* r, Sim* s)
{
    WrtcIceParInfo pb;
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect with A's host announced as .local: %s", diag(s));
    const WrtcIceCounters* cb = wrtc_ice_counters(s->in[1].ag);
    T_ASSERT(r, cb->mdns_ignored == 1, "B ignored the .local candidate (%d)", cb->mdns_ignored);
    T_ASSERT(r, cb->prflx_remotes >= 1, "B learned A as prflx from the incoming check");
    wrtc_ice_selected_pair(s->in[1].ag, &pb);
    T_ASSERT(r, pb.type_remote == WRTC_ICE_PRFLX && wrtc_address_equal(&pb.remote, &s->in[0].base[0]), "B's pair points to A's prflx");
    check_connection(r, s, "mdns");
}

void test_ice_candidate_mdns_becomes_prflx(TestResult* r)
{
    Options o = default_value();
    o.mdns_a = 1;
    with_sim(r, &o, body_mdns);
}

/* ------------------------------------------------------------------ trickle */

static void body_trickle(TestResult* r, Sim* s)
{
    WrtcIceParInfo pa;
    /* A so conhece as credenciais de B em 1 s e os candidatos de B em 2 s */
    run_ate(s, 1 * SEG + 900 * MS, NULL);
    const WrtcIceCounters* ca = wrtc_ice_counters(s->in[0].ag);
    T_ASSERT(r, ca->checks_received > 0 && wrtc_ice_counters(s->in[1].ag)->respostas_ok > 0,
             "before having the answer, A already answered B's checks (received %d)", ca->checks_received);
    T_ASSERT(r, ca->checks_sent == 0, "without B's credentials, A does not check");
    T_ASSERT(r, ca->prflx_remotes == 1, "A learned B as prflx");
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect after the credentials");
    uint64_t t = when_state(&s->in[0], WRTC_ICE_CONNECTED);
    T_ASSERT(r, t >= 2 * SEG && t < 2 * SEG + 600 * MS, "A connected %lld ms after the credentials", (long long)(t - 2 * SEG) / 1000);
    run_ate(s, 4 * SEG, NULL);
    wrtc_ice_selected_pair(s->in[0].ag, &pa);
    T_ASSERT(r, pa.type_remote == WRTC_ICE_HOST, "the candidate signaled later replaced the prflx (RFC 8838 11.4): %s", wrtc_ice_type_text(pa.type_remote));
    check_connection(r, s, "trickle");
}

void test_ice_trickle_e_check_before_da_response(TestResult* r)
{
    Options o = default_value();
    o.delay_cred_a = 1 * SEG;
    o.delay_signal[1] = 2 * SEG;
    with_sim(r, &o, body_trickle);
}

/* ------------------------------------------------------------------ ritmo */

static void body_pacer(TestResult* r, Sim* s)
{
    WrtcStunMsg m;
    uint64_t ult = 0;
    uint8_t tids[64][12];
    int n_tids = 0, minimum_ok = 1, first_base = -1, order_ok = 1, n_seen = 0, seen_list[16];
    uint64_t prio_ant = UINT64_MAX;
    /* 200 ms de latencia: varios Ta passam antes da primeira resposta, e o ritmo aparece */
    s->latency = 200 * MS;
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect with 3 bases x 3 bases");
    for (int i = 0; i < s->ncap; i++)
    {
        const Capture* c = &s->cap[i];
        if (c->in != 0 || wrtc_stun_read(&m, c->d, (size_t)c->n) != WRTC_OK || m.cls != WRTC_STUN_REQUEST) continue;
        int fresh = 1;
        for (int k = 0; k < n_tids; k++) if (memcmp(tids[k], m.tid, 12) == 0) fresh = 0;
        if (!fresh || wrtc_stun_has(&m, WRTC_STUN_A_USE_CANDIDATE)) continue;  /* retransmissao ou nomeacao */
        if (n_tids < 64) memcpy(tids[n_tids++], m.tid, 12);
        if (first_base < 0) first_base = c->base;
        if (ult && c->when - ult < WRTC_ICE_TA_MS * MS) minimum_ok = 0;
        ult = c->when;
        /* mesma fundacao em todos: um so Waiting e o resto Frozen, descongelados em ordem de
         * prioridade. Conta a primeira verificacao de cada par: a disparada (7.3.1.4) repete um
         * par ja verificado e passa na frente, como deve. */
        int key = c->base * 4 + (c->to.port - 6000), seen = 0;
        for (int k = 0; k < n_seen; k++) if (seen_list[k] == key) seen = 1;
        if (seen || n_seen == 16) continue;
        seen_list[n_seen++] = key;
        uint32_t pl = wrtc_ice_priority(WRTC_ICE_HOST, (uint16_t)(65535 - c->base), 1);
        uint32_t pr = wrtc_ice_priority(WRTC_ICE_HOST, (uint16_t)(65535 - (c->to.port - 6000)), 1);
        uint64_t pp = wrtc_ice_pair_priority(pl, pr);
        if (pp > prio_ant) order_ok = 0;
        prio_ant = pp;
    }
    T_ASSERT(r, first_base == 0, "the first check leaves from the highest priority base (%d)", first_base);
    T_ASSERT(r, minimum_ok, "new checks spaced at least Ta = 50 ms apart");
    T_ASSERT(r, n_tids >= 4, "several checks before the first answer (%d)", n_tids);
    T_ASSERT(r, order_ok && n_seen >= 4, "first check of each pair in decreasing priority order (%d pairs)", n_seen);
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->pairs == 9, "9 pairs (%d)", wrtc_ice_counters(s->in[0].ag)->pairs);
    check_connection(r, s, "ritmo");
}

void test_ice_pacer_e_order(TestResult* r)
{
    Options o = default_value();
    o.n_bases[0] = o.n_bases[1] = 3;
    with_sim(r, &o, body_pacer);
}

/* ------------------------------------------------------------------ falha */

static void body_without_path(TestResult* r, Sim* s)
{
    s->block_all = 1;
    run_ate(s, 60 * SEG, the_two_failed);
    uint64_t fa = when_state(&s->in[0], WRTC_ICE_FAILED), fb = when_state(&s->in[1], WRTC_ICE_FAILED);
    T_ASSERT(r, fa && fb, "both FAILED (A %d, B %d)", (int)wrtc_ice_state(s->in[0].ag), (int)wrtc_ice_state(s->in[1].ag));
    T_ASSERT(r, fa - 1 * SEG >= 39 * SEG && fa - 1 * SEG <= 41 * SEG, "A gave up in %lld ms (checks run out at 39.5 s)", (long long)(fa - 1 * SEG) / 1000);
    T_ASSERT(r, !passed_per(&s->in[0], WRTC_ICE_CONNECTED), "never connected");
    T_ASSERT(r, s->spins == 0, "spins %d", s->spins);
}

void test_ice_failure_without_path(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_without_path);
}

static void body_without_candidates(TestResult* r, Sim* s)
{
    s->block_all = 1;
    run_ate(s, 60 * SEG, NULL);
    uint64_t fa = when_state(&s->in[0], WRTC_ICE_FAILED);
    T_ASSERT(r, fa, "A FAILED without ever receiving a candidate or end-of-candidates");
    T_ASSERT(r, fa - 1 * SEG >= 30 * SEG - 50 * MS && fa - 1 * SEG <= 30 * SEG + 50 * MS, "after 30 s without news: %lld ms", (long long)(fa - 1 * SEG) / 1000);
    T_ASSERT(r, s->spins == 0, "spins %d", s->spins);
}

void test_ice_failure_without_candidates(TestResult* r)
{
    Options o = default_value();
    o.without_cand[1] = 1;
    o.without_end[1] = 1;
    with_sim(r, &o, body_without_candidates);
}

/* ------------------------------------------------------------------ recusas */

static int request(WrtcIceAgent* ag, const WrtcAddress* origin, const char* user, const char* password, int with_mi,
                uint16_t extra, int controlando, uint64_t tb, uint8_t* tid, WrtcStunMsg* resp, uint8_t* buf_resp)
{
    uint8_t buf[300];
    WrtcStunWriter w;
    WrtcAddress d;
    int base;
    wrtc_stun_new_tid(tid);
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    if (user) wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, user);
    wrtc_stun_put_u32(&w, WRTC_STUN_A_PRIORITY, 1862270975u);
    wrtc_stun_put_u64(&w, controlando ? WRTC_STUN_A_ICE_CONTROLLING : WRTC_STUN_A_ICE_CONTROLLED, tb);
    if (extra) wrtc_stun_put_u32(&w, extra, 7);
    int n = wrtc_stun_close(&w, with_mi ? password : NULL, password ? strlen(password) : 0, 1);
    if (wrtc_ice_receive(ag, 0, origin, buf, (size_t)n, 2 * SEG, NULL) != WRTC_OK) return -1;
    for (;;)
    {
        int m = wrtc_ice_next_send(ag, &base, &d, buf_resp, 300);
        if (m <= 0) return -2;
        if (wrtc_stun_read(resp, buf_resp, (size_t)m) == WRTC_OK && memcmp(resp->tid, tid, 12) == 0) return resp->cls == WRTC_STUN_ERROR ? 1 : 0;
    }
}

static void body_refusals(TestResult* r, WrtcIceAgent* ag)
{
    WrtcAddress base, from;
    WrtcStunMsg m;
    uint8_t tid[12], br[300];
    char user[100];
    int code = 0;
    wrtc_address_from_text(&base, "192.0.2.1", 5000);
    wrtc_address_from_text(&from, "203.0.113.50", 7777);
    wrtc_ice_add_base(ag, &base);
    wrtc_ice_gather(ag, 1 * SEG);
    wrtc_ice_remote_credentials(ag, "REMOTE01", "remote-test-password-1234", 1 * SEG);
    const char* pwd = wrtc_ice_pwd(ag);
    const WrtcIceCounters* ct = wrtc_ice_counters(ag);

    T_ASSERT(r, request(ag, &from, NULL, pwd, 0, 0, 1, 5, tid, &m, br) == 1 && wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 400,
             "without USERNAME or MI: 400 (%d)", code);
    T_ASSERT(r, m.pos_integrity < 0, "400 without integrity");
    snprintf(user, sizeof user, "OTHER:%s", "REMOTE01");
    T_ASSERT(r, request(ag, &from, user, pwd, 1, 0, 1, 5, tid, &m, br) == 1 && wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 401,
             "wrong ufrag: 401 (%d)", code);
    snprintf(user, sizeof user, "%s:REMOTE01", wrtc_ice_ufrag(ag));
    T_ASSERT(r, request(ag, &from, user, "wrong-password-wrong-pass", 1, 0, 1, 5, tid, &m, br) == 1 &&
             wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 401 && m.pos_integrity < 0, "wrong password: 401 without MI");
    T_ASSERT(r, request(ag, &from, user, pwd, 1, 0x0099, 1, 5, tid, &m, br) == 1 && wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 420,
             "atributo obrigatorio desconhecido: 420");
    uint16_t nu = 0;
    const uint8_t* v = wrtc_stun_value(&m, WRTC_STUN_A_UNKNOWN_ATTRIBUTES, &nu);
    T_ASSERT(r, v && nu == 2 && wrtc_be16(v) == 0x0099, "UNKNOWN-ATTRIBUTES aponta 0x0099");
    T_ASSERT(r, ct->refusals_400 == 1 && ct->refusals_401 == 2 && ct->refusals_420 == 1 && ct->pairs == 0 && ct->prflx_remotes == 0,
             "no refusal created a candidate or a pair");

    /* valida: sucesso com XOR-MAPPED e MI; vira prflx + par + verificacao disparada */
    T_ASSERT(r, request(ag, &from, user, pwd, 1, 0, 1, 5, tid, &m, br) == 0, "verificacao valida: sucesso");
    T_ASSERT(r, !wrtc_ice_controlando(ag) && ct->swaps_de_role == 0, "controlled receiving from the controlling one: no conflict");
    WrtcAddress mapped;
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &mapped) == WRTC_OK && wrtc_address_equal(&mapped, &from), "XOR-MAPPED = origin");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, pwd, strlen(pwd)) == WRTC_OK, "success with MI of our password");
    T_ASSERT(r, ct->prflx_remotes == 1 && ct->pairs == 1, "prflx and pair created");
    wrtc_ice_tick(ag, 2 * SEG);
    int b;
    WrtcAddress d;
    int n = wrtc_ice_next_send(ag, &b, &d, br, sizeof br);
    T_ASSERT(r, n > 0 && wrtc_address_equal(&d, &from) && wrtc_stun_read(&m, br, (size_t)n) == WRTC_OK && m.cls == WRTC_STUN_REQUEST, "triggered check back");
    char u2[100];
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, u2, sizeof u2) == WRTC_OK && strncmp(u2, "REMOTE01:", 9) == 0, "with the remote ufrag");

    /* papel: o outro tambem controlado com desempate menor -> 487; maior -> este passa a controlar */
    T_ASSERT(r, request(ag, &from, user, pwd, 1, 0, 0, 1, tid, &m, br) == 0 && wrtc_ice_controlando(ag),
             "controlled x controlled, our larger tie-breaker: we start controlling");
    T_ASSERT(r, request(ag, &from, user, pwd, 1, 0, 1, 1, tid, &m, br) == 1 && wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 487,
             "controlling x controlling, our tiebreaker is larger: 487");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, pwd, strlen(pwd)) == WRTC_OK, "487 goes with MI");
    T_ASSERT(r, ct->conflicts_487_sent == 1 && ct->swaps_de_role == 1, "conflict counters");

    /* lixo que nao e de ninguem */
    uint8_t tid2[12];
    WrtcStunWriter w;
    uint8_t buf[100];
    wrtc_stun_new_tid(tid2);
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_SUCCESS, tid2);
    n = wrtc_stun_close(&w, NULL, 0, 1);
    T_ASSERT(r, wrtc_ice_receive(ag, 0, &from, buf, (size_t)n, 2 * SEG, NULL) == WRTC_ERROR, "response without transaction: refused");
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_INDICATION, tid2);
    n = wrtc_stun_close(&w, NULL, 0, 1);
    T_ASSERT(r, wrtc_ice_receive(ag, 0, &from, buf, (size_t)n, 2 * SEG, NULL) == WRTC_OK, "indication (keepalive) accepted and ignored");
    T_ASSERT(r, wrtc_ice_receive(ag, 5, &from, buf, (size_t)n, 2 * SEG, NULL) == WRTC_ERROR_ARGUMENT, "nonexistent base");
}

void test_ice_authentication_e_refusals(TestResult* r)
{
    t_start(r);
    WrtcIceConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.tiebreaker = 1000;
    WrtcIceAgent* ag = wrtc_ice_create(&cfg);
    T_ASSERT(r, ag != NULL, "create");
    body_refusals(r, ag);
    wrtc_ice_destroy(ag);
}

/* ------------------------------------------------------------------ respostas forjadas */

#define RPWD "remote-test-password-1234"

/* Agente que controla, com duas bases no mesmo IP, credenciais remotas e o relogio em 't'. */
static WrtcIceAgent* agent_solo(uint64_t t)
{
    WrtcIceConfig cfg;
    WrtcAddress b;
    memset(&cfg, 0, sizeof cfg);
    cfg.controlando = 1;
    cfg.tiebreaker = 77;
    WrtcIceAgent* ag = wrtc_ice_create(&cfg);
    if (!ag) return NULL;
    wrtc_address_from_text(&b, "192.0.2.1", 5000);
    wrtc_ice_add_base(ag, &b);
    wrtc_address_from_text(&b, "192.0.2.1", 5001);
    wrtc_ice_add_base(ag, &b);
    wrtc_ice_gather(ag, t);
    wrtc_ice_remote_credentials(ag, "REMOTE01", RPWD, t);
    return ag;
}

static void remote(WrtcIceAgent* ag, const char* ip, uint16_t port, uint64_t t)
{
    WrtcSdpCandidate c;
    memset(&c, 0, sizeof c);
    strcpy(c.foundation, ip);
    c.component = 1;
    strcpy(c.transport, "udp");
    c.priority = 2130706431u;
    strcpy(c.address, ip);
    c.port = port;
    strcpy(c.type, "host");
    c.generation = -1;
    wrtc_ice_add_remote(ag, &c, t);
}

/* Proxima verificacao que o agente manda: base, destino, tid e se leva USE-CANDIDATE. */
static int next_verif(WrtcIceAgent* ag, int* base, WrtcAddress* d, uint8_t tid[12], int* use)
{
    uint8_t buf[400];
    WrtcStunMsg m;
    int n;
    while ((n = wrtc_ice_next_send(ag, base, d, buf, sizeof buf)) > 0)
        if (wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK && m.cls == WRTC_STUN_REQUEST)
        {
            memcpy(tid, m.tid, 12);
            if (use) *use = wrtc_stun_has(&m, WRTC_STUN_A_USE_CANDIDATE);
            return 1;
        }
    return 0;
}

/* Sucesso para 'tid', assinado com 'senha', entregue na base 'base' como vindo de 'de'. */
static int reply_a(WrtcIceAgent* ag, int base, const WrtcAddress* from, const uint8_t tid[12], const char* password, uint64_t t)
{
    uint8_t buf[200];
    WrtcStunWriter w;
    WrtcAddress mapped;
    wrtc_address_from_text(&mapped, "192.0.2.1", (uint16_t)(5000 + base));
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_SUCCESS, tid);
    wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &mapped);
    int n = wrtc_stun_close(&w, password, strlen(password), 1);
    return wrtc_ice_receive(ag, base, from, buf, (size_t)n, t, NULL);
}

static void body_forged(TestResult* r, WrtcIceAgent* ag)
{
    WrtcAddress x, x2, y, d;
    uint8_t t1[12], t2[12], t3[12], t4[12];
    int base, use = 0;
    uint64_t t = 1 * SEG;
    const WrtcIceCounters* ct = wrtc_ice_counters(ag);
    wrtc_address_from_text(&x, "203.0.113.50", 7777);
    wrtc_address_from_text(&x2, "203.0.113.50", 7778);
    wrtc_address_from_text(&y, "203.0.113.60", 8888);
    remote(ag, "203.0.113.50", 7777, t);

    wrtc_ice_tick(ag, t);
    T_ASSERT(r, next_verif(ag, &base, &d, t1, NULL) && base == 0 && wrtc_address_equal(&d, &x), "1a verificacao: base 0 -> X");
    /* senha errada: ignorada, o par segue em andamento */
    T_ASSERT(r, reply_a(ag, 0, &x, t1, "wrong-password-wrong-pass", t + 40 * MS) == WRTC_ERROR_CRYPTO, "response with the wrong password refused");
    T_ASSERT(r, ct->respostas_ok == 0 && ct->pairs_failed == 0 && ct->nominations == 0, "and does not count as success");
    /* vinda de outro endereco: o par falha (simetria, RFC 8445 7.2.5.2.1) */
    T_ASSERT(r, reply_a(ag, 0, &x2, t1, RPWD, t + 50 * MS) == WRTC_OK, "response from another port");
    T_ASSERT(r, ct->respostas_ok == 0 && ct->pairs_failed == 1, "asymmetric: the pair fails (failed %d, ok %d)", ct->pairs_failed, ct->respostas_ok);
    T_ASSERT(r, reply_a(ag, 0, &x, t1, RPWD, t + 60 * MS) == WRTC_ERROR, "the right one, later, has no transaction anymore");

    /* o par congelado (base 1 -> X) sai no proximo Ta; resposta chegando pela base 0: falha */
    wrtc_ice_tick(ag, t + 100 * MS);
    T_ASSERT(r, next_verif(ag, &base, &d, t2, NULL) && base == 1 && wrtc_address_equal(&d, &x), "2a verificacao: base 1 -> X");
    T_ASSERT(r, reply_a(ag, 0, &x, t2, RPWD, t + 120 * MS) == WRTC_OK && ct->pairs_failed == 2 && ct->respostas_ok == 0,
             "response arriving through another base: the pair fails");

    /* caminho certo: sucesso, nomeacao e CONECTADO */
    remote(ag, "203.0.113.60", 8888, t + 150 * MS);
    wrtc_ice_tick(ag, t + 200 * MS);
    T_ASSERT(r, next_verif(ag, &base, &d, t3, &use) && base == 0 && wrtc_address_equal(&d, &y) && !use, "check to Y");
    T_ASSERT(r, reply_a(ag, 0, &y, t3, RPWD, t + 240 * MS) == WRTC_OK && ct->respostas_ok == 1, "correct response: success");
    wrtc_ice_tick(ag, t + 240 * MS);
    T_ASSERT(r, next_verif(ag, &base, &d, t4, &use) && use && wrtc_address_equal(&d, &y), "nomination to Y (USE-CANDIDATE)");
    T_ASSERT(r, reply_a(ag, 0, &y, t4, RPWD, t + 280 * MS) == WRTC_OK && wrtc_ice_state(ag) == WRTC_ICE_CONNECTED, "CONECTADO");
    WrtcIceParInfo pi;
    T_ASSERT(r, wrtc_ice_selected_pair(ag, &pi) == WRTC_OK && wrtc_address_equal(&pi.remote, &y) && pi.base == 0, "chosen pair: base 0 -> Y");
}

void test_ice_response_forged_e_asymmetric(TestResult* r)
{
    t_start(r);
    WrtcIceAgent* ag = agent_solo(1 * SEG);
    T_ASSERT(r, ag != NULL, "create");
    body_forged(r, ag);
    wrtc_ice_destroy(ag);
}

/* Verificacao do outro lado chegando para um par em andamento: a transacao atual para de
 * retransmitir, uma nova sai no proximo Ta (sem esperar o RTO de 500 ms), e a resposta da
 * antiga, se chegar, ainda vale (RFC 8445 7.3.1.4). */
static void body_triggered(TestResult* r, WrtcIceAgent* ag)
{
    WrtcAddress x, d;
    uint8_t t1[12], t2[12], t3[12], tid[12], buf[300], br[300];
    char user[80];
    int base, use = 0;
    uint64_t t = 1 * SEG;
    const WrtcIceCounters* ct = wrtc_ice_counters(ag);
    wrtc_address_from_text(&x, "203.0.113.50", 7777);
    remote(ag, "203.0.113.50", 7777, t);
    wrtc_ice_tick(ag, t);
    T_ASSERT(r, next_verif(ag, &base, &d, t1, NULL) && base == 0, "1st check (which gets lost)");

    /* 100 ms depois chega a verificacao de X */
    WrtcStunWriter w;
    wrtc_stun_new_tid(tid);
    snprintf(user, sizeof user, "%s:REMOTE01", wrtc_ice_ufrag(ag));
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, user);
    wrtc_stun_put_u32(&w, WRTC_STUN_A_PRIORITY, 1862270975u);
    wrtc_stun_put_u64(&w, WRTC_STUN_A_ICE_CONTROLLED, 5);
    int n = wrtc_stun_close(&w, wrtc_ice_pwd(ag), strlen(wrtc_ice_pwd(ag)), 1);
    T_ASSERT(r, wrtc_ice_receive(ag, 0, &x, buf, (size_t)n, t + 100 * MS, NULL) == WRTC_OK, "X's check accepted");
    T_ASSERT(r, wrtc_ice_next_send(ag, &base, &d, br, sizeof br) > 0, "response to X");
    wrtc_ice_tick(ag, t + 100 * MS);
    T_ASSERT(r, next_verif(ag, &base, &d, t2, &use) && !use, "triggered check already within 100 ms (without waiting the 500 ms)");
    T_ASSERT(r, memcmp(t1, t2, 12) != 0, "with a new transaction");
    /* a antiga nao retransmite (venceria em 500 ms) e a nova so em 600 ms; o que sair em 550 ms
     * e o par congelado da base 1, descongelado no ritmo normal */
    wrtc_ice_tick(ag, t + 550 * MS);
    int others = 0;
    while (next_verif(ag, &base, &d, t3, NULL))
    {
        T_ASSERT(r, memcmp(t3, t1, 12) != 0, "the old one does not retransmit after being cancelled");
        T_ASSERT(r, memcmp(t3, t2, 12) != 0, "the new one only retransmits at its RTO (600 ms)");
        T_ASSERT(r, base == 1, "only the base 1 pair, at the normal pace");
        others++;
    }
    T_ASSERT(r, others <= 1, "one check per Ta (%d)", others);
    /* a resposta da antiga chega atrasada e vale */
    T_ASSERT(r, reply_a(ag, 0, &x, t1, RPWD, t + 560 * MS) == WRTC_OK && ct->respostas_ok == 1, "the old one's response still counts");
    wrtc_ice_tick(ag, t + 560 * MS);
    T_ASSERT(r, next_verif(ag, &base, &d, t3, &use) && use, "and the next one is already the nomination (the new one stopped)");
    T_ASSERT(r, reply_a(ag, 0, &x, t2, RPWD, t + 570 * MS) == WRTC_ERROR, "the new one was ended too");
}

void test_ice_triggered_cancel_in_progress(TestResult* r)
{
    t_start(r);
    WrtcIceAgent* ag = agent_solo(1 * SEG);
    T_ASSERT(r, ag != NULL, "create");
    body_triggered(r, ag);
    wrtc_ice_destroy(ag);
}

/* ------------------------------------------------------------------ robustez */

static uint32_t g_junk = 0xC0FFEEu;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

static void body_corrupted(TestResult* r, Sim* s)
{
    WrtcStunMsg m;
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    /* amostras: um pedido de B (para A) e uma resposta de B (para A) */
    int ip = capture_stun(s, 1, WRTC_STUN_REQUEST, -1, 0, &m), go = capture_stun(s, 1, WRTC_STUN_SUCCESS, -1, 0, &m);
    T_ASSERT(r, ip >= 0 && go >= 0, "samples");
    const Capture* am[2] = { &s->cap[ip], &s->cap[go] };
    WrtcAddress from = s->in[1].base[0];
    uint8_t buf[400];
    WrtcIceEvent ev;
    for (int a = 0; a < 2; a++)
        for (int n = 0; n < am[a]->n; n++)
        {
            memcpy(buf, am[a]->d, (size_t)n);
            wrtc_ice_receive(s->in[0].ag, 0, &from, buf, (size_t)n, s->now, &ev);
            if (ev.type == WRTC_ICE_EV_DATA) T_ASSERT(r, ev.data >= buf && ev.data + ev.n <= buf + n, "data outside the datagram (cut %d)", n);
        }
    for (int i = 0; i < 8000; i++)
    {
        const Capture* c = am[i % 2];
        memcpy(buf, c->d, (size_t)c->n);
        int swaps = 1 + (int)(garbage() % 4);
        for (int t = 0; t < swaps; t++) buf[garbage() % (uint32_t)c->n] ^= (uint8_t)(1 + garbage() % 255);
        wrtc_ice_receive(s->in[0].ag, 0, &from, buf, (size_t)c->n, s->now, &ev);
        if (ev.type == WRTC_ICE_EV_DATA) T_ASSERT(r, ev.data >= buf && ev.data + ev.n <= buf + c->n, "data outside the datagram (swap %d)", i);
    }
    for (int i = 0; i < 3000; i++)
    {
        size_t n = garbage() % 300;
        for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)garbage();
        if (n) buf[0] &= 0x03;                              /* parece STUN: forca o caminho do analisador */
        wrtc_ice_receive(s->in[0].ag, 0, &from, buf, n, s->now, &ev);
    }
    /* o que o lixo provocou (respostas 400/401) sai e nao muda nada */
    run_ate(s, s->now + 6 * SEG, any_failed);
    T_ASSERT(r, connectedCount(s), "stays connected after 8000 corruptions and 3000 junk packets");
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->swaps_de_role == 0 && s->in[0].selections == 1, "role and pair intact");
    check_connection(r, s, "corrompido");
}

void test_ice_corrupted_not_split(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_corrupted);
}

/* ------------------------------------------------------------------ UDP real */

typedef struct Real
{
    WrtcIceAgent* ag[2];
    WrtcUdp*       u[2][2];                                 /* [agente][base]: IPv4 e IPv6 */
    int            nb[2];
    int            data_n[2];
    uint8_t        data[2][64];
    size_t         tam[2];
} Real;

static void return_real(Real* k)
{
    uint8_t buf[1600];
    WrtcAddress o, d;
    WrtcIceEvent ev;
    int base, n;
    uint64_t now = wrtc_now_us();
    for (int i = 0; i < 2; i++)
    {
        wrtc_ice_tick(k->ag[i], now);
        while ((n = wrtc_ice_next_send(k->ag[i], &base, &d, buf, sizeof buf)) > 0) wrtc_udp_send(k->u[i][base], buf, (size_t)n, &d);
        while (wrtc_ice_next_event(k->ag[i], &ev))
            if (ev.type == WRTC_ICE_EV_CANDIDATE)
            {
                WrtcSdpCandidate c;
                wrtc_ice_local_candidate(k->ag[i], ev.idx, &c);
                wrtc_ice_add_remote(k->ag[1 - i], &c, now);
            }
        for (int b = 0; b < k->nb[i]; b++)
            while ((n = wrtc_udp_receive(k->u[i][b], buf, sizeof buf, &o, 0)) > 0)
                if (wrtc_ice_receive(k->ag[i], b, &o, buf, (size_t)n, wrtc_now_us(), &ev) == WRTC_OK && ev.type == WRTC_ICE_EV_DATA && ev.n < 64)
                {
                    k->data_n[i]++;
                    memcpy(k->data[i], ev.data, ev.n);
                    k->tam[i] = ev.n;
                }
    }
    wrtc_sleep_ms(1);                                       /* espera curta para nao girar */
}

static void real_body(TestResult* r, Real* k)
{
    uint64_t lim = wrtc_now_us() + 5 * SEG;
    while (wrtc_now_us() < lim && !(wrtc_ice_state(k->ag[0]) == WRTC_ICE_CONNECTED && wrtc_ice_state(k->ag[1]) == WRTC_ICE_CONNECTED))
        return_real(k);
    T_ASSERT(r, wrtc_ice_state(k->ag[0]) == WRTC_ICE_CONNECTED && wrtc_ice_state(k->ag[1]) == WRTC_ICE_CONNECTED,
             "connect over real UDP on loopback (A %d, B %d)", (int)wrtc_ice_state(k->ag[0]), (int)wrtc_ice_state(k->ag[1]));
    for (int i = 0; i < 2; i++)
    {
        WrtcIceRoute route;
        uint8_t tmp[64];
        const char* txt = i == 0 ? "real of A" : "real of B";
        T_ASSERT(r, wrtc_ice_send(k->ag[i], txt, strlen(txt), tmp, sizeof tmp, &route) == WRTC_OK, "route");
        wrtc_udp_send(k->u[i][route.base], route.data, route.n, &route.destination);
    }
    lim = wrtc_now_us() + 2 * SEG;
    while (wrtc_now_us() < lim && !(k->data_n[0] && k->data_n[1])) return_real(k);
    T_ASSERT(r, k->tam[1] == 9 && memcmp(k->data[1], "real of A", 9) == 0 && k->tam[0] == 9 && memcmp(k->data[0], "real of B", 9) == 0,
             "real data in both directions");
}

void test_ice_udp_real_loopback(TestResult* r)
{
    Real k;
    int error = 0;
    t_start(r);
    memset(&k, 0, sizeof k);
    T_ASSERT(r, wrtc_network_init() == WRTC_OK, "network");
    int ok = 1;
    for (int i = 0; i < 2 && ok; i++)
    {
        WrtcIceConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.controlando = i == 0;
        k.ag[i] = wrtc_ice_create(&cfg);
        if (!k.ag[i]) { ok = 0; break; }
        for (int f = 0; f < 2; f++)
        {
            WrtcAddress l, e;
            wrtc_address_loopback(&l, f == 0 ? 4 : 6, 0);
            WrtcUdp* u = wrtc_udp_open(&l, &error);
            if (!u) { if (f == 0) ok = 0; continue; }       /* sem IPv6 de loopback: so IPv4 */
            wrtc_udp_local(u, &e);
            k.u[i][k.nb[i]] = u;
            wrtc_ice_add_base(k.ag[i], &e);
            k.nb[i]++;
        }
    }
    if (ok)
    {
        wrtc_ice_remote_credentials(k.ag[1], wrtc_ice_ufrag(k.ag[0]), wrtc_ice_pwd(k.ag[0]), wrtc_now_us());
        wrtc_ice_remote_credentials(k.ag[0], wrtc_ice_ufrag(k.ag[1]), wrtc_ice_pwd(k.ag[1]), wrtc_now_us());
        wrtc_ice_gather(k.ag[0], wrtc_now_us());
        wrtc_ice_gather(k.ag[1], wrtc_now_us());
        real_body(r, &k);
    }
    else t_failf(r, __FILE__, __LINE__, "create agents/sockets (error %d)", error);
    for (int i = 0; i < 2; i++)
    {
        wrtc_ice_destroy(k.ag[i]);
        for (int b = 0; b < 2; b++) wrtc_udp_close(k.u[i][b]);
    }
}

/* ------------------------------------------------------------------ coturn (interoperabilidade) */

/* Dois agentes com sockets reais; A coleta relay no coturn. O caminho direto entre as bases e
 * barrado no proprio laco (firewall do teste), entao so o relay do coturn conecta. */
typedef struct ViaCoturn
{
    WrtcIceAgent* ag[2];
    WrtcUdp*       u[2];
    WrtcAddress   base[2];
    int            blockedCount;
    int            data_n[2];
    uint8_t        data[2][64];
    size_t         tam[2];
} ViaCoturn;

static void return_coturn(ViaCoturn* k)
{
    uint8_t buf[1600];
    WrtcAddress o, d;
    WrtcIceEvent ev;
    int base, n;
    uint64_t now = wrtc_now_us();
    for (int i = 0; i < 2; i++)
    {
        wrtc_ice_tick(k->ag[i], now);
        while ((n = wrtc_ice_next_send(k->ag[i], &base, &d, buf, sizeof buf)) > 0)
        {
            if (wrtc_address_equal(&d, &k->base[1 - i])) { k->blockedCount++; continue; }   /* firewall */
            wrtc_udp_send(k->u[i], buf, (size_t)n, &d);
        }
        while (wrtc_ice_next_event(k->ag[i], &ev))
            if (ev.type == WRTC_ICE_EV_CANDIDATE)
            {
                WrtcSdpCandidate c;
                wrtc_ice_local_candidate(k->ag[i], ev.idx, &c);
                wrtc_ice_add_remote(k->ag[1 - i], &c, now);
            }
        while ((n = wrtc_udp_receive(k->u[i], buf, sizeof buf, &o, 0)) > 0)
            if (wrtc_ice_receive(k->ag[i], 0, &o, buf, (size_t)n, wrtc_now_us(), &ev) == WRTC_OK && ev.type == WRTC_ICE_EV_DATA && ev.n < 64)
            {
                k->data_n[i]++;
                memcpy(k->data[i], ev.data, ev.n);
                k->tam[i] = ev.n;
            }
    }
    wrtc_sleep_ms(1);
}

static void coturn_body(TestResult* r, ViaCoturn* k, const WrtcAddress* srv)
{
    WrtcIceParInfo pa, pb;
    uint64_t lim = wrtc_now_us() + 8 * SEG;
    while (wrtc_now_us() < lim && !(wrtc_ice_state(k->ag[0]) == WRTC_ICE_CONNECTED && wrtc_ice_state(k->ag[1]) == WRTC_ICE_CONNECTED))
        return_coturn(k);
    T_ASSERT(r, wrtc_ice_state(k->ag[0]) == WRTC_ICE_CONNECTED && wrtc_ice_state(k->ag[1]) == WRTC_ICE_CONNECTED,
             "connect by coturn relay (A %d, B %d, blocked %d)", (int)wrtc_ice_state(k->ag[0]), (int)wrtc_ice_state(k->ag[1]), k->blockedCount);
    wrtc_ice_selected_pair(k->ag[0], &pa);
    wrtc_ice_selected_pair(k->ag[1], &pb);
    T_ASSERT(r, pa.via_relay && pa.local_type == WRTC_ICE_RELAY, "A uses coturn's relay candidate");
    T_ASSERT(r, pb.type_remote == WRTC_ICE_RELAY && wrtc_address_equal(&pb.remote, &pa.local), "B talks to A's relay address");
    T_ASSERT(r, k->blockedCount > 0, "the direct path was tried and blocked");
    for (int i = 0; i < 2; i++)
    {
        WrtcIceRoute route;
        uint8_t tmp[128];
        const char* txt = i == 0 ? "A's coturn" : "B's coturn";
        T_ASSERT(r, wrtc_ice_send(k->ag[i], txt, strlen(txt), tmp, sizeof tmp, &route) == WRTC_OK, "route");
        if (i == 0) T_ASSERT(r, wrtc_address_equal(&route.destination, srv), "A's data goes out to coturn");
        wrtc_udp_send(k->u[i], route.data, route.n, &route.destination);
    }
    lim = wrtc_now_us() + 2 * SEG;
    while (wrtc_now_us() < lim && !(k->data_n[0] && k->data_n[1])) return_coturn(k);
    T_ASSERT(r, k->tam[1] == 10 && memcmp(k->data[1], "A's coturn", 10) == 0 && k->tam[0] == 10 && memcmp(k->data[0], "B's coturn", 10) == 0,
             "data in both directions through coturn");
    wrtc_ice_close(k->ag[0], wrtc_now_us());              /* libera a alocacao no coturn */
    lim = wrtc_now_us() + 300 * MS;
    while (wrtc_now_us() < lim) return_coturn(k);
}

void test_ice_coturn_relay(TestResult* r)
{
    ViaCoturn k;
    WrtcAddress srv, l;
    char u[128], s[128];
    int error = 0, ok = 1;
    t_start(r);
    memset(&k, 0, sizeof k);
    if (!wrtc_test_turn_external(&srv, u, sizeof u, s, sizeof s))
        T_SKIP(r, "coturn not configured (WRTC_TURN_EXTERNAL); run_linux.sh starts one on loopback");
    wrtc_address_loopback(&l, 4, 0);
    for (int i = 0; i < 2 && ok; i++)
    {
        WrtcIceConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.controlando = i == 0;
        k.ag[i] = wrtc_ice_create(&cfg);
        k.u[i] = wrtc_udp_open(&l, &error);
        if (!k.ag[i] || !k.u[i]) { ok = 0; break; }
        wrtc_udp_local(k.u[i], &k.base[i]);
        wrtc_ice_add_base(k.ag[i], &k.base[i]);
    }
    if (ok)
    {
        wrtc_ice_server_turn(k.ag[0], &srv, u, s);
        wrtc_ice_remote_credentials(k.ag[1], wrtc_ice_ufrag(k.ag[0]), wrtc_ice_pwd(k.ag[0]), wrtc_now_us());
        wrtc_ice_remote_credentials(k.ag[0], wrtc_ice_ufrag(k.ag[1]), wrtc_ice_pwd(k.ag[1]), wrtc_now_us());
        wrtc_ice_gather(k.ag[0], wrtc_now_us());
        wrtc_ice_gather(k.ag[1], wrtc_now_us());
        coturn_body(r, &k, &srv);
    }
    else t_failf(r, __FILE__, __LINE__, "agents/sockets (error %d)", error);
    for (int i = 0; i < 2; i++) { wrtc_ice_destroy(k.ag[i]); wrtc_udp_close(k.u[i]); }
}

/* ------------------------------------------------------------------ so_relay e troca_bases */

static void pump_par_turn(WrtcIceAgent* a, const WrtcAddress* base_a, WrtcIceAgent* b, const WrtcAddress* base_b,
                             ServTurn* turn, const WrtcAddress* end_srv, const WrtcAddress* end_rel, uint64_t now)
{
    uint8_t buf[1600];
    WrtcAddress dest;
    WrtcIceEvent ev;
    int base, n, to_cli;
    for (int run_loop = 0; run_loop < 8; run_loop++)
    {
        wrtc_ice_tick(a, now);
        wrtc_ice_tick(b, now);
        int moved = 0;
        while ((n = wrtc_ice_next_send(a, &base, &dest, buf, sizeof buf)) > 0)
        {
            moved = 1;
            if (wrtc_address_equal(&dest, end_srv)) serv_turn_of_client(turn, base_a, buf, (size_t)n, now);
            else if (wrtc_address_equal(&dest, base_b)) wrtc_ice_receive(b, 0, base_a, buf, (size_t)n, now, &ev);
        }
        while ((n = wrtc_ice_next_send(b, &base, &dest, buf, sizeof buf)) > 0)
        {
            moved = 1;
            if (wrtc_address_equal(&dest, end_rel)) serv_turn_of_par(turn, base_b, buf, (size_t)n, now);
            else if (wrtc_address_equal(&dest, base_a)) wrtc_ice_receive(a, 0, base_b, buf, (size_t)n, now, &ev);
        }
        while ((n = serv_turn_output(turn, &dest, &to_cli, buf, sizeof buf)) > 0)
        {
            moved = 1;
            if (to_cli && wrtc_address_equal(&dest, base_a)) wrtc_ice_receive(a, 0, end_srv, buf, (size_t)n, now, &ev);
            else if (!to_cli && wrtc_address_equal(&dest, base_b)) wrtc_ice_receive(b, 0, end_rel, buf, (size_t)n, now, &ev);
        }
        while (wrtc_ice_next_event(a, &ev))
            if (ev.type == WRTC_ICE_EV_CANDIDATE)
            {
                WrtcSdpCandidate c;
                if (wrtc_ice_local_candidate(a, ev.idx, &c) == WRTC_OK) wrtc_ice_add_remote(b, &c, now);
            }
        while (wrtc_ice_next_event(b, &ev))
            if (ev.type == WRTC_ICE_EV_CANDIDATE)
            {
                WrtcSdpCandidate c;
                if (wrtc_ice_local_candidate(b, ev.idx, &c) == WRTC_OK) wrtc_ice_add_remote(a, &c, now);
            }
        if (!moved) break;
    }
}

void test_ice_only_relay_e_switch_bases(TestResult* r)
{
    t_start(r);
    WrtcAddress base_a1, base_a2, base_b1, base_b2, end_stun, end_srv, end_rel;
    wrtc_address_from_text(&base_a1, "192.0.2.10", 5000);
    wrtc_address_from_text(&base_a2, "192.0.2.11", 5001);
    wrtc_address_from_text(&base_b1, "203.0.113.20", 6000);
    wrtc_address_from_text(&base_b2, "203.0.113.21", 6001);
    wrtc_address_from_text(&end_stun, "198.51.100.1", 3478);
    wrtc_address_from_text(&end_srv, "198.51.100.2", 3478);
    wrtc_address_from_text(&end_rel, "198.51.100.2", 49200);

    ServTurn* turn = serv_turn_create(&end_srv, &end_rel, "example.org", "ana", "segredo");
    WrtcIceConfig ca, cb;
    memset(&ca, 0, sizeof ca);
    memset(&cb, 0, sizeof cb);
    ca.controlando = 1;
    ca.so_relay = 1;
    cb.controlando = 0;
    WrtcIceAgent* a = wrtc_ice_create(&ca);
    WrtcIceAgent* b = wrtc_ice_create(&cb);
    if (!turn || !a || !b)
    {
        wrtc_ice_destroy(a);
        wrtc_ice_destroy(b);
        serv_turn_destroy(turn);
        T_ASSERT(r, 0, "create objects");
    }

    uint64_t t = 1 * SEG;
    wrtc_ice_add_base(a, &base_a1);
    wrtc_ice_server_stun(a, &end_stun);
    wrtc_ice_server_turn(a, &end_srv, "ana", "segredo");
    wrtc_ice_add_base(b, &base_b1);
    wrtc_ice_gather(a, t);
    wrtc_ice_gather(b, t);

    /* Com so_relay, A nao emite candidato host nem consulta STUN; o candidato relay traz raddr 0.0.0.0:0. */
    int host_before = wrtc_ice_n_locais(a);
    wrtc_ice_remote_credentials(a, wrtc_ice_ufrag(b), wrtc_ice_pwd(b), t);
    wrtc_ice_remote_credentials(b, wrtc_ice_ufrag(a), wrtc_ice_pwd(a), t);
    {
        WrtcSdpCandidate cb0;
        if (wrtc_ice_local_candidate(b, 0, &cb0) == WRTC_OK) wrtc_ice_add_remote(a, &cb0, t);
    }
    /* Pacote direto de fora do TURN deve ser ignorado em modo so_relay. */
    WrtcIceEvent ev_dir;
    memset(&ev_dir, 0, sizeof ev_dir);
    wrtc_ice_receive(a, 0, &base_b1, (const uint8_t*)"direct", 6, t, &ev_dir);
    int ignored_direct = ev_dir.type == WRTC_ICE_EV_NONE;

    for (int step = 0; step < 60 && !(wrtc_ice_state(a) == WRTC_ICE_CONNECTED && wrtc_ice_state(b) == WRTC_ICE_CONNECTED); step++)
    {
        t += 20 * MS;
        pump_par_turn(a, &base_a1, b, &base_b1, turn, &end_srv, &end_rel, t);
    }
    int con1 = wrtc_ice_state(a) == WRTC_ICE_CONNECTED && wrtc_ice_state(b) == WRTC_ICE_CONNECTED;
    int n_loc_a = wrtc_ice_n_locais(a);
    WrtcSdpCandidate c_rel;
    memset(&c_rel, 0, sizeof c_rel);
    int read_rel = wrtc_ice_local_candidate(a, 0, &c_rel) == WRTC_OK;
    WrtcIceParInfo pa1;
    memset(&pa1, 0, sizeof pa1);
    wrtc_ice_selected_pair(a, &pa1);

    /* Argumentos invalidos em wrtc_ice_change_bases. */
    WrtcAddress invalid;
    memset(&invalid, 0, sizeof invalid);
    int arg_err = wrtc_ice_change_bases(NULL, &base_a2, 1, t) == WRTC_ERROR_ARGUMENT &&
                  wrtc_ice_change_bases(a, NULL, 1, t) == WRTC_ERROR_ARGUMENT &&
                  wrtc_ice_change_bases(a, &base_a2, 0, t) == WRTC_ERROR_ARGUMENT &&
                  wrtc_ice_change_bases(a, &invalid, 1, t) == WRTC_ERROR_ARGUMENT;

    /* Libera alocacao TURN na base antiga antes de trocar os sockets locais dos dois lados. */
    char ufrag_ant[65];
    strcpy(ufrag_ant, wrtc_ice_ufrag(a));
    wrtc_ice_release_relays(a, t);
    pump_par_turn(a, &base_a1, b, &base_b1, turn, &end_srv, &end_rel, t);
    int didRelease = serv_turn_counters(turn)->releases == 1 && !serv_turn_allocated(turn, t);

    int tr_a = wrtc_ice_change_bases(a, &base_a2, 1, t);
    int tr_b = wrtc_ice_change_bases(b, &base_b2, 1, t);
    int ufrag_changed = strcmp(ufrag_ant, wrtc_ice_ufrag(a)) != 0;
    wrtc_ice_remote_credentials(a, wrtc_ice_ufrag(b), wrtc_ice_pwd(b), t);
    wrtc_ice_remote_credentials(b, wrtc_ice_ufrag(a), wrtc_ice_pwd(a), t);
    for (int step = 0; step < 80 && !(wrtc_ice_state(a) == WRTC_ICE_CONNECTED && wrtc_ice_state(b) == WRTC_ICE_CONNECTED); step++)
    {
        t += 20 * MS;
        pump_par_turn(a, &base_a2, b, &base_b2, turn, &end_srv, &end_rel, t);
    }
    int con2 = wrtc_ice_state(a) == WRTC_ICE_CONNECTED && wrtc_ice_state(b) == WRTC_ICE_CONNECTED;
    WrtcIceParInfo pa2;
    memset(&pa2, 0, sizeof pa2);
    wrtc_ice_selected_pair(a, &pa2);
    int alloc2 = serv_turn_counters(turn)->allocations == 2;
    int restarts = wrtc_ice_counters(a)->restarts;

    wrtc_ice_destroy(a);
    wrtc_ice_destroy(b);
    serv_turn_destroy(turn);

    T_ASSERT(r, host_before == 0 && ignored_direct, "relay_only: %d locals before TURN, ignored direct %d", host_before, ignored_direct);
    T_ASSERT(r, con1 && n_loc_a == 1 && read_rel && !strcmp(c_rel.type, "relay") && !strcmp(c_rel.raddr, "0.0.0.0") && c_rel.rport == 0 && pa1.via_relay,
             "con1 %d, local %d, type %s, raddr %s:%u, via_relay %d", con1, n_loc_a, c_rel.type, c_rel.raddr, c_rel.rport, pa1.via_relay);
    T_ASSERT(r, arg_err && didRelease, "invalid args %d, released old TURN %d", arg_err, didRelease);
    T_ASSERT(r, tr_a == WRTC_OK && tr_b == WRTC_OK && ufrag_changed && con2 && alloc2 && restarts >= 1 && wrtc_address_equal(&pa2.remote, &base_b2),
             "swap %d/%d, ufrag %d, con2 %d, alloc2 %d, restarts %d", tr_a, tr_b, ufrag_changed, con2, alloc2, restarts);
}

/* Auditoria 3.3: iniciar ICE outra vez nao renova consentimento do caminho anterior. */
static void body_audit33_consent(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect before the restart");
    uint64_t start = s->now;
    s->block_all = 1;
    run_ate(s, start + 20 * SEG, NULL);
    T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK, "restart at 20 s");
    /* Sinalizacao nova nao e entregue. Nenhuma resposta valida pode renovar o consentimento. */
    wrtc_ice_tick(s->in[0].ag, start + 35 * SEG);
    uint8_t tmp[1600];
    WrtcIceRoute route;
    int rc = wrtc_ice_send(s->in[0].ag, "x", 1, tmp, sizeof tmp, &route);
    T_ASSERT(r, rc == WRTC_ERROR_STATE, "send allowed after 35 s without consent: rc=%d", rc);
}
void test_ice_restart_respects_consent(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_audit33_consent);
}

static void body_restart_consent_live(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    int before_a = wrtc_ice_counters(s->in[0].ag)->consents_ok;
    int before_b = wrtc_ice_counters(s->in[1].ag)->consents_ok;
    T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK, "restart A");
    run_ate(s, s->now + 12 * SEG, NULL); /* sem entregar credenciais novas */
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->consents_ok > before_a &&
                wrtc_ice_counters(s->in[1].ag)->consents_ok > before_b,
             "consent must go on at both ends during a one-sided restart");
    before_a = wrtc_ice_counters(s->in[0].ag)->consents_ok;
    before_b = wrtc_ice_counters(s->in[1].ag)->consents_ok;
    T_ASSERT(r, wrtc_ice_restart(s->in[1].ag, s->now) == WRTC_OK, "reiniciar B");
    run_ate(s, s->now + 12 * SEG, NULL);
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->consents_ok > before_a &&
                wrtc_ice_counters(s->in[1].ag)->consents_ok > before_b,
             "consent must use the previous generation even with both restarting");
    T_ASSERT(r, in_send(s, 0, "old A") == WRTC_OK && in_send(s, 1, "antiga B") == WRTC_OK, "the consented old route sends");
    run_ate(s, s->now + SEG, NULL);
    T_ASSERT(r, received(&s->in[1], "old A") && received(&s->in[0], "antiga B"), "data in both directions");
    T_ASSERT(r, wrtc_ice_counters(s->in[0].ag)->refusals_401 == 0 &&
                wrtc_ice_counters(s->in[1].ag)->refusals_401 == 0, "old credentials authenticate without refusals");
}
void test_ice_restart_keeps_consent(TestResult* r)
{
    Options o = default_value(); with_sim(r, &o, body_restart_consent_live);
}

static void body_restarts_not_extend(TestResult* r, Sim* s)
{
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    uint64_t start = s->now;
    s->block_all = 1;
    run_ate(s, start + 20 * SEG, NULL);
    T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK, "first restart");
    run_ate(s, start + 29 * SEG, NULL);
    T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK, "second restart");
    run_ate(s, start + 35 * SEG, NULL);
    uint8_t tmp[1600]; WrtcIceRoute route;
    T_ASSERT(r, wrtc_ice_send(s->in[0].ag, "x", 1, tmp, sizeof tmp, &route) == WRTC_ERROR_STATE,
             "repeating the restart neither renews consent nor revives the route");
}
void test_ice_restarts_not_extend(TestResult* r)
{
    Options o = default_value(); with_sim(r, &o, body_restarts_not_extend);
}

/* ------------------------------------------------------------------ papel do ICE no reinicio (A3, 4.4) */

static void body_restart_role(TestResult* r, Sim* s)
{
    /* 1) Os dois lados sao nossos: a conexao nao muda o papel no reinicio (so a primeira negociacao
     *    o define), entao reiniciar -- de qualquer lado, e duas vezes -- nao troca papel nenhum.
     * 2) Com um lado que muda de papel (o Chrome deixa controlado quem responde), o agente aceita a
     *    PRIMEIRA redeterminacao sem desempate (4.9); uma segunda, no mesmo reinicio, passa pelo
     *    desempate do RFC 8445 7.3.1.1. Antes aceitava todas: dois lados trocando juntos podiam
     *    oscilar ate o prazo. Aqui as verificacoes do outro lado sao montadas a mao (pede). */
    T_ASSERT(r, run_ate(s, 6 * SEG, connectedCount), "connect");
    int papeis = s->in[0].papeis + s->in[1].papeis;
    for (int turn_in = 0; turn_in < 2; turn_in++)
    {
        int sel_a = s->in[0].selections, sel_b = s->in[1].selections;
        T_ASSERT(r, wrtc_ice_restart(s->in[0].ag, s->now) == WRTC_OK && wrtc_ice_restart(s->in[1].ag, s->now) == WRTC_OK, "reiniciar (%d)", turn_in);
        int quem = turn_in;   /* a credencial de quem oferece chega primeiro */
        wrtc_ice_remote_credentials(s->in[1 - quem].ag, wrtc_ice_ufrag(s->in[quem].ag), wrtc_ice_pwd(s->in[quem].ag), s->now);
        Signal* g = new_signal(s, quem, S_CRED, s->now + 200 * MS);
        strcpy(g->ufrag, wrtc_ice_ufrag(s->in[1 - quem].ag));
        strcpy(g->pwd, wrtc_ice_pwd(s->in[1 - quem].ag));
        for (int i = 0; i < 300 && (s->in[0].selections == sel_a || s->in[1].selections == sel_b); i++) run_ate(s, s->now + 20 * MS, NULL);
        T_ASSERT(r, s->in[0].selections > sel_a && s->in[1].selections > sel_b, "restart %d: both chose a pair again", turn_in);
    }
    T_ASSERT(r, s->in[0].papeis + s->in[1].papeis == papeis && wrtc_ice_controlando(s->in[0].ag) && !wrtc_ice_controlando(s->in[1].ag),
             "both of our sides restarting: no role switch (%d), A controls", s->in[0].papeis + s->in[1].papeis - papeis);

    /* 2) B (controlado) reinicia; o outro lado manda verificacoes com o papel trocado */
    WrtcIceAgent* b = s->in[1].ag;
    T_ASSERT(r, wrtc_ice_restart(b, s->now) == WRTC_OK, "reiniciar B");
    wrtc_ice_remote_credentials(b, "OUTROLADO", "password-of-other-side-123", s->now);
    char user[100];
    snprintf(user, sizeof user, "%s:OUTROLADO", wrtc_ice_ufrag(b));
    WrtcAddress from;
    wrtc_address_from_text(&from, "198.51.100.9", 40000);
    WrtcStunMsg m;
    uint8_t tid[12], br[300];
    int code = 0;
    const WrtcIceCounters* ct = wrtc_ice_counters(b);
    int swaps0 = ct->swaps_de_role, e487 = ct->conflicts_487_sent;
    /* primeira: o outro lado tambem se diz controlado (redeterminou para controlado) -> B aceita e controla */
    int r1 = request(b, &from, user, wrtc_ice_pwd(b), 1, 0, 0, 0, tid, &m, br);
    int c1 = wrtc_ice_controlando(b);
    /* segunda, no mesmo reinicio: agora se diz controlador, com desempate MENOR que o de B -> 487, B segue controlando */
    int r2 = request(b, &from, user, wrtc_ice_pwd(b), 1, 0, 1, 0, tid, &m, br);
    int ok487 = r2 == 1 && wrtc_stun_error(&m, &code, NULL, 0) == WRTC_OK && code == 487;
    int c2 = wrtc_ice_controlando(b);
    printf("Ice.RestartRoleOnlyOnce: first %d (controls %d), second %d code %d (controls %d); swaps %d, 487 %d\n",
           r1, c1, r2, code, c2, ct->swaps_de_role - swaps0, ct->conflicts_487_sent - e487);
    T_ASSERT(r, r1 == 0 && c1 == 1 && ct->swaps_de_role - swaps0 == 1, "the first redetermination of the restart is accepted without 487 (resp %d, controls %d)", r1, c1);
    T_ASSERT(r, ok487 && c2 == 1 && ct->swaps_de_role - swaps0 == 1 && ct->conflicts_487_sent - e487 == 1,
             "the second goes through the tie-breaker: 487 and the role stays (resp %d code %d, controls %d)", r2, code, c2);
}

void test_ice_restart_role_only_one_time(TestResult* r)
{
    Options o = default_value();
    with_sim(r, &o, body_restart_role);
}
