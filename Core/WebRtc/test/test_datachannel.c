//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Datachannel (etapa 2.12): canais de dados (RFC 8831) com o DCEP (RFC 8832), sobre o
//  nosso SCTP.
//
//  Duas pontas na rede simulada (test_network): A e o cliente DTLS (ids pares) e B o servidor
//  (impares). Nos casos de formato, B e uma associacao SCTP crua, que escreve e le as mensagens
//  DCEP byte a byte como o RFC desenha. Cada mensagem leva o proprio numero e um padrao; do outro
//  lado ela e conferida, e a ordem por canal tambem (nos canais ordenados).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_network.h"
#include "datachannel/wrtc_datachannel.h"
#include "sctp/wrtc_sctp.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG NETWORK_SEG
#define MS  NETWORK_MS
#define MAX_REC 4096
#define MAX_LOG 8192
#define MAX_ID  1024

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== pontas */

typedef struct Received { uint16_t channel; int binary; size_t n; uint32_t id; int ok; uint8_t ini[8]; } Received;
typedef struct Registry { WrtcDcEv type; uint16_t channel; int fresh; } Registry;

typedef struct Peer
{
    WrtcDc*  d;
    int      consumes, eco;
    int      connected, assoc_closed, aborted;
    Received rec[MAX_REC];
    int      n_rec, erradas, outside_of_order;
    uint32_t last_id[MAX_ID];
    Registry log[MAX_LOG];
    int      n_log;
    size_t   na_queue_in_warning;
} Peer;

/* SCTP cru do outro lado (casos de formato) */
typedef struct Raw { uint16_t stream; uint32_t ppid; int is_unordered; size_t n; uint8_t d[256]; } Raw;
typedef struct Bruto { WrtcSctp* s; int connected; Raw rec[MAX_REC]; int n_rec; } Bruto;

typedef struct Sim
{
    Network*  r;
    Peer  p[2];
    int    bruto;                                             /* a ponta 1 e o SCTP cru */
    Bruto  b;
} Sim;

/* conteudo: [id 4][tamanho 4][padrao] (as menores de 8 bytes so o padrao) */
static void fills(uint8_t* b, size_t n, uint32_t id)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(id * 131u + i * 7u + 3u);
    if (n >= 8) { wrtc_put_be32(b, id); wrtc_put_be32(b + 4, (uint32_t)n); }
}

/* as de 8 bytes ou mais levam o proprio numero; as curtas o caso confere pela posicao (curta_ok) */
static int check(const uint8_t* b, size_t n, uint32_t* id)
{
    *id = 0;
    if (n < 8) return 1;
    *id = wrtc_be32(b);
    if (wrtc_be32(b + 4) != n) return 0;
    for (size_t i = 8; i < n; i++) if (b[i] != (uint8_t)(*id * 131u + i * 7u + 3u)) return 0;
    return 1;
}

static int short_ok(const Received* x, uint32_t id)
{
    for (size_t i = 0; i < x->n && i < 8; i++) if (x->ini[i] != (uint8_t)(id * 131u + i * 7u + 3u)) return 0;
    return 1;
}

static void note(Peer* p, WrtcDcEv type, uint16_t channel, int fresh)
{
    if (p->n_log < MAX_LOG) { p->log[p->n_log].type = type; p->log[p->n_log].channel = channel; p->log[p->n_log].fresh = fresh; p->n_log++; }
}

static void collects_bruto(Sim* s)
{
    WrtcSctpEvent e;
    while (wrtc_sctp_next_event(s->b.s, &e) == 1)
    {
        if (e.type == WRTC_SCTP_EV_CONNECTED) s->b.connected++;
        if (e.type == WRTC_SCTP_EV_MESSAGE && s->b.n_rec < MAX_REC)
        {
            Raw* c = &s->b.rec[s->b.n_rec++];
            c->stream = e.stream;
            c->ppid = e.ppid;
            c->is_unordered = e.is_unordered;
            c->n = e.n;
            memcpy(c->d, e.data, e.n < sizeof c->d ? e.n : sizeof c->d);
        }
    }
}

static void collects(Network* rd, int k)
{
    Sim* s = (Sim*)rd->owner;
    if (k == 1 && s->bruto) { collects_bruto(s); return; }
    Peer* p = &s->p[k];
    if (!p->consumes) return;
    WrtcDcEvent e;
    WrtcDcInfo inf;
    while (wrtc_dc_next_event(p->d, &e) == 1)
    {
        note(p, e.type, e.channel, e.fresh);
        switch (e.type)
        {
            case WRTC_DC_EV_CONNECTED: p->connected++; break;
            case WRTC_DC_EV_ASSOCIATION_CLOSED: p->assoc_closed++; p->aborted = e.aborted; break;
            case WRTC_DC_EV_QUEUE_LOW: p->na_queue_in_warning = wrtc_dc_queued(p->d, e.channel); break;
            case WRTC_DC_EV_CLOSED: if (e.channel < MAX_ID) p->last_id[e.channel] = 0; break;   /* o id pode voltar */
            case WRTC_DC_EV_MESSAGE:
                if (p->n_rec < MAX_REC)
                {
                    Received* x = &p->rec[p->n_rec++];
                    x->channel = e.channel;
                    x->binary = e.binary;
                    x->n = e.n;
                    x->ok = check(e.data, e.n, &x->id);
                    memcpy(x->ini, e.data, e.n < 8 ? e.n : 8);
                    if (!x->ok) p->erradas++;
                    if (e.n >= 8 && e.channel < MAX_ID && wrtc_dc_info(p->d, e.channel, &inf) == WRTC_OK && !inf.unordered)
                    {
                        if (p->last_id[e.channel] && x->id <= p->last_id[e.channel]) p->outside_of_order++;
                        p->last_id[e.channel] = x->id;
                    }
                }
                if (p->eco) wrtc_dc_send(p->d, e.channel, e.binary, e.data, e.n, rd->now);
                break;
            default: break;
        }
    }
}

static int      dc_receive(void* o, const uint8_t* p, size_t n, uint64_t a) { return wrtc_dc_receive((WrtcDc*)o, p, n, a); }
static int      dc_send(void* o, uint8_t* b, size_t cap, uint64_t a) { return wrtc_dc_next_send((WrtcDc*)o, b, cap, a); }
static void     dc_tick(void* o, uint64_t a) { wrtc_dc_tick((WrtcDc*)o, a); }
static uint64_t dc_deadline(const void* o) { return wrtc_dc_deadline((const WrtcDc*)o); }
static int      sc_receive(void* o, const uint8_t* p, size_t n, uint64_t a) { return wrtc_sctp_receive((WrtcSctp*)o, p, n, a); }
static int      sc_send(void* o, uint8_t* b, size_t cap, uint64_t a) { return wrtc_sctp_next_send((WrtcSctp*)o, b, cap, a); }
static void     sc_tick(void* o, uint64_t a) { wrtc_sctp_tick((WrtcSctp*)o, a); }
static uint64_t sc_deadline(const void* o) { return wrtc_sctp_deadline((const WrtcSctp*)o); }

/* A: cliente DTLS; B: servidor (ou o SCTP cru). 'c' vale para os dois lados (dtls_cliente e posto aqui). */
static Sim* sim_create(const WrtcDcConfig* c, uint32_t seed, int bruto)
{
    Sim* s = (Sim*)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->r = network_create(seed);
    s->bruto = bruto;
    WrtcDcConfig cfg;
    if (c) cfg = *c;
    else memset(&cfg, 0, sizeof cfg);
    for (int k = 0; k < 2; k++)
    {
        cfg.dtls_client = k == 0;
        if (k == 1 && bruto) s->b.s = wrtc_sctp_create(&cfg.sctp, 0);
        else s->p[k].d = wrtc_dc_create(&cfg, 0);
        s->p[k].consumes = 1;
    }
    if (!s->r || !s->p[0].d || (bruto ? !s->b.s : !s->p[1].d))
    {
        network_destroy(s->r);
        wrtc_dc_destroy(s->p[0].d);
        wrtc_dc_destroy(s->p[1].d);
        wrtc_sctp_destroy(s->b.s);
        free(s);
        return NULL;
    }
    s->r->owner = s;
    s->r->collects = collects;
    for (int k = 0; k < 2; k++)
    {
        NetworkPeer* p = &s->r->p[k];
        if (k == 1 && bruto) { p->obj = s->b.s; p->receive = sc_receive; p->next_send = sc_send; p->tick = sc_tick; p->deadline = sc_deadline; }
        else { p->obj = s->p[k].d; p->receive = dc_receive; p->next_send = dc_send; p->tick = dc_tick; p->deadline = dc_deadline; }
    }
    return s;
}

static void sim_destroy(Sim* s)
{
    if (!s) return;
    wrtc_dc_destroy(s->p[0].d);
    wrtc_dc_destroy(s->p[1].d);
    wrtc_sctp_destroy(s->b.s);
    network_destroy(s->r);
    free(s);
}

static void run(Sim* s, uint64_t end, NetworkCondition to) { network_run(s->r, end, to); }

static int connectedCount(Network* rd)
{
    Sim* s = (Sim*)rd->owner;
    return s->p[0].connected && (s->bruto ? s->b.connected : s->p[1].connected);
}

static int connect_to(Sim* s)
{
    wrtc_dc_connect(s->p[0].d, s->r->now);
    if (s->bruto) wrtc_sctp_connect(s->b.s, s->r->now);
    else wrtc_dc_connect(s->p[1].d, s->r->now);
    run(s, s->r->now + 5 * SEG, connectedCount);
    return connectedCount(s->r);
}

static int open_message(Sim* s, int k, const char* label, int not_ord, WrtcDcReliability conf, uint32_t param)
{
    WrtcDcChannelConfig c;
    memset(&c, 0, sizeof c);
    c.label = label;
    c.unordered = not_ord;
    c.reliability = conf;
    c.parametro = param;
    return wrtc_dc_open(s->p[k].d, &c, s->r->now);
}

static int do_send(Sim* s, int k, uint16_t channel, int binary, uint32_t id, size_t n)
{
    static uint8_t b[300 * 1024];
    fills(b, n, id);
    return wrtc_dc_send(s->p[k].d, channel, binary, b, n, s->r->now);
}

/* procura no log da ponta: o evento 'tipo' do canal (novo: -1 qualquer); devolve a posicao ou -1 */
static int in_log(const Peer* p, WrtcDcEv type, uint16_t channel, int fresh)
{
    for (int i = 0; i < p->n_log; i++)
        if (p->log[i].type == type && p->log[i].channel == channel && (fresh < 0 || p->log[i].fresh == fresh)) return i;
    return -1;
}

static int count_log(const Peer* p, WrtcDcEv type)
{
    int n = 0;
    for (int i = 0; i < p->n_log; i++) n += p->log[i].type == type;
    return n;
}

static int count_rec_since(const Peer* p, uint16_t channel, int since)
{
    int n = 0;
    for (int i = since; i < p->n_rec; i++) n += p->rec[i].channel == channel;
    return n;
}

static int count_rec(const Peer* p, uint16_t channel) { return count_rec_since(p, channel, 0); }

/* Percorre os DATA de um pacote SCTP: stream, PPID, bit U, carga. */
typedef void (*PerData)(void* ctx, uint16_t stream, uint32_t ppid, int u, const uint8_t* payload, size_t n);
static void each_data(const uint8_t* p, size_t n, PerData fn, void* ctx)
{
    for (size_t i = 12; i + 4 <= n;)
    {
        uint16_t t = wrtc_be16(p + i + 2);
        if (t < 4 || i + t > n) break;
        if (p[i] == 0 && t >= 16) fn(ctx, wrtc_be16(p + i + 8), wrtc_be32(p + i + 12), (p[i + 1] & 0x04) != 0, p + i + 16, t - 16u);
        i += ((size_t)t + 3) & ~(size_t)3;
    }
}

/* ================================================================== abertura */

void test_dc_opening(TestResult* r)
{
    /* A abre antes da associacao existir; B abre depois. Os dois lados ficam sabendo de tudo pelo
     * OPEN: rotulo, protocolo, ordem, confiabilidade e prioridade */
    t_start(r);
    Sim* s = sim_create(NULL, 1, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    WrtcDcChannelConfig c;
    memset(&c, 0, sizeof c);
    c.label = "a1";
    c.protocol = "p-a";
    int a1 = wrtc_dc_open(s->p[0].d, &c, 0);
    WrtcDcInfo ia;
    wrtc_dc_info(s->p[0].d, (uint16_t)a1, &ia);
    int before = ia.state, ev_before = in_log(&s->p[0], WRTC_DC_EV_OPEN, (uint16_t)a1, 0);
    T_ASSERT(r, connect_to(s), "did not connect");
    memset(&c, 0, sizeof c);
    c.label = "b1";
    c.protocol = "p-b";
    c.unordered = 1;
    c.reliability = WRTC_DC_BY_RETRANSMISSIONS;
    c.parametro = 3;
    c.priority = 512;
    int b1 = wrtc_dc_open(s->p[1].d, &c, s->r->now);
    run(s, s->r->now + 1 * SEG, NULL);
    do_send(s, 0, (uint16_t)a1, 0, 1, 100);
    do_send(s, 1, (uint16_t)a1, 1, 2, 100);
    do_send(s, 0, (uint16_t)b1, 1, 3, 100);
    do_send(s, 1, (uint16_t)b1, 0, 4, 100);
    run(s, s->r->now + 1 * SEG, NULL);
    WrtcDcInfo ib_in_a, ia_in_b, ia_end;
    int e1 = wrtc_dc_info(s->p[0].d, (uint16_t)b1, &ib_in_a), e2 = wrtc_dc_info(s->p[1].d, (uint16_t)a1, &ia_in_b);
    wrtc_dc_info(s->p[0].d, (uint16_t)a1, &ia_end);
    int ok_a = in_log(&s->p[0], WRTC_DC_EV_OPEN, (uint16_t)a1, 0) >= 0 && in_log(&s->p[0], WRTC_DC_EV_OPEN, (uint16_t)b1, 1) >= 0;
    int ok_b = in_log(&s->p[1], WRTC_DC_EV_OPEN, (uint16_t)a1, 1) >= 0 && in_log(&s->p[1], WRTC_DC_EV_OPEN, (uint16_t)b1, 0) >= 0;
    int ra = s->p[0].n_rec, rb = s->p[1].n_rec, err = s->p[0].erradas + s->p[1].erradas;
    int bin_ok = ra == 2 && rb == 2 && s->p[1].rec[0].binary == 0 && s->p[0].rec[0].binary == 1;
    char rot_b[8] = "", prot_b[8] = "", rot_a[8] = "", prot_a[8] = "";
    if (e1 == WRTC_OK) { strncpy(rot_b, ib_in_a.label, 7); strncpy(prot_b, ib_in_a.protocol, 7); }
    if (e2 == WRTC_OK) { strncpy(rot_a, ia_in_b.label, 7); strncpy(prot_a, ia_in_b.protocol, 7); }
    sim_destroy(s);
    T_ASSERT(r, a1 == 0 && b1 == 1, "ids: A (DTLS client) %d, B (server) %d; expected 0 and 1", a1, b1);
    T_ASSERT(r, before == WRTC_DC_OPENING && ev_before < 0, "before the association the channel should be opening (state %d, event %d)", before, ev_before);
    T_ASSERT(r, ok_a && ok_b, "open events: A %d, B %d", ok_a, ok_b);
    T_ASSERT(r, e1 == WRTC_OK && !strcmp(rot_b, "b1") && !strcmp(prot_b, "p-b") && ib_in_a.unordered && ib_in_a.reliability == WRTC_DC_BY_RETRANSMISSIONS
                && ib_in_a.parametro == 3 && ib_in_a.priority == 512 && !ib_in_a.our,
             "B's channel seen on A: '%s' '%s', unordered %d, reliability %d/%u, priority %u, ours %d", rot_b, prot_b, ib_in_a.unordered,
             (int)ib_in_a.reliability, ib_in_a.parametro, ib_in_a.priority, ib_in_a.our);
    T_ASSERT(r, e2 == WRTC_OK && !strcmp(rot_a, "a1") && !strcmp(prot_a, "p-a") && !ia_in_b.unordered && ia_in_b.reliability == WRTC_DC_RELIABLE && ia_in_b.priority == 256,
             "A's channel seen on B: '%s' '%s'", rot_a, prot_a);
    T_ASSERT(r, ia_end.ack && bin_ok && !err, "ACK %d; messages %d and %d (text/binary right %d), %d wrong", ia_end.ack, ra, rb, bin_ok, err);
}

void test_dc_ids(TestResult* r)
{
    /* os dois lados abrem 30 canais no mesmo instante: pares de um lado, impares do outro, nenhum
     * repetido; fechados 10 de cada, os ids voltam a ser usados e a numeracao (SSN) recomeca */
    t_start(r);
    Sim* s = sim_create(NULL, 2, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int ids[2][30], bad = 0;
    char rot[32];
    for (int i = 0; i < 30; i++)
        for (int k = 0; k < 2; k++)
        {
            snprintf(rot, sizeof rot, "%c-%d", 'A' + k, i);
            ids[k][i] = open_message(s, k, rot, 0, WRTC_DC_RELIABLE, 0);
            if (ids[k][i] < 0 || ids[k][i] % 2 != k) bad++;
        }
    run(s, s->r->now + 2 * SEG, NULL);
    int fresh_list[2] = { 0, 0 }, labels = 0;
    WrtcDcInfo inf;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < 30; i++)
        {
            fresh_list[1 - k] += in_log(&s->p[1 - k], WRTC_DC_EV_OPEN, (uint16_t)ids[k][i], 1) >= 0;
            snprintf(rot, sizeof rot, "%c-%d", 'A' + k, i);
            if (wrtc_dc_info(s->p[1 - k].d, (uint16_t)ids[k][i], &inf) == WRTC_OK && !strcmp(inf.label, rot)) labels++;
        }
    for (int i = 0; i < 10; i++) { wrtc_dc_close(s->p[0].d, (uint16_t)ids[0][i], s->r->now); wrtc_dc_close(s->p[1].d, (uint16_t)ids[1][i], s->r->now); }
    run(s, s->r->now + 2 * SEG, NULL);
    int closed_count = count_log(&s->p[0], WRTC_DC_EV_CLOSED) + count_log(&s->p[1], WRTC_DC_EV_CLOSED);
    /* reabre: os menores livres de cada paridade; mensagens nos ids reusados */
    int reused = 0, n_msg = 0;
    for (int i = 0; i < 10; i++)
        for (int k = 0; k < 2; k++)
        {
            int id = open_message(s, k, "again", 0, WRTC_DC_RELIABLE, 0);
            reused += id == ids[k][i];
        }
    run(s, s->r->now + 1 * SEG, NULL);
    for (int i = 0; i < 10; i++)
        for (int k = 0; k < 2; k++)
            for (int m = 0; m < 3; m++) n_msg += do_send(s, k, (uint16_t)ids[k][i], 1, (uint32_t)(1000 * i + m + 1), 200) == WRTC_OK;
    run(s, s->r->now + 2 * SEG, NULL);
    int rec = s->p[0].n_rec + s->p[1].n_rec, err = s->p[0].erradas + s->p[1].erradas, out_of_window = s->p[0].outside_of_order + s->p[1].outside_of_order;
    sim_destroy(s);
    T_ASSERT(r, !bad, "%d ids outside the DTLS role parity (or refused)", bad);
    T_ASSERT(r, fresh_list[0] == 30 && fresh_list[1] == 30 && labels == 60, "opened by the peer: A saw %d, B saw %d; right labels %d of 60", fresh_list[0], fresh_list[1], labels);
    T_ASSERT(r, closed_count == 40, "%d close events (expected 20 channels x 2 sides)", closed_count);
    T_ASSERT(r, reused == 20 && n_msg == 60 && rec == 60 && !err && !out_of_window, "ids reused %d of 20; messages %d sent, %d received, %d wrong, %d out of order", reused, n_msg, rec, err, out_of_window);
}

/* ================================================================== mensagens */

void test_dc_tamanhos(TestResult* r)
{
    static const size_t T[] = { 0, 1, 2, 7, 8, 1171, 1172, 1173, 16384, 65535, 65536, 262144 };
    const int N = (int)(sizeof T / sizeof T[0]);
    t_start(r);
    WrtcDcConfig c;
    memset(&c, 0, sizeof c);
    c.max_message_remote = 262144;
    Sim* s = sim_create(&c, 3, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int ch = open_message(s, 0, "sizes", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    int errors = 0;
    for (int i = 0; i < N; i++)
        for (int bin = 0; bin < 2; bin++)
            for (int k = 0; k < 2; k++) errors += do_send(s, k, (uint16_t)ch, bin, (uint32_t)(2 * i + bin + 1), T[i]) != WRTC_OK;
    int large = do_send(s, 0, (uint16_t)ch, 1, 999, 262145);
    run(s, s->r->now + 30 * SEG, NULL);
    int certos = 0;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < s->p[k].n_rec && i < 2 * N; i++)
        {
            const Received* x = &s->p[k].rec[i];
            size_t t = T[i / 2];
            /* canal ordenado e confiavel: a i-esima recebida e a de numero i + 1 */
            int conteudo = t >= 8 ? x->ok && x->id == (uint32_t)(i + 1) : short_ok(x, (uint32_t)(i + 1));
            if (x->n == t && x->binary == (i % 2) && conteudo) certos++;
        }
    int rec = s->p[0].n_rec + s->p[1].n_rec, err = s->p[0].erradas + s->p[1].erradas;
    sim_destroy(s);
    /* com o padrao do RFC 8841 (sem a=max-message-size): 64 KB */
    s = sim_create(NULL, 4, 0);
    T_ASSERT(r, s != NULL && connect_to(s), "second association");
    ch = open_message(s, 0, "default", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    int fits = do_send(s, 0, (uint16_t)ch, 1, 1, 65536), passes = do_send(s, 0, (uint16_t)ch, 1, 2, 65537);
    sim_destroy(s);
    T_ASSERT(r, !errors && large == WRTC_ERROR_SUPPORT, "send: %d errors; 256 KB + 1 gave %d", errors, large);
    T_ASSERT(r, rec == 4 * N && certos == 4 * N && !err, "%d of %d messages right (received %d, %d with wrong content)", certos, 4 * N, rec, err);
    T_ASSERT(r, fits == WRTC_OK && passes == WRTC_ERROR_SUPPORT, "without a=max-message-size: 64 KB gave %d, 64 KB + 1 gave %d", fits, passes);
}

void test_dc_order(TestResult* r)
{
    /* rede ruim: no canal ordenado tudo chega em ordem; no nao ordenado (confiavel) tudo chega,
     * sem esperar pelos perdidos (alguma fora de ordem prova que nao ha fila de reordenacao) */
    t_start(r);
    Sim* s = sim_create(NULL, 5, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    for (int k = 0; k < 2; k++) { s->r->e[k].loss_pm = 50; s->r->e[k].reorder_pm = 200; s->r->e[k].reorder_us = 30000; s->r->e[k].variation_us = 5000; }
    T_ASSERT(r, connect_to(s), "did not connect");
    int o = open_message(s, 0, "ordenado", 0, WRTC_DC_RELIABLE, 0), u = open_message(s, 0, "loose", 1, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 2 * SEG, NULL);
    uint32_t silence = 77;
    for (int i = 0; i < 300; i++)
    {
        silence = silence * 1103515245u + 12345u;
        size_t n = 8 + (silence >> 8) % 2000;
        do_send(s, 0, (uint16_t)o, 1, (uint32_t)(i + 1), n);
        do_send(s, 0, (uint16_t)u, 1, (uint32_t)(i + 1), n);
        if (i % 10 == 0) run(s, s->r->now + 20 * MS, NULL);
    }
    run(s, s->r->now + 60 * SEG, NULL);
    int in = count_rec(&s->p[1], (uint16_t)o), nu = count_rec(&s->p[1], (uint16_t)u), outside_u = 0, repeatedCount = 0;
    uint32_t last = 0;
    static char seen[301];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < s->p[1].n_rec; i++)
    {
        const Received* x = &s->p[1].rec[i];
        if (x->channel != (uint16_t)u || x->id > 300) continue;
        if (x->id < last) outside_u++;
        last = x->id;
        if (seen[x->id]++) repeatedCount++;
    }
    int out_of_window = s->p[1].outside_of_order, err = s->p[1].erradas;
    long long droppedPkts = s->r->droppedPkts;
    sim_destroy(s);
    if (verbose()) printf("  %lld packets dropped; ordered %d of 300, loose %d of 300 (%d out of order)\n", droppedPkts, in, nu, outside_u);
    T_ASSERT(r, in == 300 && !out_of_window && !err, "ordered: %d of 300, %d out of order, %d wrong", in, out_of_window, err);
    T_ASSERT(r, nu == 300 && !repeatedCount && outside_u > 0, "unordered: %d of 300, %d repeated, %d out of order (there should be some)", nu, repeatedCount, outside_u);
}

/* o que A manda num canal nao ordenado antes e depois de saber do ACK */
typedef struct Ack { Sim* s; uint16_t channel; int didDrop, before_u, before, after_u, after; } Ack;

static void looks_data(void* ctx, uint16_t stream, uint32_t ppid, int u, const uint8_t* payload, size_t n)
{
    Ack* a = (Ack*)ctx;
    WrtcDcInfo inf;
    (void)payload; (void)n;
    if (stream != a->channel || (ppid != 51 && ppid != 53)) return;
    wrtc_dc_info(a->s->p[0].d, stream, &inf);
    if (inf.ack) { a->after++; a->after_u += u; }
    else { a->before++; a->before_u += u; }
}

typedef struct Dcep { int found; uint16_t channel; } Dcep;
static void find_dcep(void* ctx, uint16_t stream, uint32_t ppid, int u, const uint8_t* payload, size_t n)
{
    Dcep* x = (Dcep*)ctx;
    (void)u; (void)n;
    if (ppid == 50 && stream == x->channel && payload[0] == 0x02) x->found = 1;
}

static int holds_ack(Network* rd, int from, uint8_t* p, size_t n)
{
    Ack* a = (Ack*)rd->data;
    if (from == 0) { each_data(p, n, looks_data, a); return 0; }
    Dcep x = { 0, a->channel };
    each_data(p, n, find_dcep, &x);
    if (x.found && !a->didDrop) { a->didDrop = 1; return 1; }   /* o 1o ACK se perde: volta pelo T3 */
    return 0;
}

void test_dc_ordered_ate_o_ack(TestResult* r)
{
    /* RFC 8832 6: ate o ACK chegar, quem abriu manda ordenado (para nao passar na frente do OPEN) */
    t_start(r);
    Sim* s = sim_create(NULL, 6, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    Ack a;
    memset(&a, 0, sizeof a);
    a.s = s;
    int ch = open_message(s, 0, "loose", 1, WRTC_DC_RELIABLE, 0);
    a.channel = (uint16_t)ch;
    s->r->hook = holds_ack;
    s->r->data = &a;
    for (int i = 0; i < 10; i++) do_send(s, 0, (uint16_t)ch, 1, (uint32_t)(i + 1), 300);
    run(s, s->r->now + 300 * MS, NULL);
    for (int i = 0; i < 10; i++) do_send(s, 0, (uint16_t)ch, 1, (uint32_t)(i + 11), 300);
    run(s, s->r->now + 3 * SEG, NULL);
    WrtcDcInfo inf;
    wrtc_dc_info(s->p[0].d, (uint16_t)ch, &inf);
    for (int i = 0; i < 10; i++) do_send(s, 0, (uint16_t)ch, 1, (uint32_t)(i + 21), 300);
    run(s, s->r->now + 1 * SEG, NULL);
    int rec = s->p[1].n_rec;
    sim_destroy(s);
    T_ASSERT(r, a.didDrop && inf.ack, "scenario: ACK dropped %d, ACK arrived later %d", a.didDrop, inf.ack);
    T_ASSERT(r, a.before >= 20 && a.before_u == 0, "before the ACK: %d DATA, %d unordered (should be 0)", a.before, a.before_u);
    T_ASSERT(r, a.after >= 10 && a.after_u == a.after && rec == 30, "after the ACK: %d DATA, %d unordered; %d of 30 messages", a.after, a.after_u, rec);
}

/* ================================================================== confiabilidade parcial */

void test_dc_partial(TestResult* r)
{
    /* 20% de perda de A para B: o canal sem retransmissao e o de 100 ms de vida perdem mensagens;
     * o confiavel ao lado recebe tudo; o FORWARD-TSN fecha a conta (nada pendente no fim) */
    t_start(r);
    Sim* s = sim_create(NULL, 7, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int zero = open_message(s, 0, "no-retransmission", 1, WRTC_DC_BY_RETRANSMISSIONS, 0);
    int life = open_message(s, 0, "life-100ms", 0, WRTC_DC_BY_TIME, 100);
    int conf = open_message(s, 0, "confiavel", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    WrtcDcInfo iz, iv;
    wrtc_dc_info(s->p[1].d, (uint16_t)zero, &iz);
    wrtc_dc_info(s->p[1].d, (uint16_t)life, &iv);
    s->r->e[0].loss_pm = 200;
    for (int i = 0; i < 200; i++)
    {
        do_send(s, 0, (uint16_t)zero, 1, (uint32_t)(i + 1), 500);
        do_send(s, 0, (uint16_t)life, 1, (uint32_t)(i + 1), 500);
        do_send(s, 0, (uint16_t)conf, 1, (uint32_t)(i + 1), 500);
        run(s, s->r->now + 20 * MS, NULL);
    }
    s->r->e[0].loss_pm = 0;
    run(s, s->r->now + 60 * SEG, NULL);
    int nz = count_rec(&s->p[1], (uint16_t)zero), nv = count_rec(&s->p[1], (uint16_t)life), nc = count_rec(&s->p[1], (uint16_t)conf);
    int out_of_window = s->p[1].outside_of_order, err = s->p[1].erradas;
    size_t pend = wrtc_sctp_pending(wrtc_dc_sctp(s->p[0].d));
    long long abandoned_count = wrtc_sctp_counters(wrtc_dc_sctp(s->p[0].d))->abandoned_count;
    sim_destroy(s);
    if (verbose()) printf("  without retransmission %d of 200, 100 ms lifetime %d of 200, reliable %d of 200; %lld abandoned\n", nz, nv, nc, abandoned_count);
    T_ASSERT(r, iz.reliability == WRTC_DC_BY_RETRANSMISSIONS && iz.parametro == 0 && iz.unordered && iv.reliability == WRTC_DC_BY_TIME && iv.parametro == 100 && !iv.unordered,
             "the OPEN carried the wrong type: %d/%u and %d/%u", (int)iz.reliability, iz.parametro, (int)iv.reliability, iv.parametro);
    T_ASSERT(r, nc == 200 && !out_of_window && !err, "reliable: %d of 200 (out of order %d, wrong %d)", nc, out_of_window, err);
    T_ASSERT(r, nz > 100 && nz < 200 && nv > 100 && nv < 200, "partial: without retransmission %d, 100 ms lifetime %d (expected to lose some)", nz, nv);
    T_ASSERT(r, pend == 0 && abandoned_count > 0, "%zu bytes pending at the end, %lld abandoned", pend, abandoned_count);
}

/* ================================================================== fechamento */

typedef struct Opens { uint16_t channel; int n; } Opens;
static void count_open(void* ctx, uint16_t stream, uint32_t ppid, int u, const uint8_t* payload, size_t n)
{
    Opens* o = (Opens*)ctx;
    (void)u; (void)n;
    if (ppid == 50 && stream == o->channel && payload[0] == 0x03) o->n++;
}
static int looks_opens(Network* rd, int from, uint8_t* p, size_t n) { if (from == 0) each_data(p, n, count_open, rd->data); return 0; }

void test_dc_closing(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 8, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    /* canal fechado antes de a associacao abrir: some sem OPEN */
    Opens op = { 0, 0 };
    s->r->hook = looks_opens;
    s->r->data = &op;
    int early = open_message(s, 0, "cedo", 0, WRTC_DC_RELIABLE, 0);
    op.channel = (uint16_t)early;
    int fc = wrtc_dc_close(s->p[0].d, (uint16_t)early, 0);
    collects(s->r, 0);
    int closed_early = in_log(&s->p[0], WRTC_DC_EV_CLOSED, (uint16_t)early, -1);
    T_ASSERT(r, connect_to(s), "did not connect");
    run(s, s->r->now + 500 * MS, NULL);
    int opens_early = op.n;
    int c1 = open_message(s, 0, "c1", 0, WRTC_DC_RELIABLE, 0), c2 = open_message(s, 0, "c2", 0, WRTC_DC_RELIABLE, 0), c3 = open_message(s, 1, "c3", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    /* A fecha c1 logo depois de 10 mensagens: elas chegam antes do fechamento */
    for (int i = 0; i < 10; i++) do_send(s, 0, (uint16_t)c1, 1, (uint32_t)(i + 1), 3000);
    int f1 = wrtc_dc_close(s->p[0].d, (uint16_t)c1, s->r->now);
    int after = do_send(s, 0, (uint16_t)c1, 1, 99, 10);
    run(s, s->r->now + 2 * SEG, NULL);
    int msgs_c1 = count_rec(&s->p[1], (uint16_t)c1);
    int last_msg = -1, pos_closing = in_log(&s->p[1], WRTC_DC_EV_CLOSING, (uint16_t)c1, -1), pos_closed_b = in_log(&s->p[1], WRTC_DC_EV_CLOSED, (uint16_t)c1, -1);
    for (int i = 0; i < s->p[1].n_log; i++) if (s->p[1].log[i].type == WRTC_DC_EV_MESSAGE && s->p[1].log[i].channel == (uint16_t)c1) last_msg = i;
    int pos_closed_a = in_log(&s->p[0], WRTC_DC_EV_CLOSED, (uint16_t)c1, -1);
    /* B fecha c3; c2 segue */
    wrtc_dc_close(s->p[1].d, (uint16_t)c3, s->r->now);
    run(s, s->r->now + 2 * SEG, NULL);
    int c3_a = in_log(&s->p[0], WRTC_DC_EV_CLOSED, (uint16_t)c3, -1), c3_b = in_log(&s->p[1], WRTC_DC_EV_CLOSED, (uint16_t)c3, -1);
    int c2_ok = do_send(s, 0, (uint16_t)c2, 0, 500, 100) == WRTC_OK;
    /* reabre: o id de c1 volta, do SSN 0 dos dois lados */
    int c4 = open_message(s, 0, "c4", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    int since = s->p[1].n_rec;                                /* o id e o mesmo de c1: conta so o que vem agora */
    for (int i = 0; i < 5; i++) do_send(s, 0, (uint16_t)c4, 1, (uint32_t)(i + 1), 100);
    run(s, s->r->now + 1 * SEG, NULL);
    WrtcDcInfo i4;
    int e4 = wrtc_dc_info(s->p[1].d, (uint16_t)c4, &i4);
    char rot4[8] = "";
    if (e4 == WRTC_OK) strncpy(rot4, i4.label, 7);
    int msgs_c4 = count_rec_since(&s->p[1], (uint16_t)c4, since), c2_b = count_rec(&s->p[1], (uint16_t)c2), out_of_window = s->p[1].outside_of_order, err = s->p[1].erradas;
    sim_destroy(s);
    T_ASSERT(r, fc == WRTC_OK && closed_early >= 0 && opens_early == 0, "channel closed before the association: close %d, event %d, OPEN sent %d", fc, closed_early, opens_early);
    T_ASSERT(r, f1 == WRTC_OK && after == WRTC_ERROR_STATE, "close gave %d; sending after closing gave %d", f1, after);
    T_ASSERT(r, msgs_c1 == 10 && last_msg >= 0 && pos_closing > last_msg && pos_closed_b > pos_closing && pos_closed_a >= 0,
             "c1: %d of 10 before the close; on B the last message at %d, closing at %d, closed at %d; on A closed at %d", msgs_c1, last_msg, pos_closing, pos_closed_b, pos_closed_a);
    T_ASSERT(r, c3_a >= 0 && c3_b >= 0 && c2_ok && c2_b == 1, "closed by B: A %d, B %d; c2 went on %d (%d on B)", c3_a, c3_b, c2_ok, c2_b);
    T_ASSERT(r, c4 == c1 && e4 == WRTC_OK && !strcmp(rot4, "c4") && msgs_c4 == 5 && !out_of_window && !err, "reopened: id %d (c1's was %d), label '%s' on B, %d of 5 messages", c4, c1, rot4, msgs_c4);
}

void test_dc_closing_wait(TestResult* r)
{
    /* A fecha o canal com 20 x 64 KB de B ainda a caminho: o canal so fecha quando o outro lado
     * zera o sentido dele, e isso so depois de mandar a fila. Nada do que B mandou se perde */
    t_start(r);
    Sim* s = sim_create(NULL, 16, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int ch = open_message(s, 0, "long", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    for (int i = 0; i < 20; i++) do_send(s, 1, (uint16_t)ch, 1, (uint32_t)(i + 1), 65536);
    run(s, s->r->now + 50 * MS, NULL);                    /* comecou a chegar */
    int before = count_rec(&s->p[0], (uint16_t)ch);
    wrtc_dc_close(s->p[0].d, (uint16_t)ch, s->r->now);
    int of_b = do_send(s, 1, (uint16_t)ch, 1, 21, 10);         /* B ainda nao sabe: vale e chega */
    run(s, s->r->now + 100 * MS, NULL);
    WrtcDcInfo ib;
    wrtc_dc_info(s->p[1].d, (uint16_t)ch, &ib);
    int of_b2 = do_send(s, 1, (uint16_t)ch, 1, 99, 10);        /* B ja esta fechando: recusa */
    run(s, s->r->now + 30 * SEG, NULL);
    int after = count_rec(&s->p[0], (uint16_t)ch), last_value = -1;
    for (int i = 0; i < s->p[0].n_log; i++) if (s->p[0].log[i].type == WRTC_DC_EV_MESSAGE && s->p[0].log[i].channel == (uint16_t)ch) last_value = i;
    int closed_a = in_log(&s->p[0], WRTC_DC_EV_CLOSED, (uint16_t)ch, -1), closed_b = in_log(&s->p[1], WRTC_DC_EV_CLOSED, (uint16_t)ch, -1);
    long long discarded = wrtc_dc_counters(s->p[0].d)->discarded;
    int err = s->p[0].erradas, out_of_window = s->p[0].outside_of_order;
    sim_destroy(s);
    T_ASSERT(r, before < 20 && of_b == WRTC_OK && ib.state == WRTC_DC_CLOSING && of_b2 == WRTC_ERROR_STATE,
             "scenario: %d of 20 had already arrived on close; B sent right away (%d), then it was at %d and sending gave %d", before, of_b, (int)ib.state, of_b2);
    T_ASSERT(r, after == 21 && !discarded && !err && !out_of_window, "%d of 21 arrived (%lld discarded, %d wrong, %d out of order)", after, discarded, err, out_of_window);
    T_ASSERT(r, closed_a > last_value && closed_b >= 0, "on A the close came at %d, the last message at %d; B closed %d", closed_a, last_value, closed_b);
}

/* ================================================================== negociado */

typedef struct WithoutDcep { uint16_t channel; int n; } WithoutDcep;
static void count_dcep(void* ctx, uint16_t stream, uint32_t ppid, int u, const uint8_t* payload, size_t n)
{
    WithoutDcep* x = (WithoutDcep*)ctx;
    (void)u; (void)payload; (void)n;
    if (ppid == 50 && stream == x->channel) x->n++;
}
static int looks_dcep(Network* rd, int from, uint8_t* p, size_t n) { (void)from; each_data(p, n, count_dcep, rd->data); return 0; }

void test_dc_negotiated(TestResult* r)
{
    /* negotiated: os dois lados criam o canal 7 (impar, mesmo no cliente: o id e combinado fora),
     * nenhum DCEP passa por ele, e o nao ordenado ja sai nao ordenado */
    t_start(r);
    Sim* s = sim_create(NULL, 9, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    WithoutDcep x = { 7, 0 };
    s->r->hook = looks_dcep;
    s->r->data = &x;
    WrtcDcChannelConfig c;
    memset(&c, 0, sizeof c);
    c.label = "neg";
    c.negotiated = 1;
    c.id = 7;
    c.unordered = 1;
    int a = wrtc_dc_open(s->p[0].d, &c, 0), b = wrtc_dc_open(s->p[1].d, &c, 0), repeated = wrtc_dc_open(s->p[0].d, &c, 0);
    T_ASSERT(r, connect_to(s), "did not connect");
    run(s, s->r->now + 100 * MS, NULL);
    WrtcDcInfo ia;
    wrtc_dc_info(s->p[0].d, 7, &ia);
    for (int i = 0; i < 20; i++) { do_send(s, 0, 7, 1, (uint32_t)(i + 1), 500); do_send(s, 1, 7, 0, (uint32_t)(i + 1), 500); }
    run(s, s->r->now + 2 * SEG, NULL);
    int ra = count_rec(&s->p[0], 7), rb = count_rec(&s->p[1], 7), ab_a = in_log(&s->p[0], WRTC_DC_EV_OPEN, 7, 0), ab_b = in_log(&s->p[1], WRTC_DC_EV_OPEN, 7, 0);
    int err = s->p[0].erradas + s->p[1].erradas;
    sim_destroy(s);
    T_ASSERT(r, a == 7 && b == 7 && repeated == WRTC_ERROR_ARGUMENT, "open negotiated: %d and %d; the same id again gave %d", a, b, repeated);
    T_ASSERT(r, ab_a >= 0 && ab_b >= 0 && ia.ack && ia.negotiated, "open on both sides when the association opened (%d, %d), ack %d", ab_a, ab_b, ia.ack);
    T_ASSERT(r, x.n == 0 && ra == 20 && rb == 20 && !err, "%d DCEP messages on the negotiated channel; %d and %d of 20 messages", x.n, ra, rb);
}

/* ================================================================== fila */

void test_dc_little_na_queue(TestResult* r)
{
    /* bufferedAmount e bufferedamountlow: 16 x 64 KB na fila, limiar de 64 KB: um aviso so, quando
     * a fila baixa ate ele; com limiar 0, o aviso vem quando a fila esvazia */
    t_start(r);
    Sim* s = sim_create(NULL, 10, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int ch = open_message(s, 0, "queue", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 1 * SEG, NULL);
    wrtc_dc_threshold(s->p[0].d, (uint16_t)ch, 65536);
    for (int i = 0; i < 16; i++) do_send(s, 0, (uint16_t)ch, 1, (uint32_t)(i + 1), 65536);
    size_t full = wrtc_dc_queued(s->p[0].d, (uint16_t)ch);
    run(s, s->r->now + 30 * SEG, NULL);
    int warnings = count_log(&s->p[0], WRTC_DC_EV_QUEUE_LOW);
    size_t in_warning = s->p[0].na_queue_in_warning, empty = wrtc_dc_queued(s->p[0].d, (uint16_t)ch);
    wrtc_dc_threshold(s->p[0].d, (uint16_t)ch, 0);
    do_send(s, 0, (uint16_t)ch, 1, 100, 5000);
    network_drain(s->r, 0);                                      /* saiu para a rede, sem confirmacao ainda */
    size_t left = wrtc_dc_queued(s->p[0].d, (uint16_t)ch), in_flight = wrtc_sctp_stream_pending(wrtc_dc_sctp(s->p[0].d), (uint16_t)ch);
    run(s, s->r->now + 5 * SEG, NULL);
    int warnings0 = count_log(&s->p[0], WRTC_DC_EV_QUEUE_LOW) - warnings;
    size_t in_warning0 = s->p[0].na_queue_in_warning;
    int rec = s->p[1].n_rec;
    sim_destroy(s);
    T_ASSERT(r, full == 16 * 65536, "queued right after sending: %zu (expected %u)", full, 16u * 65536u);
    T_ASSERT(r, warnings == 1 && in_warning <= 65536 && in_warning > 0 && empty == 0, "64 KB threshold: %d warnings, queued at the warning %zu, at the end %zu", warnings, in_warning, empty);
    T_ASSERT(r, warnings0 == 1 && in_warning0 == 0 && rec == 17, "threshold 0: %d warnings, queued at the warning %zu; %d of 17 messages", warnings0, in_warning0, rec);
    T_ASSERT(r, left == 0 && in_flight == 5000, "queued counts what has not left yet: %zu (in flight without ack: %zu)", left, in_flight);
}

/* ================================================================== fim da associacao */

void test_dc_association(TestResult* r)
{
    /* SHUTDOWN: o que estava na fila chega, os canais fecham e vem o fim da associacao, nos dois
     * lados; ABORT: idem, marcado abortado. Depois, abrir canal da erro */
    t_start(r);
    for (int do_abort = 0; do_abort < 2; do_abort++)
    {
        Sim* s = sim_create(NULL, (uint32_t)(11 + do_abort), 0);
        T_ASSERT(r, s != NULL, "simulacao");
        T_ASSERT(r, connect_to(s), "did not connect");
        int ids[3];
        for (int i = 0; i < 3; i++) ids[i] = open_message(s, i % 2, "c", 0, WRTC_DC_RELIABLE, 0);
        run(s, s->r->now + 1 * SEG, NULL);
        if (!do_abort) for (int i = 0; i < 10; i++) do_send(s, 0, (uint16_t)ids[0], 1, (uint32_t)(i + 1), 4000);
        int e = wrtc_dc_shutdown(s->p[0].d, do_abort, s->r->now);
        run(s, s->r->now + 10 * SEG, NULL);
        int closed[2] = { 0, 0 }, end[2], ab[2], after = open_message(s, 0, "later", 0, WRTC_DC_RELIABLE, 0);
        for (int k = 0; k < 2; k++)
        {
            for (int i = 0; i < 3; i++) closed[k] += in_log(&s->p[k], WRTC_DC_EV_CLOSED, (uint16_t)ids[i], -1) >= 0;
            end[k] = s->p[k].assoc_closed;
            ab[k] = s->p[k].aborted;
        }
        int rec = s->p[1].n_rec;
        sim_destroy(s);
        T_ASSERT(r, e == WRTC_OK && closed[0] == 3 && closed[1] == 3 && end[0] == 1 && end[1] == 1 && ab[0] == do_abort && ab[1] == do_abort,
                 "%s: channels closed %d and %d, association end %d and %d, aborted %d and %d", do_abort ? "ABORT" : "SHUTDOWN", closed[0], closed[1], end[0], end[1], ab[0], ab[1]);
        T_ASSERT(r, after == WRTC_ERROR_STATE && (do_abort || rec == 10), "%s: opening afterwards gave %d; %d of 10 queued messages", do_abort ? "ABORT" : "SHUTDOWN", after, rec);
    }
}

/* ================================================================== formato (SCTP cru do outro lado) */

static int bruto_send(Sim* s, uint16_t stream, uint32_t ppid, int not_ord, const void* d, size_t n)
{
    WrtcSctpMessage m;
    memset(&m, 0, sizeof m);
    m.stream = stream;
    m.ppid = ppid;
    m.is_unordered = not_ord;
    m.max_retransmissions = -1;
    return wrtc_sctp_send(s->b.s, &m, d, n, s->r->now);
}

static const Raw* bruto_find(const Sim* s, uint16_t stream, uint32_t ppid, int a_from)
{
    for (int i = a_from; i < s->b.n_rec; i++) if (s->b.rec[i].stream == stream && s->b.rec[i].ppid == ppid) return &s->b.rec[i];
    return NULL;
}

void test_dc_format(TestResult* r)
{
    /* As mensagens DCEP e os PPID byte a byte como o RFC 8832 (5.1, 5.2) e o RFC 8831 (8) desenham,
     * dos dois lados: o que o nosso escreve e conferido pelo SCTP cru, e o que o cru escreve a mao
     * o nosso entende */
    t_start(r);
    Sim* s = sim_create(NULL, 13, 1);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    WrtcDcChannelConfig c;
    memset(&c, 0, sizeof c);
    c.label = "chat";
    c.protocol = "wrtc";
    c.unordered = 1;
    c.reliability = WRTC_DC_BY_TIME;
    c.parametro = 1500;
    c.priority = 512;
    int ch = wrtc_dc_open(s->p[0].d, &c, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    /* 1) o OPEN que escrevemos */
    static const uint8_t OPEN[] = { 0x03, 0x82, 0x02, 0x00, 0x00, 0x00, 0x05, 0xDC, 0x00, 0x04, 0x00, 0x04, 'c', 'h', 'a', 't', 'w', 'r', 't', 'c' };
    const Raw* o = bruto_find(s, (uint16_t)ch, 50, 0);
    int open_ok = o && o->n == sizeof OPEN && !memcmp(o->d, OPEN, sizeof OPEN) && !o->is_unordered;
    size_t n_open = o ? o->n : 0;
    /* 2) antes do ACK, mesmo nao ordenado, o dado vai ordenado; o ACK escrito a mao vale */
    wrtc_dc_send(s->p[0].d, (uint16_t)ch, 0, "x", 1, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    const Raw* x1 = bruto_find(s, (uint16_t)ch, 51, 0);
    int before_ord = x1 && x1->n == 1 && x1->d[0] == 'x' && !x1->is_unordered;
    static const uint8_t ACK = 0x02;
    bruto_send(s, (uint16_t)ch, 50, 0, &ACK, 1);
    run(s, s->r->now + 500 * MS, NULL);
    WrtcDcInfo inf;
    wrtc_dc_info(s->p[0].d, (uint16_t)ch, &inf);
    int mark = s->b.n_rec;
    wrtc_dc_send(s->p[0].d, (uint16_t)ch, 0, "y", 1, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    const Raw* x2 = bruto_find(s, (uint16_t)ch, 51, mark);
    int after_loose = x2 && x2->is_unordered;
    /* 3) um OPEN escrito a mao (confiavel por retransmissoes: 2; prioridade 256; rotulo "abc") */
    static const uint8_t OPEN2[] = { 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 'a', 'b', 'c' };
    mark = s->b.n_rec;
    bruto_send(s, 1, 50, 0, OPEN2, sizeof OPEN2);
    run(s, s->r->now + 500 * MS, NULL);
    WrtcDcInfo i1;
    int e1 = wrtc_dc_info(s->p[0].d, 1, &i1);
    char rot1[8] = "";
    if (e1 == WRTC_OK) strncpy(rot1, i1.label, 7);
    const Raw* ack = bruto_find(s, 1, 50, mark);
    int ack_ok = ack && ack->n == 1 && ack->d[0] == 0x02 && !ack->is_unordered;
    int fresh = in_log(&s->p[0], WRTC_DC_EV_OPEN, 1, 1) >= 0;
    /* 4) texto, vazios e binario: os PPID dos dois lados */
    static const uint8_t ZERO = 0;
    int n0 = s->p[0].n_rec;
    bruto_send(s, 1, 51, 0, "oi", 2);
    bruto_send(s, 1, 56, 0, &ZERO, 1);
    bruto_send(s, 1, 57, 0, &ZERO, 1);
    bruto_send(s, 1, 53, 0, "\x01\x02\x03", 3);
    bruto_send(s, 1, 99, 0, "?", 1);                         /* PPID desconhecido: descartado */
    bruto_send(s, 300, 51, 0, "no channel", 10);               /* stream sem canal: descartado */
    mark = s->b.n_rec;
    wrtc_dc_send(s->p[0].d, 1, 0, "", 0, s->r->now);
    wrtc_dc_send(s->p[0].d, 1, 1, NULL, 0, s->r->now);
    wrtc_dc_send(s->p[0].d, 1, 1, "\xFF", 1, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    const Peer* a = &s->p[0];
    int rec_ok = a->n_rec == n0 + 4 && a->rec[n0].n == 2 && !a->rec[n0].binary && a->rec[n0 + 1].n == 0 && !a->rec[n0 + 1].binary
                 && a->rec[n0 + 2].n == 0 && a->rec[n0 + 2].binary && a->rec[n0 + 3].n == 3 && a->rec[n0 + 3].binary;
    const Raw* v1 = bruto_find(s, 1, 56, mark), *v2 = bruto_find(s, 1, 57, mark), *v3 = bruto_find(s, 1, 53, mark);
    int env_ok = v1 && v1->n == 1 && v2 && v2->n == 1 && v3 && v3->n == 1 && v3->d[0] == 0xFF;
    long long discarded = wrtc_dc_counters(s->p[0].d)->discarded;
    /* 5) sem ACK, um dado do outro lado tambem confirma o OPEN (pode ter passado na frente do ACK) */
    memset(&c, 0, sizeof c);
    c.label = "implicit";
    c.unordered = 1;
    int ch2 = wrtc_dc_open(s->p[0].d, &c, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    WrtcDcInfo i2a, i2b;
    wrtc_dc_info(s->p[0].d, (uint16_t)ch2, &i2a);
    bruto_send(s, (uint16_t)ch2, 53, 1, "\x07", 1);
    run(s, s->r->now + 500 * MS, NULL);
    wrtc_dc_info(s->p[0].d, (uint16_t)ch2, &i2b);
    mark = s->b.n_rec;
    wrtc_dc_send(s->p[0].d, (uint16_t)ch2, 0, "z", 1, s->r->now);
    run(s, s->r->now + 500 * MS, NULL);
    const Raw* x3 = bruto_find(s, (uint16_t)ch2, 51, mark);
    int implicito = !i2a.ack && i2b.ack && x3 && x3->is_unordered;
    sim_destroy(s);
    T_ASSERT(r, ch == 0 && open_ok, "OPEN written: channel %d, %zu bytes, equal to the RFC one %d", ch, n_open, open_ok);
    T_ASSERT(r, before_ord && inf.ack && after_loose, "before the ACK ordered %d; ACK accepted %d; afterwards unordered %d", before_ord, inf.ack, after_loose);
    T_ASSERT(r, e1 == WRTC_OK && fresh && !strcmp(rot1, "abc") && i1.reliability == WRTC_DC_BY_RETRANSMISSIONS && i1.parametro == 2 && !i1.unordered && i1.priority == 256 && ack_ok,
             "handwritten OPEN: channel %d, new %d, label '%s', reliability %d/%u, priority %u; ACK back %d", e1, fresh, rot1, (int)i1.reliability, i1.parametro, i1.priority, ack_ok);
    T_ASSERT(r, rec_ok && discarded == 2, "received: text, empty and binary %d; discarded %lld (expected 2)", rec_ok, discarded);
    T_ASSERT(r, env_ok, "empty ones sent with PPID 56 and 57 and one byte; binary with 53: %d", env_ok);
    T_ASSERT(r, implicito, "implicit ACK: before %d, after the data %d, sent unordered %d", i2a.ack, i2b.ack, x3 ? x3->is_unordered : -1);
}

static uint32_t g_junk = 0xD1CEu;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

void test_dc_dcep_invalid(TestResult* r)
{
    /* DCEP de lixo do outro lado: tipos e tamanhos tortos, OPEN para id em uso, ACK sem canal,
     * PPID sorteado. Nada quebra; depois, um canal aberto direito funciona */
    t_start(r);
    Sim* s = sim_create(NULL, 14, 1);
    T_ASSERT(r, s != NULL, "simulacao");
    T_ASSERT(r, connect_to(s), "did not connect");
    int ch = open_message(s, 0, "mine", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 200 * MS, NULL);
    uint8_t b[80];
    for (int i = 0; i < 3000; i++)
    {
        size_t n = 1 + garbage() % sizeof b;
        for (size_t k = 0; k < n; k++) b[k] = (uint8_t)garbage();
        if (garbage() % 2) b[0] = (uint8_t)(garbage() % 2 ? 0x03 : 0x02);
        if (n >= 12 && garbage() % 2) { wrtc_put_be16(b + 8, (uint16_t)(garbage() % 80)); wrtc_put_be16(b + 10, (uint16_t)(garbage() % 80)); }
        if (n >= 12 && garbage() % 8 == 0)
        {
            /* um OPEN bem formado (tipo valido, tamanhos que cabem): abre canal de verdade */
            size_t nr = garbage() % (n - 11), np = garbage() % (n - 11 - nr);
            b[0] = 0x03;
            b[1] = (uint8_t)((garbage() % 3) | (garbage() % 2 ? 0x80 : 0));
            wrtc_put_be16(b + 8, (uint16_t)nr);
            wrtc_put_be16(b + 10, (uint16_t)np);
        }
        uint16_t st = (uint16_t)(garbage() % 4 == 0 ? (uint16_t)ch : (uint16_t)(garbage() % 64));
        uint32_t ppid = garbage() % 3 ? 50 : (uint32_t)(garbage() % 64);
        bruto_send(s, st, ppid, (int)(garbage() % 2), b, n);
        if (i % 50 == 0) run(s, s->r->now + 50 * MS, NULL);
    }
    run(s, s->r->now + 5 * SEG, NULL);
    const WrtcDcCounters* c = wrtc_dc_counters(s->p[0].d);
    long long invalid = c->dcep_invalid, discarded = c->discarded, abertos = c->opened_by_peer;
    int state = wrtc_sctp_state(wrtc_dc_sctp(s->p[0].d));
    /* os canais que o lixo abriu tem tipo de confiabilidade valido (OPEN de tipo desconhecido e recusado) */
    int type_bad = 0;
    for (uint16_t id = 0; id < 64; id++)
    {
        WrtcDcInfo ix;
        if (wrtc_dc_info(s->p[0].d, id, &ix) == WRTC_OK && !ix.our && (unsigned)ix.reliability > WRTC_DC_BY_TIME) type_bad++;
    }
    /* o canal nosso continua de pe, e mandar nele funciona */
    WrtcDcInfo inf;
    int e = wrtc_dc_info(s->p[0].d, (uint16_t)ch, &inf);
    int mark = s->b.n_rec;
    int env = wrtc_dc_send(s->p[0].d, (uint16_t)ch, 1, "ok", 2, s->r->now);
    run(s, s->r->now + 1 * SEG, NULL);
    const Raw* x = bruto_find(s, (uint16_t)ch, 53, mark);
    int arrived = x && x->n == 2;
    sim_destroy(s);
    if (verbose()) printf("  %lld invalid DCEP, %lld discarded messages, %lld channels opened by the garbage\n", invalid, discarded, abertos);
    T_ASSERT(r, !type_bad, "%d channels opened by junk with an unknown reliability type", type_bad);
    T_ASSERT(r, state == WRTC_SCTP_ESTABLISHED && invalid > 100 && discarded > 100 && abertos > 10, "state %d; %lld invalid DCEP, %lld discarded, %lld channels open", state, invalid, discarded, abertos);
    T_ASSERT(r, e == WRTC_OK && inf.state == WRTC_DC_OPEN && env == WRTC_OK && arrived, "our channel after the junk: info %d, state %d, send %d, arrived %d", e, (int)inf.state, env, arrived);
}

/* ================================================================== desempenho */

void test_dc_performance(TestResult* r)
{
    t_start(r);
    WrtcDcConfig c;
    memset(&c, 0, sizeof c);
    c.sctp.window = 4 * 1024 * 1024;
    c.max_message_remote = 262144;
    Sim* s = sim_create(&c, 15, 0);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->e[0].delay_us = s->r->e[1].delay_us = 1000;
    T_ASSERT(r, connect_to(s), "did not connect");
    int ch = open_message(s, 0, "bytes", 0, WRTC_DC_RELIABLE, 0);
    run(s, s->r->now + 100 * MS, NULL);
    uint64_t t0 = wrtc_now_us();
    size_t total = 0;
    for (int batch = 0; batch < 10; batch++)
    {
        for (int i = 0; i < 64; i++) { do_send(s, 0, (uint16_t)ch, 1, (uint32_t)(batch * 64 + i + 1), 16384); total += 16384; }
        run(s, s->r->now + 10 * SEG, NULL);
    }
    uint64_t gasto = wrtc_now_us() - t0;
    int rec = s->p[1].n_rec, err = s->p[1].erradas;
    long long packets = s->r->packets[0] + s->r->packets[1];
    sim_destroy(s);
    double mbs = gasto ? (double)total / (double)gasto : 0;
    if (verbose()) printf("  %zu MB in 16 KB messages in %.1f ms of CPU: %.0f MB/s, %lld packets, %.2f us per packet\n",
                          total >> 20, (double)gasto / 1000.0, mbs, packets, packets ? (double)gasto / (double)packets : 0.0);
    T_ASSERT(r, rec == 640 && !err, "%d of 640 messages (%d wrong)", rec, err);
    T_ASSERT(r, mbs > 1.0, "%.1f MB/s: something is wrong", mbs);
}
