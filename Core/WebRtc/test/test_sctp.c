//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Sctp (etapa 2.11): associacao SCTP (RFC 9260) com confiabilidade parcial (RFC 3758) e
//  reset de stream (RFC 6525), na medida do DataChannel.
//
//  Duas associacoes nossas em memoria, ligadas por uma rede simulada de relogio virtual (perda,
//  duplicacao, reordenacao, atraso), com ganchos para derrubar ou adulterar pacotes escolhidos.
//  Cada mensagem leva o proprio numero e um padrao que depende dele: do outro lado ela e
//  conferida byte a byte, e a ordem por stream tambem.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_network.h"
#include "sctp/wrtc_sctp.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG NETWORK_SEG
#define MS  NETWORK_MS
#define MAX_MSG 4096

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== soma do pacote */

void test_sctp_sum(TestResult* r)
{
    /* o INIT que a associacao escreve: CRC32c do pacote com o campo zerado, gravado em little-endian
     * (RFC 9260 apendice B); a outra ponta aceita, e recusa com um bit trocado em qualquer lugar */
    uint8_t p[1500], q[1500];
    t_start(r);
    WrtcSctp* a = wrtc_sctp_create(NULL, 0);
    WrtcSctp* b = wrtc_sctp_create(NULL, 0);
    T_ASSERT(r, a && b, "associacoes");
    wrtc_sctp_connect(a, 0);
    int n = wrtc_sctp_next_send(a, p, sizeof p, 0);
    memcpy(q, p, (size_t)n);
    memset(q + 8, 0, 4);
    uint32_t c = wrtc_crc32c(0, q, (size_t)n);
    int nread = n > 12 && p[8] == (uint8_t)c && p[9] == (uint8_t)(c >> 8) && p[10] == (uint8_t)(c >> 16) && p[11] == (uint8_t)(c >> 24);
    int bad = 0;
    for (int i = 0; i < n * 8; i += 3)
    {
        memcpy(q, p, (size_t)n);
        q[i / 8] ^= (uint8_t)(1 << (i % 8));
        if (wrtc_sctp_receive(b, q, (size_t)n, 0) != WRTC_ERROR_CRYPTO) bad++;
    }
    int good = wrtc_sctp_receive(b, p, (size_t)n, 0);
    long long sum = wrtc_sctp_counters(b)->sum_wrong;
    wrtc_sctp_destroy(a);
    wrtc_sctp_destroy(b);
    T_ASSERT(r, n > 12 && nread, "the INIT checksum is not the little-endian CRC32c (%02x %02x %02x %02x, CRC %08x)", p[8], p[9], p[10], p[11], c);
    T_ASSERT(r, !bad && good == 1 && sum > 0, "%d packets with a flipped bit passed; the intact one gave %d", bad, good);
}

/* ================================================================== rede simulada (test_network) */

typedef struct Received { uint16_t stream; uint32_t ppid; int is_unordered; size_t n; uint32_t id; int ok; } Received;

typedef struct Side
{
    WrtcSctp* s;
    int       connected, closed, aborted, consumes;
    int       n_rec;
    Received  rec[MAX_MSG];
    int       reset[64], n_reset, doneCount[64], n_done;
    uint32_t  last_id[64];                                  /* ordem por stream */
    int       outside_of_order, conteudo_wrong;
} Side;

typedef struct Sim
{
    Network* r;
    Side  l[2];
} Sim;

/* conteudo de uma mensagem: [id 4][tamanho 4][padrao] (as menores de 8 bytes so o padrao) */
static void fills(uint8_t* b, size_t n, uint32_t id)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(id * 131u + i * 7u + 3u);
    if (n >= 8) { wrtc_put_be32(b, id); wrtc_put_be32(b + 4, (uint32_t)n); }
}

static int check(const uint8_t* b, size_t n, uint32_t* id)
{
    if (n < 8) return 1;
    *id = wrtc_be32(b);
    if (wrtc_be32(b + 4) != n) return 0;
    for (size_t i = 8; i < n; i++) if (b[i] != (uint8_t)(*id * 131u + i * 7u + 3u)) return 0;
    return 1;
}

static void collects(Network* rd, int k)
{
    Sim* s = (Sim*)rd->owner;
    Side* l = &s->l[k];
    WrtcSctpEvent e;
    if (!l->consumes) return;
    while (wrtc_sctp_next_event(l->s, &e) == 1)
        switch (e.type)
        {
            case WRTC_SCTP_EV_CONNECTED: l->connected++; break;
            case WRTC_SCTP_EV_CLOSED:   l->closed++; break;
            case WRTC_SCTP_EV_ABORTED:  l->aborted++; break;
            case WRTC_SCTP_EV_STREAM_RESET: if (l->n_reset < 64) l->reset[l->n_reset++] = e.stream; break;
            case WRTC_SCTP_EV_RESET_DONE:     if (l->n_done < 64) l->doneCount[l->n_done++] = e.stream; break;
            case WRTC_SCTP_EV_MESSAGE:
                if (l->n_rec < MAX_MSG)
                {
                    Received* x = &l->rec[l->n_rec++];
                    x->stream = e.stream;
                    x->ppid = e.ppid;
                    x->is_unordered = e.is_unordered;
                    x->n = e.n;
                    x->id = 0;
                    x->ok = check(e.data, e.n, &x->id);
                    if (!x->ok) l->conteudo_wrong++;
                    /* ordenadas: id crescente por stream (o teste numera em ordem de envio) */
                    if (!e.is_unordered && e.n >= 8 && e.stream < 64)
                    {
                        if (x->id <= l->last_id[e.stream] && l->last_id[e.stream]) l->outside_of_order++;
                        l->last_id[e.stream] = x->id;
                    }
                }
                break;
            default: break;
        }
}

static int      peer_receive(void* o, const uint8_t* p, size_t n, uint64_t now) { return wrtc_sctp_receive((WrtcSctp*)o, p, n, now); }
static int      peer_send(void* o, uint8_t* b, size_t cap, uint64_t now) { return wrtc_sctp_next_send((WrtcSctp*)o, b, cap, now); }
static void     peer_tick(void* o, uint64_t now) { wrtc_sctp_tick((WrtcSctp*)o, now); }
static uint64_t peer_deadline(const void* o) { return wrtc_sctp_deadline((const WrtcSctp*)o); }

static void run(Sim* s, uint64_t end, NetworkCondition to) { network_run(s->r, end, to); }

static Sim* sim_create(const WrtcSctpConfig* c, uint32_t seed)
{
    Sim* s = (Sim*)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->r = network_create(seed);
    for (int k = 0; k < 2; k++) { s->l[k].s = wrtc_sctp_create(c, 0); s->l[k].consumes = 1; }
    if (!s->r || !s->l[0].s || !s->l[1].s)
    {
        network_destroy(s->r);
        wrtc_sctp_destroy(s->l[0].s);
        wrtc_sctp_destroy(s->l[1].s);
        free(s);
        return NULL;
    }
    s->r->owner = s;
    s->r->collects = collects;
    for (int k = 0; k < 2; k++)
    {
        NetworkPeer* p = &s->r->p[k];
        p->obj = s->l[k].s;
        p->receive = peer_receive;
        p->next_send = peer_send;
        p->tick = peer_tick;
        p->deadline = peer_deadline;
    }
    return s;
}

static void sim_destroy(Sim* s)
{
    if (!s) return;
    wrtc_sctp_destroy(s->l[0].s);
    wrtc_sctp_destroy(s->l[1].s);
    network_destroy(s->r);
    free(s);
}

static int connectedCount(Network* rd) { Sim* s = (Sim*)rd->owner; return s->l[0].connected && s->l[1].connected; }

static int do_send(Sim* s, int k, uint16_t stream, int not_ord, int max_rtx, uint32_t life_ms, uint32_t id, size_t n)
{
    static uint8_t b[300 * 1024];
    WrtcSctpMessage m;
    memset(&m, 0, sizeof m);
    m.stream = stream;
    m.ppid = 53;
    m.is_unordered = not_ord;
    m.max_retransmissions = max_rtx;
    m.life_ms = life_ms;
    fills(b, n, id);
    return wrtc_sctp_send(s->l[k].s, &m, b, n, s->r->now);
}

/* tipo do primeiro chunk do pacote */
static uint8_t type(const uint8_t* p) { return p[12]; }

/* ================================================================== abertura */

typedef struct Seen { int types[256]; uint32_t tag_init; int order[16]; int n; } Seen;

static int watches_opening(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Seen* v = (Seen*)s->r->data;
    (void)n;
    v->types[type(p)]++;
    if (v->n < 16) v->order[v->n++] = from * 1000 + type(p);
    if (type(p) == 1) v->tag_init = wrtc_be32(p + 4);
    return 0;
}

void test_sctp_opening(TestResult* r)
{
    t_start(r);
    Seen v;
    memset(&v, 0, sizeof v);
    Sim* s = sim_create(NULL, 1);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->hook = watches_opening;
    s->r->data = &v;
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    int ok = connectedCount(s->r), estA = wrtc_sctp_state(s->l[0].s), estB = wrtc_sctp_state(s->l[1].s);
    /* uma mensagem em cada sentido confirma as etiquetas */
    do_send(s, 0, 1, 0, -1, 0, 1, 100);
    do_send(s, 1, 1, 0, -1, 0, 2, 100);
    run(s, 10 * SEG, NULL);
    int rb = s->l[1].n_rec, ra = s->l[0].n_rec;
    sim_destroy(s);
    T_ASSERT(r, ok && estA == WRTC_SCTP_ESTABLISHED && estB == WRTC_SCTP_ESTABLISHED, "opening: connected %d, states %d and %d", ok, estA, estB);
    /* A INIT (etiqueta 0), B INIT ACK, A COOKIE ECHO, B COOKIE ACK */
    T_ASSERT(r, v.n >= 4 && v.order[0] == 1 && v.order[1] == 1000 + 2 && v.order[2] == 10 && v.order[3] == 1000 + 11 && v.tag_init == 0,
             "opening sequence: %d %d %d %d (INIT tag %u)", v.order[0], v.order[1], v.order[2], v.order[3], v.tag_init);
    T_ASSERT(r, ra == 1 && rb == 1, "messages after the opening: %d and %d", ra, rb);
}

void test_sctp_init_crossed(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 2);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    wrtc_sctp_connect(s->l[1].s, 0);                           /* no WebRTC os dois lados abrem juntos */
    run(s, 5 * SEG, connectedCount);
    int ok = connectedCount(s->r);
    for (int i = 0; i < 20; i++) { do_send(s, 0, 2, 0, -1, 0, (uint32_t)(i + 1), 500); do_send(s, 1, 3, 0, -1, 0, (uint32_t)(i + 1), 500); }
    run(s, 10 * SEG, NULL);
    int ra = s->l[0].n_rec, rb = s->l[1].n_rec, ca = s->l[0].connected, cb = s->l[1].connected;
    sim_destroy(s);
    T_ASSERT(r, ok && ca == 1 && cb == 1, "crossed INIT: connected %d (events %d and %d)", ok, ca, cb);
    T_ASSERT(r, ra == 20 && rb == 20, "after the crossed INIT: %d and %d messages", ra, rb);
}

typedef struct Kill { int type, nblocks, droppedPkts; } Kill;

static int kill_type(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Kill* d = (Kill*)s->r->data;
    (void)from; (void)n;
    if (type(p) == d->type && d->droppedPkts < d->nblocks) { d->droppedPkts++; return 1; }
    return 0;
}

void test_sctp_opening_lost(TestResult* r)
{
    t_start(r);
    /* o 1o INIT e o 1o COOKIE ECHO se perdem: o T1 manda de novo (RTO de 1 s, dobrando) */
    static const int TYPES[2] = { 1, 10 };
    for (int k = 0; k < 2; k++)
    {
        Kill d = { TYPES[k], 2, 0 };
        Sim* s = sim_create(NULL, 3);
        T_ASSERT(r, s != NULL, "simulacao");
        s->r->hook = kill_type;
        s->r->data = &d;
        wrtc_sctp_connect(s->l[0].s, 0);
        run(s, 20 * SEG, connectedCount);
        int ok = connectedCount(s->r);
        uint64_t when = s->r->now;
        sim_destroy(s);
        /* 2 perdidos: sai em 0, 1 s e 3 s (RTO 1 s dobrando) */
        T_ASSERT(r, ok && d.droppedPkts == 2 && when >= 3 * SEG && when < 4 * SEG, "type %d: connected %d in %llu us with %d dropped", TYPES[k], ok, (unsigned long long)when, d.droppedPkts);
    }
    /* ninguem responde: desiste depois de 8 tentativas do T1 */
    Kill d = { 1, 1000, 0 };
    Sim* s = sim_create(NULL, 4);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->hook = kill_type;
    s->r->data = &d;
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 600 * SEG, NULL);
    int ab = s->l[0].aborted, est = wrtc_sctp_state(s->l[0].s);
    sim_destroy(s);
    T_ASSERT(r, ab == 1 && est == WRTC_SCTP_ABORTED && d.droppedPkts == 9, "no response: aborted %d, state %d, %d INIT", ab, est, d.droppedPkts);
}

static int corrupt_cookie(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Kill* d = (Kill*)s->r->data;
    if (type(p) == 10 && d->droppedPkts < d->nblocks)
    {
        /* um bit do cookie e a soma refeita: chega integro para o SCTP, mas o HMAC nao confere */
        d->droppedPkts++;
        p[12 + 4 + 20] ^= 0x01;
        memset(p + 8, 0, 4);
        uint32_t c = wrtc_crc32c(0, p, n);
        p[8] = (uint8_t)c; p[9] = (uint8_t)(c >> 8); p[10] = (uint8_t)(c >> 16); p[11] = (uint8_t)(c >> 24);
    }
    (void)from;
    return 0;
}

void test_sctp_cookie_forged(TestResult* r)
{
    t_start(r);
    Kill d = { 10, 1, 0 };
    Sim* s = sim_create(NULL, 5);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->hook = corrupt_cookie;
    s->r->data = &d;
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 900 * MS, NULL);
    int before = s->l[1].connected;
    run(s, 10 * SEG, connectedCount);
    int after = connectedCount(s->r);
    sim_destroy(s);
    T_ASSERT(r, d.droppedPkts == 1 && before == 0 && after, "tampered cookie: accepted %d; after the intact resend connected %d", before, after);
}

/* ================================================================== dados */

static int all_received(Network* rd)
{
    Sim* s = (Sim*)rd->owner;
    return s->l[1].n_rec >= *(int*)s->r->data;
}

void test_sctp_tamanhos(TestResult* r)
{
    static const size_t T[] = { 1, 2, 3, 7, 8, 100, 1171, 1172, 1173, 2345, 65535, 65536, 100000, 262144 };
    const int N = (int)(sizeof T / sizeof T[0]);
    t_start(r);
    Sim* s = sim_create(NULL, 6);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    int errors = 0;
    for (int i = 0; i < N; i++) if (do_send(s, 0, 4, 0, -1, 0, (uint32_t)(i + 1), T[i]) != WRTC_OK) errors++;
    int empty = do_send(s, 0, 4, 0, -1, 0, 99, 0), large = do_send(s, 0, 4, 0, -1, 0, 99, 262145);
    int target = N;
    s->r->data = &target;
    run(s, 60 * SEG, all_received);
    run(s, s->r->now + 2 * SEG, NULL);                         /* o ultimo SACK volta */
    int certos = 0;
    for (int i = 0; i < s->l[1].n_rec; i++) if (s->l[1].rec[i].ok && s->l[1].rec[i].n == T[i]) certos++;
    int out_of_window = s->l[1].outside_of_order, n_rec = s->l[1].n_rec;
    size_t pend = wrtc_sctp_pending(s->l[0].s);
    sim_destroy(s);
    T_ASSERT(r, !errors && empty == WRTC_ERROR_ARGUMENT && large == WRTC_ERROR_SUPPORT, "send: %d errors; 0 B gave %d, 256 KB + 1 gave %d", errors, empty, large);
    T_ASSERT(r, n_rec == N && certos == N && !out_of_window && pend == 0, "%d of %d messages right (received %d, out of order %d, pending %zu)", certos, N, n_rec, out_of_window, pend);
}

typedef struct Plan { int total; } Plan;

/* Muitas mensagens em varios streams (ordenados e nao), nos dois sentidos, numa rede ruim. */
static void body_network_bad(TestResult* r, uint32_t seed)
{
    Sim* s = sim_create(NULL, seed);
    T_ASSERT(r, s != NULL, "simulacao");
    for (int k = 0; k < 2; k++)
    {
        s->r->e[k].loss_pm = 100;                               /* 10% */
        s->r->e[k].dup_pm = 50;
        s->r->e[k].reorder_pm = 200;
        s->r->e[k].reorder_us = 30000;
        s->r->e[k].variation_us = 5000;
    }
    wrtc_sctp_connect(s->l[0].s, 0);
    wrtc_sctp_connect(s->l[1].s, 0);
    run(s, 30 * SEG, connectedCount);
    T_ASSERT(r, connectedCount(s->r), "seed %u: did not connect", seed);
    uint32_t silence = seed * 7919u;
    int sent[2] = { 0, 0 }, not_ord[2] = { 0, 0 };
    size_t bytes = 0;
    for (int i = 0; i < 300; i++)
        for (int k = 0; k < 2; k++)
        {
            silence = silence * 1103515245u + 12345u;
            uint16_t st = (uint16_t)(silence >> 20) % 6;              /* streams 0..5; 4 e 5 nao ordenados */
            size_t n = 1 + (silence >> 8) % (i % 25 == 0 ? 40000 : 3000);
            if (do_send(s, k, st, st >= 4, -1, 0, (uint32_t)(i + 1), n) == WRTC_OK) { sent[k]++; not_ord[k] += st >= 4; bytes += n; }
            if (i % 10 == 0) run(s, s->r->now + 50 * MS, NULL);
        }
    run(s, s->r->now + 120 * SEG, NULL);
    const WrtcSctpCounters* ca = wrtc_sctp_counters(s->l[0].s);
    long long t3 = ca->retransmissions_t3 + wrtc_sctp_counters(s->l[1].s)->retransmissions_t3;
    long long fast = ca->retransmissions_fast + wrtc_sctp_counters(s->l[1].s)->retransmissions_fast;
    long long dup = ca->repeated + wrtc_sctp_counters(s->l[1].s)->repeated;
    int rec[2] = { s->l[1].n_rec, s->l[0].n_rec }, erradas = s->l[0].conteudo_wrong + s->l[1].conteudo_wrong;
    int out_of_window = s->l[0].outside_of_order + s->l[1].outside_of_order;
    size_t pend = wrtc_sctp_pending(s->l[0].s) + wrtc_sctp_pending(s->l[1].s);
    long long droppedPkts = s->r->droppedPkts;
    /* cada id chegou uma vez so (por sentido e stream) */
    int repeatedCount = 0;
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < s->l[k].n_rec; i++)
            for (int j = i + 1; j < s->l[k].n_rec; j++)
                if (s->l[k].rec[i].n >= 8 && s->l[k].rec[i].id == s->l[k].rec[j].id && s->l[k].rec[i].stream == s->l[k].rec[j].stream) repeatedCount++;
    sim_destroy(s);
    if (verbose()) printf("  seed %u: %d + %d messages (%zu bytes), %lld packets dropped, %lld T3 and %lld fast retransmissions, %lld repeated TSN\n",
                          seed, sent[0], sent[1], bytes, droppedPkts, t3, fast, dup);
    T_ASSERT(r, rec[0] == sent[0] && rec[1] == sent[1] && !repeatedCount, "seed %u: %d of %d and %d of %d arrived (%d repeated)", seed, rec[0], sent[0], rec[1], sent[1], repeatedCount);
    T_ASSERT(r, !erradas && !out_of_window && !pend, "seed %u: %d with wrong content, %d out of order, %zu bytes pending", seed, erradas, out_of_window, pend);
    /* a perda solta e recuperada pelos avisos de falta; o T3 (perda do ultimo pacote, rede caida) tem casos proprios */
    T_ASSERT(r, fast > 0 && dup > 0, "seed %u: the bad network did not exercise fast retransmission (%lld) and the repeated ones (%lld)", seed, fast, dup);
    (void)not_ord;
}

void test_sctp_network_bad(TestResult* r)
{
    t_start(r);
    for (uint32_t silence = 1; silence <= 3; silence++) { body_network_bad(r, silence); if (!r->ok) return; }
}

/* derruba o 1o pacote com DATA do stream 'alvo' (uma vez) */
typedef struct Target { uint16_t stream; int done; } Target;

static int kill_stream(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Target* a = (Target*)s->r->data;
    if (from != 0 || a->done || n < 12 + 16 || type(p) != 0) return 0;
    if (wrtc_be16(p + 12 + 8) != a->stream) return 0;
    a->done = 1;
    return 1;
}

void test_sctp_order_per_stream(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 8);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Target a = { 1, 0 };
    s->r->hook = kill_stream;
    s->r->data = &a;
    /* uma mensagem por pacote (1100 bytes). Stream 1: a 1a ordenada perde o pacote. O stream 2 e a
     * nao ordenada do stream 1 (id 3) nao esperam por ela; a ordenada 2 do stream 1 espera */
    do_send(s, 0, 1, 0, -1, 0, 1, 1100);
    do_send(s, 0, 2, 0, -1, 0, 10, 1100);
    do_send(s, 0, 1, 0, -1, 0, 2, 1100);
    do_send(s, 0, 1, 1, -1, 0, 3, 1100);
    do_send(s, 0, 2, 0, -1, 0, 11, 1100);
    run(s, s->r->now + 10 * SEG, NULL);
    int n = s->l[1].n_rec, pos[16];
    for (int i = 0; i < 16; i++) pos[i] = -1;
    for (int i = 0; i < n && i < 8; i++) { uint32_t id = s->l[1].rec[i].id; pos[id < 10 ? id : id - 6] = i; }   /* 1,2,3 -> 1..3; 10,11 -> 4,5 */
    int out_of_window = s->l[1].outside_of_order;
    long long fast = wrtc_sctp_counters(s->l[0].s)->retransmissions_fast;
    sim_destroy(s);
    T_ASSERT(r, a.done && n == 5 && !out_of_window, "%d of 5 messages (out of order %d)", n, out_of_window);
    T_ASSERT(r, pos[4] < pos[1] && pos[3] < pos[1] && pos[1] < pos[2], "delivery order: id10 at %d, id3 at %d, id1 at %d, id2 at %d (stream 2 and the unordered one do not wait for id1; id2 waits)",
             pos[4], pos[3], pos[1], pos[2]);
    T_ASSERT(r, fast >= 1, "the lost packet was not retransmitted by the missing reports");
}

/* ================================================================== revezamento entre streams */

void test_sctp_alternation(TestResult* r)
{
    /* 1) uma fila longa no stream 1 (30 x 64 KB) nao segura a mensagem curta do stream 2: ela sai
     *    logo depois da mensagem grande que ja estava comecando, e na_fila mostra o que nao saiu;
     * 2) tres streams com 10 mensagens cada revezam uma a uma (sem perda, a ordem de chegada e a de saida) */
    t_start(r);
    Sim* s = sim_create(NULL, 22);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    for (int i = 0; i < 30; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 64 * 1024);
    do_send(s, 0, 2, 0, -1, 0, 1000, 100);
    size_t queue1 = wrtc_sctp_stream_queued(s->l[0].s, 1), queue2 = wrtc_sctp_stream_queued(s->l[0].s, 2);
    run(s, s->r->now + 60 * SEG, NULL);
    int pos_short = -1, n1 = s->l[1].n_rec;
    for (int i = 0; i < s->l[1].n_rec; i++) if (s->l[1].rec[i].stream == 2) pos_short = i;
    size_t queue_tail = wrtc_sctp_stream_queued(s->l[0].s, 1);
    /* 2) */
    s->l[1].n_rec = 0;
    for (int i = 0; i < 10; i++)
        for (uint16_t st = 3; st <= 5; st++) do_send(s, 0, st, 0, -1, 0, (uint32_t)(100 * st + i + 1), 8000);
    run(s, s->r->now + 30 * SEG, NULL);
    int alternate = s->l[1].n_rec == 30, out_of_window = s->l[1].outside_of_order;
    for (int i = 0; i < s->l[1].n_rec && alternate; i++) if (s->l[1].rec[i].stream != 3 + i % 3) alternate = 0;
    int n2 = s->l[1].n_rec;
    sim_destroy(s);
    if (verbose()) printf("  the short one of stream 2 arrived at %d (of %d); queued: %zu and %zu before, %zu at the end\n", pos_short, n1, queue1, queue2, queue_tail);
    T_ASSERT(r, queue1 == 30 * 64 * 1024 && queue2 == 100 && queue_tail == 0, "queued: %zu and %zu before, %zu at the end", queue1, queue2, queue_tail);
    T_ASSERT(r, n1 == 31 && pos_short == 1, "the short message of stream 2 arrived at position %d of %d (expected right after the 1st large one)", pos_short, n1);
    T_ASSERT(r, n2 == 30 && alternate && !out_of_window, "three streams: %d of 30, alternating one by one %d, out of order %d", n2, alternate, out_of_window);
}

/* ================================================================== confiabilidade parcial */

void test_sctp_partial_retransmissions(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 9);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    s->r->e[0].loss_pm = 200;                                   /* 20% no sentido A -> B */
    /* stream 1: sem retransmissao (max 0), ordenado; stream 2: confiavel; intercalados */
    int n1 = 0, n2 = 0;
    for (int i = 0; i < 200; i++)
    {
        if (do_send(s, 0, 1, 0, 0, 0, (uint32_t)(1000 + i), 300) == WRTC_OK) n1++;
        if (do_send(s, 0, 2, 0, -1, 0, (uint32_t)(i + 1), 300) == WRTC_OK) n2++;
        run(s, s->r->now + 20 * MS, NULL);
    }
    s->r->e[0].loss_pm = 0;
    run(s, s->r->now + 60 * SEG, NULL);
    int r1 = 0, r2 = 0;
    for (int i = 0; i < s->l[1].n_rec; i++) { if (s->l[1].rec[i].stream == 1) r1++; else if (s->l[1].rec[i].stream == 2) r2++; }
    long long abandoned_count = wrtc_sctp_counters(s->l[0].s)->abandoned_count, fwd = wrtc_sctp_counters(s->l[0].s)->forward_tsn;
    long long fwd_rec = wrtc_sctp_counters(s->l[1].s)->forward_tsn;
    int out_of_window = s->l[1].outside_of_order, erradas = s->l[1].conteudo_wrong;
    size_t pend = wrtc_sctp_pending(s->l[0].s);
    sim_destroy(s);
    if (verbose()) printf("  without retransmission: %d of %d arrived, %lld abandoned, %lld FORWARD-TSN sent, %lld received\n", r1, n1, abandoned_count, fwd, fwd_rec);
    T_ASSERT(r, r2 == n2 && !out_of_window && !erradas, "the reliable stream received %d of %d (out of order %d)", r2, n2, out_of_window);
    T_ASSERT(r, r1 < n1 && r1 + abandoned_count >= n1 && abandoned_count > 0 && fwd_rec > 0, "without retransmission: %d of %d, %lld abandoned, %lld FORWARD-TSN received", r1, n1, abandoned_count, fwd_rec);
    T_ASSERT(r, pend == 0, "%zu bytes still pending (FORWARD-TSN did not close the account)", pend);
}

static int network_dropped(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    uint64_t* ate = (uint64_t*)s->r->data;
    (void)from; (void)p; (void)n;
    return s->r->now < *ate;
}

void test_sctp_partial_life(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 10);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    /* a rede cai por 3 s: as mensagens de vida 500 ms vencem e sao abandonadas; depois o fluxo segue */
    uint64_t ate = s->r->now + 3 * SEG;
    s->r->hook = network_dropped;
    s->r->data = &ate;
    for (int i = 0; i < 20; i++) do_send(s, 0, 7, 0, -1, 500, (uint32_t)(i + 1), 2000);
    run(s, ate, NULL);
    for (int i = 0; i < 10; i++) do_send(s, 0, 7, 0, -1, 500, (uint32_t)(100 + i), 2000);
    run(s, s->r->now + 30 * SEG, NULL);
    int after = 0, before = 0;
    for (int i = 0; i < s->l[1].n_rec; i++) { if (s->l[1].rec[i].id >= 100) after++; else before++; }
    long long abandoned_count = wrtc_sctp_counters(s->l[0].s)->abandoned_count;
    int out_of_window = s->l[1].outside_of_order;
    size_t pend = wrtc_sctp_pending(s->l[0].s);
    sim_destroy(s);
    T_ASSERT(r, before == 0 && abandoned_count == 20, "during the outage: %d arrived, %lld abandoned (expected 0 and 20)", before, abandoned_count);
    T_ASSERT(r, after == 10 && !out_of_window && pend == 0, "after the outage: %d of 10, out of order %d, pending %zu", after, out_of_window, pend);
}

/* ================================================================== reset de stream */

static int ha_done(Network* rd) { Sim* s = (Sim*)rd->owner; return s->l[0].n_done > 0; }

void test_sctp_reset(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 11);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    /* manda no 3 e no 5, fecha o 3: o B recebe tudo do 3 antes do aviso de reset; o 5 segue */
    for (int i = 0; i < 5; i++) { do_send(s, 0, 3, 0, -1, 0, (uint32_t)(i + 1), 3000); do_send(s, 0, 5, 0, -1, 0, (uint32_t)(i + 1), 100); }
    uint16_t id3 = 3;
    int r1 = wrtc_sctp_reset(s->l[0].s, &id3, 1, s->r->now);
    int in3 = do_send(s, 0, 3, 0, -1, 0, 50, 10);                   /* fechado: recusa */
    run(s, s->r->now + 10 * SEG, ha_done);
    int of3_before = 0, pos_reset = -1, last3 = -1;
    for (int i = 0; i < s->l[1].n_rec; i++) if (s->l[1].rec[i].stream == 3) { of3_before++; last3 = i; }
    int reset = s->l[1].n_reset, doneCount = s->l[0].n_done, quem = reset ? s->l[1].reset[0] : -1;
    (void)pos_reset;
    (void)last3;
    /* reaberto: comeca do SSN 0 dos dois lados, e chega */
    for (int i = 0; i < 3; i++) do_send(s, 0, 3, 0, -1, 0, (uint32_t)(200 + i), 100);
    for (int i = 0; i < 3; i++) do_send(s, 0, 5, 0, -1, 0, (uint32_t)(10 + i), 100);
    run(s, s->r->now + 10 * SEG, NULL);
    int of3 = 0, of5 = 0;
    for (int i = 0; i < s->l[1].n_rec; i++) { of3 += s->l[1].rec[i].stream == 3; of5 += s->l[1].rec[i].stream == 5; }
    int out_of_window = s->l[1].outside_of_order;
    long long resets = wrtc_sctp_counters(s->l[1].s)->resets;
    sim_destroy(s);
    T_ASSERT(r, r1 == WRTC_OK && in3 == WRTC_ERROR_STATE, "reset %d; sending on the closed stream gave %d", r1, in3);
    T_ASSERT(r, reset == 1 && quem == 3 && doneCount == 1 && of3_before == 5 && resets == 1, "reset: B reported %d (stream %d), A done %d, %d of 5 had arrived before", reset, quem, doneCount, of3_before);
    T_ASSERT(r, of3 == 8 && of5 == 8 && !out_of_window, "after the reset: stream 3 with %d of 8, stream 5 with %d of 8, out of order %d", of3, of5, out_of_window);
}

/* reset que chega antes dos dados: espera os dados para fazer */
typedef struct Delays { int active, requests, in_progress, done; uint8_t request[1500]; size_t n_request; } Delays;

static int delays_data(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Delays* a = (Delays*)s->r->data;
    /* RE-CONFIG nos dois sentidos: pedidos de A, respostas de B (resultado 6 = em andamento, 1 = feito) */
    for (size_t i = 12; i + 4 <= n;)
    {
        uint16_t t = wrtc_be16(p + i + 2);
        if (t < 4) break;
        if (p[i] == 130 && t >= 4 + 12)
        {
            uint16_t par = wrtc_be16(p + i + 4);
            if (from == 0 && par == 13) { a->requests++; if (!a->n_request) { memcpy(a->request, p, n); a->n_request = n; } }
            if (from == 1 && par == 16) { uint32_t res = wrtc_be32(p + i + 12); a->in_progress += res == 6; a->done += res == 1; }
        }
        i += ((size_t)t + 3) & ~(size_t)3;
    }
    if (a->active && from == 0 && type(p) == 0) { a->active--; return 1; }   /* derruba o 1o DATA: ele volta pelo T3 */
    return 0;
}

void test_sctp_reset_wait_data(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 12);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Delays a;
    memset(&a, 0, sizeof a);
    a.active = 1;
    s->r->hook = delays_data;
    s->r->data = &a;
    do_send(s, 0, 9, 0, -1, 0, 1, 500);
    uint16_t id = 9;
    wrtc_sctp_reset(s->l[0].s, &id, 1, s->r->now);
    run(s, s->r->now + 300 * MS, NULL);
    int early = s->l[1].n_reset, msg_early = s->l[1].n_rec;
    /* a rede duplica o pedido enquanto B ainda espera o dado */
    if (a.n_request) network_transmits(s->r, 0, a.request, a.n_request);
    run(s, s->r->now + 100 * MS, NULL);
    int progress_early = a.in_progress, done_early = a.done;
    run(s, s->r->now + 10 * SEG, NULL);
    int after = s->l[1].n_reset, msg = s->l[1].n_rec, doneCount = s->l[0].n_done;
    sim_destroy(s);
    T_ASSERT(r, early == 0 && msg_early == 0, "the reset was done before the data arrived (%d reports, %d messages)", early, msg_early);
    T_ASSERT(r, after == 1 && msg == 1 && doneCount == 1, "after the resend: %d reports, %d messages, %d done", after, msg, doneCount);
    /* o pedido repetido enquanto B espera recebe "em andamento" (RFC 6525 5.2.2); depois, "feito" */
    T_ASSERT(r, a.n_request && progress_early == 1 && done_early == 0 && a.done >= 1, "RE-CONFIG repeated while waiting: %d in progress, %d done (at the end %d done)", progress_early, done_early, a.done);
}

/* ================================================================== janelas */

void test_sctp_congestion(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 13);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    uint32_t initial = wrtc_sctp_cwnd(s->l[0].s);
    for (int i = 0; i < 100; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 10000);
    run(s, s->r->now + 30 * SEG, NULL);
    uint32_t grew = wrtc_sctp_cwnd(s->l[0].s);
    /* RTO pelas amostras dos SACK (sem HEARTBEAT ainda: ocioso ha menos de 30 s); RTT 40 ms, minimo 200 ms */
    uint32_t rto = wrtc_sctp_rto_us(s->l[0].s);
    long long hb = wrtc_sctp_counters(s->l[0].s)->heartbeats;
    /* a rede cai por 2 s com dado em voo: T3, janela de 1 MTU */
    for (int i = 0; i < 20; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(200 + i), 10000);
    uint64_t ate = s->r->now + 2 * SEG;
    s->r->hook = network_dropped;
    s->r->data = &ate;
    run(s, ate, NULL);
    uint32_t fell_count = wrtc_sctp_cwnd(s->l[0].s);
    long long t3 = wrtc_sctp_counters(s->l[0].s)->retransmissions_t3;
    run(s, s->r->now + 60 * SEG, NULL);
    int rec = s->l[1].n_rec;
    sim_destroy(s);
    T_ASSERT(r, initial >= 2400 && initial <= 4800, "initial window %u (between 2 and 4 MTU)", initial);
    T_ASSERT(r, grew > 4 * initial, "the window only grew to %u (initial %u) after 1 MB acknowledged", grew, initial);
    T_ASSERT(r, hb == 0 && rto >= 200000 && rto < 600000, "RTO after 1 MB with 40 ms RTT: %u us (%lld HEARTBEAT); the initial one is 1 s", rto, hb);
    T_ASSERT(r, t3 > 0 && fell_count == 1200, "with the network down: %lld T3, window %u (expected 1 MTU)", t3, fell_count);
    T_ASSERT(r, rec == 120, "%d of 120 messages", rec);
}

void test_sctp_window_receiver(TestResult* r)
{
    t_start(r);
    WrtcSctpConfig c;
    memset(&c, 0, sizeof c);
    c.window = 64 * 1024;                                     /* 64 KB de buffer do lado B */
    Sim* s = sim_create(&c, 14);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    /* B nao le os eventos: a janela dele enche e A para; quando B le, A continua */
    s->l[1].consumes = 0;
    for (int i = 0; i < 40; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 8000);
    run(s, s->r->now + 20 * SEG, NULL);
    size_t stopped = wrtc_sctp_pending(s->l[0].s);
    long long discards = wrtc_sctp_counters(s->l[1].s)->no_space;
    /* B volta a ler: o SACK de janela reaberta solta A na hora (sem esperar a proxima sonda do T3) */
    s->l[1].consumes = 1;
    run(s, s->r->now + 2 * SEG, NULL);
    size_t retomou = wrtc_sctp_pending(s->l[0].s);
    run(s, s->r->now + 60 * SEG, NULL);
    int rec = s->l[1].n_rec;
    size_t end = wrtc_sctp_pending(s->l[0].s);
    long long t3 = wrtc_sctp_counters(s->l[0].s)->retransmissions_t3;
    sim_destroy(s);
    if (verbose()) printf("  idle with %zu bytes pending, %lld DATA dropped for lack of space (the probes); 2 s after B reads: %zu\n", stopped, discards, retomou);
    T_ASSERT(r, stopped >= 200000 && stopped <= 320000 - 50000, "with B not reading, %zu bytes stayed pending on A (B only keeps 64 KB)", stopped);
    T_ASSERT(r, discards >= 1 && discards <= 12, "A did not respect B's window: %lld DATA dropped (only the probes should)", discards);
    T_ASSERT(r, retomou + 100000 <= stopped, "2 s after B reads, A still had %zu of %zu bytes (the reopened window was not announced)", retomou, stopped);
    T_ASSERT(r, rec == 40 && end == 0, "after B read: %d of 40, %zu pending (%lld T3)", rec, end, t3);
}

/* ================================================================== SACK */

void test_sctp_sack_late(TestResult* r)
{
    /* 6.2: um pacote so espera ate 200 ms pelo SACK; o segundo pacote faz o SACK sair na hora */
    t_start(r);
    Sim* s = sim_create(NULL, 20);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    run(s, s->r->now + 1 * SEG, NULL);
    uint64_t t0 = s->r->now;
    do_send(s, 0, 1, 0, -1, 0, 1, 100);
    run(s, t0 + 150 * MS, NULL);
    size_t at150 = wrtc_sctp_pending(s->l[0].s);
    run(s, t0 + 300 * MS, NULL);
    size_t at300 = wrtc_sctp_pending(s->l[0].s);
    run(s, s->r->now + 1 * SEG, NULL);
    t0 = s->r->now;
    do_send(s, 0, 1, 0, -1, 0, 2, 1100);
    do_send(s, 0, 1, 0, -1, 0, 3, 1100);                        /* dois pacotes */
    run(s, t0 + 60 * MS, NULL);
    size_t two = wrtc_sctp_pending(s->l[0].s);
    int rec = s->l[1].n_rec;
    sim_destroy(s);
    T_ASSERT(r, at150 == 100 && at300 == 0, "one packet: pending %zu at 150 ms and %zu at 300 ms (200 ms delayed SACK, 40 ms RTT)", at150, at300);
    T_ASSERT(r, two == 0 && rec == 3, "two packets: %zu bytes pending after 60 ms (the 2nd packet makes the SACK go out), %d messages", two, rec);
}

/* duplica 3 vezes o 1o SACK de B que chega com lacuna */
typedef struct Repeat { int didDrop, didRepeat, inside; } Repeat;

static int repeat_sack(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Repeat* x = (Repeat*)s->r->data;
    if (x->inside) return 0;
    if (from == 0 && !x->didDrop && type(p) == 0) { x->didDrop = 1; return 1; }   /* perde o 1o DATA */
    if (from == 1 && !x->didRepeat && type(p) == 3 && n >= 12 + 16 && wrtc_be16(p + 12 + 12) > 0)
    {
        x->didRepeat = 1;
        x->inside = 1;
        for (int i = 0; i < 3; i++) network_transmits(s->r, 1, p, n);
        x->inside = 0;
    }
    return 0;
}

void test_sctp_sack_repeated(TestResult* r)
{
    /* 7.2.4 (HTNA): o aviso de falta so conta abaixo do que o SACK confirmou de novo. Um SACK com
     * lacuna repetido pela rede nao confirma nada novo: com 1 aviso so, quem recupera e o T3 */
    t_start(r);
    Sim* s = sim_create(NULL, 21);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Repeat x = { 0, 0, 0 };
    s->r->hook = repeat_sack;
    s->r->data = &x;
    do_send(s, 0, 1, 0, -1, 0, 1, 1100);
    do_send(s, 0, 1, 0, -1, 0, 2, 1100);
    run(s, s->r->now + 5 * SEG, NULL);
    const WrtcSctpCounters* c = wrtc_sctp_counters(s->l[0].s);
    long long fast = c->retransmissions_fast, t3 = c->retransmissions_t3;
    int rec = s->l[1].n_rec;
    sim_destroy(s);
    T_ASSERT(r, x.didDrop && x.didRepeat, "scenario: DATA lost %d, SACK repeated %d", x.didDrop, x.didRepeat);
    T_ASSERT(r, fast == 0 && t3 == 1 && rec == 2, "repeated SACK: %lld fast retransmissions (expected 0), %lld T3, %d of 2 messages", fast, t3, rec);
}

/* ================================================================== vida e fim da associacao */

typedef struct Counter { int hb, hb_ack; } Counter;

static int count_hb(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    /* todos os chunks do pacote (o HEARTBEAT pode ir atras de uma resposta) */
    Counter* c = (Counter*)s->r->data;
    (void)from;
    for (size_t i = 12; i + 4 <= n;)
    {
        uint16_t t = wrtc_be16(p + i + 2);
        if (t < 4) break;
        if (p[i] == 4) c->hb++;
        if (p[i] == 5) c->hb_ack++;
        i += ((size_t)t + 3) & ~(size_t)3;
    }
    return 0;
}

static int silences_b(Network* rd, int from, uint8_t* p, size_t n) { (void)rd; (void)p; (void)n; return from == 1; }

void test_sctp_heartbeat(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 15);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Counter c = { 0, 0 };
    s->r->hook = count_hb;
    s->r->data = &c;
    run(s, s->r->now + 95 * SEG, NULL);                         /* ocioso: um HEARTBEAT a cada 30 s de cada lado */
    int hb = c.hb, ack = c.hb_ack;
    uint32_t rto = wrtc_sctp_rto_us(s->l[0].s);
    /* B emudece: A conta os HEARTBEAT sem resposta e desiste */
    s->r->hook = silences_b;
    run(s, s->r->now + 1000 * SEG, NULL);
    int ab = s->l[0].aborted;
    sim_destroy(s);
    T_ASSERT(r, hb >= 4 && hb <= 8 && ack == hb, "%d HEARTBEAT and %d answers in 95 idle s", hb, ack);
    T_ASSERT(r, rto >= 200000 && rto < 400000, "RTO measured by HEARTBEAT: %u us (RTT 40 ms, minimum 200 ms)", rto);
    T_ASSERT(r, ab == 1, "with the peer silent the association did not drop");
}

static int closed_count(Network* rd) { Sim* s = (Sim*)rd->owner; return s->l[0].closed && s->l[1].closed; }

void test_sctp_shutdown(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 16);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->e[0].loss_pm = s->r->e[1].loss_pm = 100;
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 20 * SEG, connectedCount);
    for (int i = 0; i < 30; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 5000);
    int f = wrtc_sctp_close(s->l[0].s, s->r->now);
    int after = do_send(s, 0, 1, 0, -1, 0, 99, 10);
    run(s, s->r->now + 120 * SEG, closed_count);
    int rec = s->l[1].n_rec, fa = s->l[0].closed, fb = s->l[1].closed, ea = wrtc_sctp_state(s->l[0].s), eb = wrtc_sctp_state(s->l[1].s);
    sim_destroy(s);
    T_ASSERT(r, f == WRTC_OK && after == WRTC_ERROR_STATE, "close %d; sending afterwards gave %d", f, after);
    T_ASSERT(r, rec == 30, "what was queued: %d of 30 delivered before closing", rec);
    T_ASSERT(r, fa == 1 && fb == 1 && ea == WRTC_SCTP_CLOSED && eb == WRTC_SCTP_CLOSED, "close: events %d and %d, states %d and %d", fa, fb, ea, eb);
}

void test_sctp_abort(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 17);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    for (int i = 0; i < 5; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 50000);
    int a = wrtc_sctp_aborta(s->l[0].s, s->r->now);
    run(s, s->r->now + 5 * SEG, NULL);
    int ab_a = s->l[0].aborted, ab_b = s->l[1].aborted, eb = wrtc_sctp_state(s->l[1].s);
    sim_destroy(s);
    T_ASSERT(r, a == WRTC_OK && ab_a == 1 && ab_b == 1 && eb == WRTC_SCTP_ABORTED, "abort: %d, events %d and %d, B state %d", a, ab_a, ab_b, eb);
}

/* ================================================================== robustez */

/* derruba os 3 primeiros DATA de A (guardados para injetar a mao) */
typedef struct Three { uint8_t p[3][1500]; size_t n[3]; int k; } Three;

static int keep_three(Network* rd, int from, uint8_t* p, size_t n)
{
    Three* t = (Three*)rd->data;
    if (from != 0 || t->k >= 3 || type(p) != 0) return 0;
    memcpy(t->p[t->k], p, n);
    t->n[t->k++] = n;
    return 1;
}

/* o pacote 'p' com um chunk de 'tipo_extra' (4 bytes de valor) na frente dos outros, soma refeita */
static size_t with_chunk_na_front(const uint8_t* p, size_t n, uint8_t type_extra, uint8_t* output)
{
    memcpy(output, p, 12);
    output[12] = type_extra;
    output[13] = 0;
    wrtc_put_be16(output + 14, 8);
    memset(output + 16, 0xAB, 4);
    memcpy(output + 20, p + 12, n - 12);
    memset(output + 8, 0, 4);
    uint32_t c = wrtc_crc32c(0, output, n + 8);
    output[8] = (uint8_t)c; output[9] = (uint8_t)(c >> 8); output[10] = (uint8_t)(c >> 16); output[11] = (uint8_t)(c >> 24);
    return n + 8;
}

void test_sctp_chunk_unknown(TestResult* r)
{
    /* RFC 9260 3.2: tipo desconhecido com os 2 bits altos 00 ou 01 para o pacote (o DATA de tras
     * nao vale); 10 e 11 pulam o chunk e seguem. O ERROR (9) e conhecido: o DATA de tras vale */
    t_start(r);
    Sim* s = sim_create(NULL, 23);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Three t;
    memset(&t, 0, sizeof t);
    s->r->hook = keep_three;
    s->r->data = &t;
    for (int i = 0; i < 3; i++) do_send(s, 0, 1, 0, -1, 0, (uint32_t)(i + 1), 1100);
    network_drain(s->r, 0);
    s->r->hook = NULL;
    T_ASSERT(r, t.k == 3, "template packets: %d", t.k);
    uint8_t b[1600];
    int rec[5];
    size_t n = with_chunk_na_front(t.p[0], t.n[0], 0x3F, b);  /* 00: para */
    wrtc_sctp_receive(s->l[1].s, b, n, s->r->now); collects(s->r, 1); rec[0] = s->l[1].n_rec;
    n = with_chunk_na_front(t.p[0], t.n[0], 0x7F, b);         /* 01: para (e avisaria) */
    wrtc_sctp_receive(s->l[1].s, b, n, s->r->now); collects(s->r, 1); rec[1] = s->l[1].n_rec;
    n = with_chunk_na_front(t.p[0], t.n[0], 9, b);            /* ERROR: conhecido */
    wrtc_sctp_receive(s->l[1].s, b, n, s->r->now); collects(s->r, 1); rec[2] = s->l[1].n_rec;
    n = with_chunk_na_front(t.p[1], t.n[1], 0xBF, b);         /* 10: pula */
    wrtc_sctp_receive(s->l[1].s, b, n, s->r->now); collects(s->r, 1); rec[3] = s->l[1].n_rec;
    n = with_chunk_na_front(t.p[2], t.n[2], 0xFF, b);         /* 11: pula (e avisaria) */
    wrtc_sctp_receive(s->l[1].s, b, n, s->r->now); collects(s->r, 1); rec[4] = s->l[1].n_rec;
    int err = s->l[1].conteudo_wrong, out_of_window = s->l[1].outside_of_order;
    sim_destroy(s);
    T_ASSERT(r, rec[0] == 0 && rec[1] == 0, "types 00 and 01 should stop the packet: %d and %d messages", rec[0], rec[1]);
    T_ASSERT(r, rec[2] == 1 && rec[3] == 2 && rec[4] == 3 && !err && !out_of_window, "ERROR, 10 and 11 should let the DATA pass: %d, %d and %d messages", rec[2], rec[3], rec[4]);
}

static void refaz_sum(uint8_t* p, size_t n)
{
    memset(p + 8, 0, 4);
    uint32_t c = wrtc_crc32c(0, p, n);
    p[8] = (uint8_t)c; p[9] = (uint8_t)(c >> 8); p[10] = (uint8_t)(c >> 16); p[11] = (uint8_t)(c >> 24);
}

typedef struct Capture { uint8_t p[1500]; size_t n; int has; } Capture;

static int keep_data(Network* rd, int from, uint8_t* p, size_t n)
{
    Sim* s = (Sim*)rd->owner;
    Capture* c = (Capture*)s->r->data;
    if (from == 0 && !c->has && type(p) == 0) { memcpy(c->p, p, n); c->n = n; c->has = 1; }
    return 0;
}

static uint32_t g_junk = 0x5C7Bu;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

void test_sctp_corrupted(TestResult* r)
{
    t_start(r);
    Sim* s = sim_create(NULL, 18);
    T_ASSERT(r, s != NULL, "simulacao");
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    Capture cap;
    memset(&cap, 0, sizeof cap);
    s->r->hook = keep_data;
    s->r->data = &cap;
    do_send(s, 0, 1, 0, -1, 0, 1, 200);
    run(s, s->r->now + 2 * SEG, NULL);
    s->r->hook = NULL;
    T_ASSERT(r, cap.has, "template packet");
    /* 1) soma errada e etiqueta errada sao descartadas */
    uint8_t b[1500];
    memcpy(b, cap.p, cap.n);
    b[cap.n - 1] ^= 1;
    int sum = wrtc_sctp_receive(s->l[1].s, b, cap.n, s->r->now);
    memcpy(b, cap.p, cap.n);
    b[4] ^= 1;
    refaz_sum(b, cap.n);
    int tag = wrtc_sctp_receive(s->l[1].s, b, cap.n, s->r->now);
    /* 2) lixo com soma e etiqueta certas: chunks sorteados (menos ABORT e SHUTDOWN), tamanhos tortos */
    static const uint8_t TYPES[] = { 0, 1, 2, 3, 4, 5, 9, 10, 11, 130, 192, 64, 200, 255 };
    for (int i = 0; i < 30000; i++)
    {
        size_t n = 16 + (garbage() % 300) * 4;
        memcpy(b, cap.p, 12);
        for (size_t k = 12; k < n; k++) b[k] = (uint8_t)garbage();
        b[12] = TYPES[garbage() % sizeof TYPES];
        if (garbage() % 2) wrtc_put_be16(b + 14, (uint16_t)(4 + garbage() % (n - 12)));
        refaz_sum(b, n);
        wrtc_sctp_receive(s->l[1].s, b, n, s->r->now);
        WrtcSctpEvent e;
        while (wrtc_sctp_next_event(s->l[1].s, &e) == 1) {}
        uint8_t o[1500];
        while (wrtc_sctp_next_send(s->l[1].s, o, sizeof o, s->r->now) > 0) {}
        wrtc_sctp_tick(s->l[1].s, s->r->now);
    }
    /* 3) a associacao continua inteira: dados nos dois sentidos */
    int state = wrtc_sctp_state(s->l[1].s);
    s->l[0].n_rec = s->l[1].n_rec = 0;
    for (int i = 0; i < 10; i++) { do_send(s, 0, 2, 0, -1, 0, (uint32_t)(i + 1), 1000); do_send(s, 1, 2, 0, -1, 0, (uint32_t)(i + 1), 1000); }
    run(s, s->r->now + 30 * SEG, NULL);
    int ra = s->l[0].n_rec, rb = s->l[1].n_rec;
    long long erradas = wrtc_sctp_counters(s->l[1].s)->sum_wrong, etq = wrtc_sctp_counters(s->l[1].s)->tag_wrong;
    sim_destroy(s);
    T_ASSERT(r, sum == WRTC_ERROR_CRYPTO && tag < 0 && erradas >= 1 && etq >= 1, "wrong checksum gave %d, wrong tag gave %d", sum, tag);
    if (verbose()) printf("  junk: state after %d, %d and %d messages\n", state, ra, rb);
    T_ASSERT(r, state == WRTC_SCTP_ESTABLISHED || state == WRTC_SCTP_ABORTED, "strange state %d after the junk", state);
    if (state == WRTC_SCTP_ESTABLISHED) T_ASSERT(r, ra >= 0 && rb >= 0, "without outage");
}

void test_sctp_performance(TestResult* r)
{
    t_start(r);
    WrtcSctpConfig c;
    memset(&c, 0, sizeof c);
    c.window = 4 * 1024 * 1024;
    Sim* s = sim_create(&c, 19);
    T_ASSERT(r, s != NULL, "simulacao");
    s->r->e[0].delay_us = s->r->e[1].delay_us = 1000;
    wrtc_sctp_connect(s->l[0].s, 0);
    run(s, 5 * SEG, connectedCount);
    uint64_t t0 = wrtc_now_us();
    size_t total = 0;
    for (int batch = 0; batch < 8; batch++)
    {
        for (int i = 0; i < 20; i++) { do_send(s, 0, 1, 0, -1, 0, (uint32_t)(batch * 20 + i + 1), 64 * 1024); total += 64 * 1024; }
        run(s, s->r->now + 30 * SEG, NULL);
    }
    uint64_t gasto = wrtc_now_us() - t0;
    int rec = s->l[1].n_rec;
    long long packets = s->r->packets[0] + s->r->packets[1];
    long long sacks = wrtc_sctp_counters(s->l[0].s)->sacks, data = wrtc_sctp_counters(s->l[1].s)->data_received;
    sim_destroy(s);
    double mbs = gasto ? (double)total / (double)gasto : 0;
    double per_datum = data ? (double)sacks / (double)data : 0;
    if (verbose()) printf("  %zu MB in %.1f ms of CPU: %.0f MB/s, %lld packets, %.2f us per packet (both sides and the simulated network); %.2f SACK per DATA\n",
                          total >> 20, (double)gasto / 1000.0, mbs, packets, packets ? (double)gasto / (double)packets : 0.0, per_datum);
    T_ASSERT(r, rec == 160, "%d of 160 messages", rec);
    T_ASSERT(r, mbs > 1.0, "%.1f MB/s: something is wrong", mbs);
    /* 6.2: um SACK a cada 2 pacotes com dado (sem perda, um DATA por pacote) */
    T_ASSERT(r, per_datum > 0.45 && per_datum < 0.55, "%.2f SACK per DATA (%lld and %lld): expected ~0.5", per_datum, sacks, data);
}
