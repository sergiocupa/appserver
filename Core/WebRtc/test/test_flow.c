//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Fluxo (etapa 2.9): recepcao e envio de midia.
//
//  Rede simulada com relogio virtual (como a dos testes de ICE): cada sentido com atraso,
//  variacao, perda, duplicacao e reordenacao proprios, sorteados por semente, e ganchos para
//  descartar pacotes escolhidos. O envio manda a amostra da 2.8 (VP8 ou H.264) a 30 quadros/s,
//  pelo ritmo; a recepcao devolve NACK, PLI/FIR e RR; o envio reenvia (RTX), manda SR e muda
//  para quadro-chave quando pedem. Do outro lado, cada quadro e conferido: em ordem, igual ao
//  que saiu e com o instante de captura reconstruido pelo SR.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "test_samples.h"
#include "media/wrtc_receiver.h"
#include "media/wrtc_sender.h"
#include "media/wrtc_pacer.h"
#include "media/wrtc_stats.h"
#include "media/wrtc_sync.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SEG      1000000ull
#define MS       1000ull
#define SSRC_V   0x11223344u
#define SSRC_RTX 0x55667788u
#define SSRC_RX  0x0BADCAFEu
#define PT_V     96
#define PT_RTX   97
#define NTP_ZERO ((uint64_t)3900000000u << 32)
#define MAX_FLIGHT  2048
#define MAX_Q    4096
#define FRAME_US 33333

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== rede simulada */

typedef struct Link
{
    uint32_t delay_us, variation_us;         /* atraso = atraso_us +- variacao_us */
    uint32_t loss_pm, dup_pm, reorder_pm;   /* por mil */
    uint32_t reorder_us;                     /* atraso extra de quem e reordenado (0..reordem_us) */
} Link;

typedef struct Flight
{
    uint64_t arrives, order;
    int      active, run_loop;
    uint16_t n;
    uint8_t  d[1600];
} Flight;

typedef struct SimConfig
{
    WrtcFormat format;
    int         rtx, nack, pli, fir;
    uint32_t    wait_reorder_ms, wait_max_ms;
    size_t      payload_max;
    uint32_t    rate_bps;
    int         unpaced;
    uint64_t    length_us;
    Link      ida, run_loop;
    uint32_t    seed;
    uint16_t    seq0;
    uint32_t    ts0;
} SimConfig;

typedef struct Sim Sim;
typedef int  (*Drop)(Sim* s, int run_loop, const uint8_t* p, size_t n);
typedef void (*Watches)(Sim* s, int run_loop, const uint8_t* p, size_t n);

struct Sim
{
    SimConfig     c;
    uint64_t      now, end;
    uint32_t      seed;
    Flight*          flight;
    uint64_t      order;
    Sample*      a;
    WrtcSender*    env;
    WrtcPacer*    rit;
    WrtcReceiver* rec;
    /* fonte */
    int           k, idx;
    uint64_t      next_frame;
    uint32_t      ts_k[MAX_Q];
    int           sample_k[MAX_Q];
    uint64_t      capture_k[MAX_Q];
    uint8_t       entregue_k[MAX_Q];
    /* destino */
    int           last_k, deliveredCount, outside_order, different, sync_checked;
    int64_t       worst_sync_us;
    char          reason[256];
    uint64_t      next_rr, next_sr;
    int           hung;
    /* ganchos */
    Drop      drop;
    Watches       watches;
    void*         data;
    long long     lost_network, duplicates_network;
    int           ignore_key, only_common;                 /* codificador que nao atende; fonte sem quadro-chave */
};

static uint32_t draws(Sim* s) { s->seed = s->seed * 1103515245u + 12345u; return (s->seed >> 8) & 0xFFFFFF; }

static void transmits(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    const Link* e = run_loop ? &s->c.run_loop : &s->c.ida;
    if (s->watches) s->watches(s, run_loop, p, n);
    if (s->drop && s->drop(s, run_loop, p, n)) { s->lost_network++; return; }
    if (e->loss_pm && draws(s) % 1000 < e->loss_pm) { s->lost_network++; return; }
    int copies = 1 + (e->dup_pm && draws(s) % 1000 < e->dup_pm);
    if (copies > 1) s->duplicates_network++;
    for (int c = 0; c < copies; c++)
    {
        uint64_t delay = e->delay_us;
        if (e->variation_us) delay = delay + draws(s) % (2u * e->variation_us + 1) - e->variation_us;
        if (e->reorder_pm && draws(s) % 1000 < e->reorder_pm) delay += draws(s) % (e->reorder_us + 1);
        int i = 0;
        while (i < MAX_FLIGHT && s->flight[i].active) i++;
        if (i == MAX_FLIGHT || n > sizeof s->flight[i].d) { s->lost_network++; return; }
        Flight* v = &s->flight[i];
        v->active = 1;
        v->run_loop = run_loop;
        v->arrives = s->now + delay;
        v->order = s->order++;
        v->n = (uint16_t)n;
        memcpy(v->d, p, n);
    }
}

static uint64_t next_arrival(const Sim* s)
{
    uint64_t t = UINT64_MAX;
    for (int i = 0; i < MAX_FLIGHT; i++) if (s->flight[i].active && s->flight[i].arrives < t) t = s->flight[i].arrives;
    return t;
}

/* RTCP que chega ao envio: RR, NACK, PLI, FIR. */
static void rtcp_in_send(Sim* s, const uint8_t* d, size_t n)
{
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    wrtc_rtcp_reader(&l, d, n);
    while (wrtc_rtcp_next(&l, &p) == 1)
    {
        if (p.type == WRTC_RTCP_RR || p.type == WRTC_RTCP_SR)
        {
            for (int b = 0; b < p.n_blocks; b++) wrtc_sender_rr(s->env, &p.blocks[b], s->now);
            /* o RTT do transporte vale para a recepcao (numa conexao, os dois lados mandam) */
            wrtc_receiver_rtt(s->rec, wrtc_sender_rtt_us(s->env));
        }
        else if (p.type == WRTC_RTCP_RTPFB && p.fmt == 1 && p.ssrc_media == SSRC_V)
        {
            uint16_t seqs[1024];
            int k = wrtc_rtcp_nack(&p, seqs, 1024);
            if (k > 0) wrtc_sender_nack(s->env, s->rit, seqs, k, s->now);
        }
        else if (p.type == WRTC_RTCP_PSFB && p.fmt == 1 && p.ssrc_media == SSRC_V) wrtc_sender_pli(s->env);
        else if (p.type == WRTC_RTCP_PSFB && p.fmt == 4)
        {
            WrtcRtcpFir f[4];
            int k = wrtc_rtcp_fir(&p, f, 4);
            for (int i = 0; i < k; i++) if (f[i].ssrc == SSRC_V) wrtc_sender_fir(s->env, f[i].seq);
        }
    }
}

static void rtcp_na_reception(Sim* s, const uint8_t* d, size_t n)
{
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    wrtc_rtcp_reader(&l, d, n);
    while (wrtc_rtcp_next(&l, &p) == 1)
        if (p.type == WRTC_RTCP_SR && p.ssrc == SSRC_V) wrtc_receiver_sr(s->rec, p.ntp, p.rtp_ts, s->now);
}

static void deliver(Sim* s)
{
    for (;;)
    {
        int m = -1;
        for (int i = 0; i < MAX_FLIGHT; i++)
        {
            const Flight* v = &s->flight[i];
            if (!v->active || v->arrives > s->now) continue;
            if (m < 0 || v->arrives < s->flight[m].arrives || (v->arrives == s->flight[m].arrives && v->order < s->flight[m].order)) m = i;
        }
        if (m < 0) return;
        Flight* v = &s->flight[m];
        v->active = 0;
        if (v->run_loop) rtcp_in_send(s, v->d, v->n);
        else if (wrtc_rtp_e_rtcp(v->d, v->n)) rtcp_na_reception(s, v->d, v->n);
        else wrtc_receiver_rtp(s->rec, v->d, v->n, s->now);
    }
}

static void collects(Sim* s)
{
    WrtcFrame q;
    while (wrtc_receiver_frame(s->rec, s->now, &q) == 1)
    {
        int k = s->last_k + 1;
        while (k < s->k && s->ts_k[k] != q.ts) k++;
        if (k >= s->k)
        {
            s->outside_order++;
            snprintf(s->reason, sizeof s->reason, "frame with ts %u out of order (the last was %d)", q.ts, s->last_k);
            continue;
        }
        const Sample* a = s->a;
        char m[200];
        if (!same_frame(s->c.format, a->q[s->sample_k[k]], a->tq[s->sample_k[k]], q.data, q.n, m, sizeof m))
        {
            s->different++;
            snprintf(s->reason, sizeof s->reason, "frame %d differs from the one sent: %s", k, m);
        }
        int64_t t;
        if (wrtc_receiver_instant(s->rec, q.ts, &t))
        {
            int64_t truth = wrtc_ntp_to_us(wrtc_sender_ntp(s->env, s->capture_k[k]));
            int64_t error = t > truth ? t - truth : truth - t;
            if (error > s->worst_sync_us) s->worst_sync_us = error;
            s->sync_checked++;
        }
        s->last_k = k;
        s->entregue_k[k] = 1;
        s->deliveredCount++;
    }
}

static void feedback(Sim* s, int with_rr)
{
    uint8_t b[1500];
    WrtcRtcpWriter w;
    wrtc_rtcp_writer(&w, b, sizeof b);
    if (with_rr)
    {
        WrtcRtcpBlock bl;
        wrtc_receiver_block(s->rec, s->now, &bl);
        wrtc_rtcp_put_rr(&w, SSRC_RX, &bl, 1);
    }
    int n = wrtc_receiver_rtcp(s->rec, s->now, &w);
    if ((with_rr || n > 0) && !w.error) transmits(s, 1, b, w.n);
}

static void do_send(Sim* s)
{
    uint8_t b[1600];
    if (s->now >= s->next_frame && s->next_frame < s->c.length_us && s->k < MAX_Q)
    {
        if (wrtc_sender_request_keyframe(s->env) && !s->ignore_key) s->idx = 0;   /* o "codificador" manda um quadro-chave */
        int k = s->k++;
        s->ts_k[k] = wrtc_sender_ts(s->env, s->now);
        s->sample_k[k] = s->idx;
        s->capture_k[k] = s->now;
        int input = WRTC_INPUT_ANNEX_B;
        wrtc_sender_frame(s->env, s->rit, s->a->q[s->idx], s->a->tq[s->idx], input, s->now, s->now);
        s->idx = (s->idx + 1) % s->a->nq;
        if (s->only_common) while (s->idx == 0 || s->idx == 15) s->idx = (s->idx + 1) % s->a->nq;   /* os quadros-chave da amostra */
        s->next_frame += FRAME_US;
    }
    int m;
    while ((m = wrtc_pacer_next(s->rit, s->now, b, sizeof b, NULL)) > 0) transmits(s, 0, b, (size_t)m);
    if (s->now >= s->next_sr)
    {
        WrtcRtcpWriter w;
        wrtc_rtcp_writer(&w, b, sizeof b);
        if (wrtc_sender_sr(s->env, s->now, &w, NULL, 0) == WRTC_OK) transmits(s, 0, b, w.n);
        s->next_sr += SEG;
    }
}

static uint64_t smallest(uint64_t a, uint64_t b) { return a < b ? a : b; }

static void run_sim(Sim* s)
{
    uint64_t same = 0, previous = UINT64_MAX;
    while (s->now < s->end)
    {
        uint64_t t = s->end;
        if (s->next_frame < s->c.length_us) t = smallest(t, s->next_frame);
        t = smallest(t, wrtc_pacer_deadline(s->rit, s->now));
        t = smallest(t, next_arrival(s));
        t = smallest(t, wrtc_receiver_deadline(s->rec, s->now));
        t = smallest(t, s->next_rr);
        t = smallest(t, s->next_sr);
        if (t < s->now) t = s->now;
        if (t == previous) { if (++same > 100000) { s->hung = 1; return; } }
        else same = 0;
        previous = t;
        s->now = t;
        deliver(s);
        collects(s);
        do_send(s);
        int rr = s->now >= s->next_rr;
        feedback(s, rr);
        if (rr) s->next_rr += 500 * MS;
        collects(s);
    }
}

static void sim_destroy(Sim* s)
{
    if (!s) return;
    wrtc_sender_destroy(s->env);
    wrtc_pacer_destroy(s->rit);
    wrtc_receiver_destroy(s->rec);
    sample_free(s->a);
    free(s->flight);
    free(s);
}

static Sim* sim_create(const SimConfig* c)
{
    Sim* s = (Sim*)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->c = *c;
    if (!s->c.rate_bps) s->c.rate_bps = 2000000;
    if (s->c.unpaced) s->c.rate_bps = 0;
    s->seed = c->seed ? c->seed : 1;
    s->end = s->c.length_us + 2 * SEG;                       /* tempo para o que estiver em voo */
    s->last_k = -1;
    s->flight = (Flight*)calloc(MAX_FLIGHT, sizeof(Flight));
    s->a = sample_read(c->format);
    WrtcSenderConfig ec;
    memset(&ec, 0, sizeof ec);
    ec.format = c->format;
    ec.ssrc = SSRC_V;
    ec.pt = PT_V;
    ec.ssrc_rtx = c->rtx ? SSRC_RTX : 0;
    ec.pt_rtx = PT_RTX;
    ec.payload_max = c->payload_max;
    ec.ext_mid = 1;
    strcpy(ec.mid, "0");
    ec.ntp_zero = NTP_ZERO;
    ec.seq_ts_fixed = 1;
    ec.seq_initial = c->seq0;
    ec.ts_initial = c->ts0;
    strcpy(ec.cname, "test-flow");
    s->env = wrtc_sender_create(&ec, 0);
    WrtcPacerConfig rc;
    memset(&rc, 0, sizeof rc);
    rc.rate_bps = s->c.rate_bps;
    s->rit = wrtc_pacer_create(&rc);
    WrtcReceiverConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.format = c->format;
    cc.ssrc = SSRC_V;
    cc.pt = PT_V;
    cc.ssrc_rtx = c->rtx ? SSRC_RTX : 0;
    cc.pt_rtx = PT_RTX;
    cc.local_ssrc = SSRC_RX;
    cc.nack = c->nack;
    cc.pli = c->pli;
    cc.fir = c->fir;
    cc.wait_reorder_ms = c->wait_reorder_ms;
    cc.wait_max_ms = c->wait_max_ms;
    s->rec = wrtc_receiver_create(&cc);
    s->next_rr = 500 * MS;
    if (!s->flight || !s->a || !s->env || !s->rit || !s->rec) { sim_destroy(s); return NULL; }
    return s;
}

static SimConfig config_default(WrtcFormat f, uint64_t length_us)
{
    SimConfig c;
    memset(&c, 0, sizeof c);
    c.format = f;
    c.rtx = c.nack = c.pli = 1;
    c.length_us = length_us;
    c.ida.delay_us = c.run_loop.delay_us = 40000;
    c.seq0 = 65000;                                           /* passa pela volta do SEQ */
    c.ts0 = 0xFFFFFFFFu - 5u * 90000u;                        /* e do timestamp, aos 5 s */
    return c;
}

static int sim_read_rtp(const uint8_t* p, size_t n, WrtcRtp* x) { return !wrtc_rtp_e_rtcp(p, n) && wrtc_rtp_read(x, p, n) == WRTC_OK; }

static void summary(const Sim* s, const char* name)
{
    if (!verbose()) return;
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    const WrtcSenderCounters* ec = wrtc_sender_counters(s->env);
    printf("  %s: %d of %d frames; network lost %lld and duplicated %lld; NACK %lld seqs in %lld packets, resends %lld (denied %lld),"
           "recovered %lld, given up %lld, repeated %lld, PLI %lld, FIR %lld; worst instant %lld us; RTT %u us\n",
           name, s->deliveredCount, s->k, s->lost_network, s->duplicates_network, rc->nacks, rc->packets_nack, ec->resends, ec->resends_denied,
           rc->recovered, rc->given_up, rc->repeated, rc->plis, rc->firs, (long long)s->worst_sync_us, wrtc_sender_rtt_us(s->env));
}

/* Confere o que vale em toda simulacao: em ordem, igual ao que saiu, instante < 1 ms. */
#define CHECK_SIM(r, s)                                                                                              \
    do {                                                                                                               \
        T_ASSERT(r, !(s)->hung, "the simulation stopped in time (a deadline that never moves) at %llu us", (unsigned long long)(s)->now); \
        T_ASSERT(r, (s)->outside_order == 0 && (s)->different == 0, "%s", (s)->reason);                                 \
        T_ASSERT(r, (s)->sync_checked == 0 || (s)->worst_sync_us < 1000, "capture instant with an error of %lld us", (long long)(s)->worst_sync_us); \
    } while (0)

/* ================================================================== RFC 3550: estatistica e jitter */

void test_stream_statistic(TestResult* r)
{
    WrtcStatistic s;
    WrtcRtcpBlock b;
    t_start(r);
    wrtc_stats_init(&s, 7, 90000);
    /* 100 em ordem passando pela volta: 65500 .. 63 */
    for (int i = 0; i < 100; i++) wrtc_stats_packet(&s, (uint16_t)(65500 + i), (uint32_t)i * 3000, (uint64_t)i * 33333, 0);
    wrtc_stats_block(&s, 0, &b);
    T_ASSERT(r, b.largest_seq == 65536u + 63 && b.lost_count == 0 && b.fraction == 0 && b.ssrc == 7, "in order: highest %u, lost %d, fraction %u", b.largest_seq, b.lost_count, b.fraction);
    /* 10 perdidos e 30 recebidos: fracao 10/40 = 64/256 */
    for (int i = 0; i < 40; i++) if (i >= 10) wrtc_stats_packet(&s, (uint16_t)(64 + i), 0, 0, 0);
    wrtc_stats_block(&s, 0, &b);
    T_ASSERT(r, b.lost_count == 10 && b.fraction == 64 && b.largest_seq == 65536u + 103, "gap: lost %d, fraction %u, max %u", b.lost_count, b.fraction, b.largest_seq);
    /* intervalo sem perda: fracao volta a 0, o acumulado fica */
    for (int i = 0; i < 20; i++) wrtc_stats_packet(&s, (uint16_t)(104 + i), 0, 0, 0);
    wrtc_stats_block(&s, 0, &b);
    T_ASSERT(r, b.lost_count == 10 && b.fraction == 0, "no loss in the interval: lost %d, fraction %u", b.lost_count, b.fraction);
    /* repetidos contam como recebidos (RFC 3550 A.3): o acumulado desce e a fracao fica 0 */
    for (int i = 0; i < 4; i++) wrtc_stats_packet(&s, 123, 0, 0, 0);
    wrtc_stats_block(&s, 0, &b);
    T_ASSERT(r, b.lost_count == 6 && b.fraction == 0, "repeated: lost %d, fraction %u", b.lost_count, b.fraction);
    /* fora de ordem dentro de MAX_MISORDER nao muda o maior */
    wrtc_stats_packet(&s, 70, 0, 0, 0);
    T_ASSERT(r, wrtc_stats_largest(&s) == 65536u + 123, "out of order changed the highest");
    /* salto maior que MAX_DROPOUT: o primeiro fica de fora; o seguinte confirma e a fonte reinicia */
    T_ASSERT(r, wrtc_stats_packet(&s, 20000, 0, 0, 0) == 0 && wrtc_stats_largest(&s) == 65536u + 123, "jump accepted without confirmation");
    T_ASSERT(r, wrtc_stats_packet(&s, 20001, 0, 0, 0) == 1 && wrtc_stats_largest(&s) == 20001 && wrtc_stats_lost(&s) == 0, "restart: max %u, lost %d",
             wrtc_stats_largest(&s), wrtc_stats_lost(&s));
    /* acumulado limitado a 24 bits com sinal */
    wrtc_stats_init(&s, 7, 90000);
    for (int i = 0; i < 3; i++) wrtc_stats_packet(&s, 10, 0, 0, 0);
    s.received_count += 0x900000;
    wrtc_stats_block(&s, 0, &b);
    T_ASSERT(r, b.lost_count == -0x800000, "negative cumulative not clamped: %d", b.lost_count);
    /* LSR e DLSR: SR recebido em 1 s, bloco em 2,5 s */
    uint64_t ntp = ((uint64_t)0x12345678u << 32) | 0x9ABCDEF0u;
    wrtc_stats_sr(&s, ntp, 1 * SEG);
    wrtc_stats_block(&s, 2500 * MS, &b);
    T_ASSERT(r, b.lsr == 0x56789ABCu && b.dlsr == 98304, "LSR %08x, DLSR %u (expected 56789abc and 98304)", b.lsr, b.dlsr);
}

void test_stream_jitter(TestResult* r)
{
    WrtcStatistic s;
    t_start(r);
    /* conta a mao (RFC 3550 A.8): transito +160 e de novo +160 em unidades de timestamp */
    wrtc_stats_init(&s, 1, 8000);
    wrtc_stats_packet(&s, 1, 0, 0, 0);
    wrtc_stats_packet(&s, 2, 160, 40000, 0);                  /* chegou 20 ms depois do esperado */
    T_ASSERT(r, s.jitter16 == 160 && wrtc_stats_jitter(&s) == 10, "step 1: J*16 = %u (expected 160)", s.jitter16);
    wrtc_stats_packet(&s, 3, 320, 80000, 0);
    T_ASSERT(r, s.jitter16 == 310 && wrtc_stats_jitter(&s) == 19, "step 2: J*16 = %u (expected 310)", s.jitter16);
    /* transito constante: jitter 0 */
    wrtc_stats_init(&s, 1, 90000);
    for (int i = 0; i < 50; i++) wrtc_stats_packet(&s, (uint16_t)i, (uint32_t)i * 9000, (uint64_t)i * 100000 + 5000, 0);
    T_ASSERT(r, wrtc_stats_jitter(&s) == 0, "transito constante deu jitter %u", wrtc_stats_jitter(&s));
    /* 5000 pacotes de video com chegada sorteada: a versao inteira bate com uma conta independente,
     * e com a versao em ponto flutuante do RFC (J += (|D| - J) / 16) dentro de 1 unidade */
    uint32_t silence = 99, j16 = 0, transit_ant = 0;
    double jf = 0;
    wrtc_stats_init(&s, 1, 90000);
    for (int i = 0; i < 5000; i++)
    {
        silence = silence * 1103515245u + 12345u;
        uint32_t ts = 0xFFFFF000u + (uint32_t)(i / 3) * 3000u;    /* 3 pacotes por quadro, ts dando a volta */
        uint64_t arrival = (uint64_t)(i / 3) * 33333u + (uint64_t)(i % 3) * 300u + ((silence >> 8) % 20000u) + 7 * SEG;
        int retransmission = i % 97 == 50;
        wrtc_stats_packet(&s, (uint16_t)i, ts, arrival, retransmission);
        if (retransmission) continue;
        uint32_t transit = wrtc_us_to_ticks(arrival, 90000) - ts;
        if (i > 0)
        {
            int32_t d = (int32_t)(transit - transit_ant);
            if (d < 0) d = -d;
            j16 += (uint32_t)d - ((j16 + 8) >> 4);
            jf += ((double)d - jf) / 16.0;
        }
        transit_ant = transit;
        T_ASSERT(r, s.jitter16 == j16, "packet %d: J*16 = %u, the independent calculation gave %u", i, s.jitter16, j16);
        T_ASSERT(r, fabs((double)s.jitter16 / 16.0 - jf) < 1.0, "packet %d: integer %.2f x floating %.2f", i, (double)s.jitter16 / 16.0, jf);
    }
    if (verbose()) printf("  final jitter: %u (floating %.2f) in units of 1/90000 s\n", wrtc_stats_jitter(&s), jf);
}

/* ================================================================== sincronia pelo SR */

void test_stream_sync(TestResult* r)
{
    WrtcSync s;
    t_start(r);
    /* remetente com o relogio RTP 40 ppm adiantado em relacao ao NTP dele; ts dando a volta; um SR
     * por segundo; cada quadro de 33 ms reconstruido pelo historico ate ali */
    const double ppm = 40e-6;
    const int64_t t0 = (int64_t)3900000000 * 1000000;         /* us desde 1900 */
    const uint32_t ts0 = 0xFFFFFFFFu - 3u * 90000u;
    wrtc_sync_init(&s, 90000);
    int64_t pior = 0;
    int frames = 0;
    for (int seg = 0; seg < 60; seg++)
    {
        int64_t t_sr = t0 + (int64_t)seg * 1000000 + 137;
        uint32_t rtp = ts0 + (uint32_t)llround((double)(t_sr - t0) * 0.09 * (1 + ppm));
        T_ASSERT(r, wrtc_sync_sr(&s, wrtc_us_to_ntp(t_sr), rtp) == 1 || seg == 0, "SR %d recusado", seg);
        for (int f = 0; f < 30; f++)
        {
            int64_t cap = t_sr + (int64_t)f * 33333 + 5000;
            uint32_t ts = ts0 + (uint32_t)llround((double)(cap - t0) * 0.09 * (1 + ppm));
            int64_t est;
            T_ASSERT(r, wrtc_sync_instant(&s, ts, &est), "no instant");
            int64_t error = est > cap ? est - cap : cap - est;
            if (error > pior) pior = error;
            frames++;
        }
    }
    T_ASSERT(r, pior < 1000, "worst error %lld us in %d frames (limit 1 ms)", (long long)pior, frames);
    T_ASSERT(r, fabs(s.slope * 0.09 * (1 + ppm) - 1.0) < 2e-6, "the line did not find the drift: %.9f us/tick", s.slope);
    if (verbose()) printf("  sync: worst error %lld us in %d frames, drift found %.2f ppm\n", (long long)pior, frames,
                          (1.0 / (s.slope * 0.09) - 1.0) * 1e6);
    /* SR que volta no tempo: a fonte reiniciou; o historico recomeca */
    T_ASSERT(r, wrtc_sync_sr(&s, wrtc_us_to_ntp(t0), 12345) == 0 && s.restarts == 1 && s.n == 1, "restart not noticed");
    int64_t est;
    T_ASSERT(r, wrtc_sync_instant(&s, 12345 + 90000, &est) && est == t0 + 1000000, "after the restart: %lld", (long long)(est - t0));
    /* SRs colados (o da abertura e outro 30 ms depois, como na sessao direta), com o timestamp
     * truncado num relogio de 8 kHz (a reta pelos dois pontos sairia 0,33% inclinada): a
     * inclinacao fica a nominal ate os SRs cobrirem 500 ms, e o instante de quadros ate 300 ms
     * depois erra menos de 200 us (com a reta torta, cerca de 1 ms) */
    {
        WrtcSync g;
        wrtc_sync_init(&g, 8000);
        int64_t a = t0 + 10000, b = a + 30100;
        wrtc_sync_sr(&g, wrtc_us_to_ntp(a), 1000u + (uint32_t)((a - t0) * 8000 / 1000000));
        wrtc_sync_sr(&g, wrtc_us_to_ntp(b), 1000u + (uint32_t)((b - t0) * 8000 / 1000000));
        int64_t worst_g = 0;
        for (int k = 0; k < 10; k++)
        {
            int64_t cap = b + (int64_t)k * 30000, e2;
            wrtc_sync_instant(&g, 1000u + (uint32_t)((cap - t0) * 8000 / 1000000), &e2);
            int64_t d = e2 > cap ? e2 - cap : cap - e2;
            if (d > worst_g) worst_g = d;
        }
        T_ASSERT(r, worst_g < 200 && g.slope == 125.0, "SRs stuck together: worst error %lld us, slope %.3f us/tick (nominal 125)", (long long)worst_g, g.slope);
    }
    /* NTP <-> us */
    T_ASSERT(r, wrtc_ntp_to_us(wrtc_us_to_ntp(t0 + 123456)) == t0 + 123456, "NTP round trip");
}

void test_stream_lipsync(TestResult* r)
{
    /* audio (Opus 48 kHz, ~20 ms) e video (VP8 90 kHz, ~40 ms) do mesmo remetente, com SEQ e ts
     * sorteados e instantes de captura irregulares (nao caem em tique exato); cada fluxo chega com
     * atraso e variacao proprios. O instante pelo SR tem de bater com a captura de verdade (gravada
     * no envio), e a defasagem entre audio e video tambem. */
    enum { NA = 600, NV = 300 };
    static uint64_t cap_a[NA], cap_v[NV];
    static uint32_t ts_a[NA], ts_v[NV];
    static int64_t est_a[NA], est_v[NV];
    WrtcSenderConfig ea, ev;
    WrtcReceiverConfig ra, rv;
    t_start(r);
    memset(est_a, 0, sizeof est_a);
    memset(est_v, 0, sizeof est_v);
    memset(&ea, 0, sizeof ea);
    memset(&ev, 0, sizeof ev);
    ea.format = WRTC_FMT_OPUS; ea.ssrc = 0xA0D10; ea.pt = 111; ea.ntp_zero = NTP_ZERO; ea.history_packets = 1;
    ev.format = WRTC_FMT_VP8;  ev.ssrc = 0x71DE0; ev.pt = 96;  ev.ntp_zero = NTP_ZERO;
    memset(&ra, 0, sizeof ra);
    memset(&rv, 0, sizeof rv);
    ra.format = WRTC_FMT_OPUS; ra.ssrc = ea.ssrc; ra.pt = 111;
    rv.format = WRTC_FMT_VP8;  rv.ssrc = ev.ssrc; rv.pt = 96; rv.nack = 1;
    WrtcSender* a = wrtc_sender_create(&ea, 0);
    WrtcSender* v = wrtc_sender_create(&ev, 0);
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    WrtcReceiver* rca = wrtc_receiver_create(&ra);
    WrtcReceiver* rcv = wrtc_receiver_create(&rv);
    Sample* am = sample_read(WRTC_FMT_VP8);
    int ok = a && v && rit && rca && rcv && am, na = 0, nv = 0, frames = 0, pairs = 0;
    int64_t pior = 0, worst_av = 0;
    uint8_t opus[100], b[1600];
    memset(opus, 0x5A, sizeof opus);
    uint32_t silence = 77;
    uint64_t next_sr = 0;
    for (uint64_t t = 0; ok && t < 10 * SEG; t++)
    {
        /* captura: audio a cada 20 ms e video a cada 40 ms, cada um com um desvio proprio */
        if (na < NA && t == (uint64_t)na * 20000u + ((uint64_t)na * 104729u) % 700u)
        {
            cap_a[na] = t;
            ts_a[na] = wrtc_sender_ts(a, t);
            wrtc_sender_frame(a, rit, opus, sizeof opus, 0, t, t);
            na++;
        }
        if (nv < NV && t == (uint64_t)nv * 40000u + 3000u + ((uint64_t)nv * 7919u) % 1000u)
        {
            cap_v[nv] = t;
            ts_v[nv] = wrtc_sender_ts(v, t);
            wrtc_sender_frame(v, rit, am->q[nv % am->nq], am->tq[nv % am->nq], 0, t, t);
            nv++;
        }
        if (t >= next_sr)
        {
            /* o SR de cada fluxo, como o envio escreve, lido e entregue com o atraso daquele fluxo */
            for (int side = 0; side < 2; side++)
            {
                WrtcRtcpWriter w;
                WrtcRtcpReader l;
                WrtcRtcpPacket p;
                wrtc_rtcp_writer(&w, b, sizeof b);
                wrtc_sender_sr(side ? v : a, t, &w, NULL, 0);
                wrtc_rtcp_reader(&l, b, w.n);
                if (wrtc_rtcp_next(&l, &p) == 1 && p.type == WRTC_RTCP_SR) wrtc_receiver_sr(side ? rcv : rca, p.ntp, p.rtp_ts, t + (side ? 45000u : 30000u));
            }
            next_sr += SEG;
        }
        if (t % 1000 == 0 || t + 1 == 10 * SEG)
        {
            int m;
            while ((m = wrtc_pacer_next(rit, t, b, sizeof b, NULL)) > 0)
            {
                WrtcRtp x;
                wrtc_rtp_read(&x, b, (size_t)m);
                silence = silence * 1103515245u + 12345u;
                int audio = x.ssrc == ea.ssrc;
                wrtc_receiver_rtp(audio ? rca : rcv, b, (size_t)m, t + (audio ? 30000u : 45000u) + (silence >> 8) % 8000u);
            }
            WrtcFrame q;
            for (int side = 0; side < 2; side++)
                while (wrtc_receiver_frame(side ? rcv : rca, t, &q) == 1)
                {
                    int64_t est;
                    if (!wrtc_receiver_instant(side ? rcv : rca, q.ts, &est)) continue;
                    const uint32_t* ts = side ? ts_v : ts_a;
                    int n = side ? nv : na, k = 0;
                    while (k < n && ts[k] != q.ts) k++;
                    if (k == n) continue;
                    int64_t truth = wrtc_ntp_to_us(NTP_ZERO) + (int64_t)(side ? cap_v[k] : cap_a[k]);
                    int64_t e = est > truth ? est - truth : truth - est;
                    if (e > pior) pior = e;
                    if (side) est_v[k] = est;
                    else est_a[k] = est;
                    frames++;
                }
        }
    }
    /* a defasagem reconstruida entre cada quadro de video e o audio capturado mais perto dele */
    for (int i = 0; ok && i < nv; i++)
    {
        int j = (int)(cap_v[i] / 20000u);
        if (j >= na || !est_v[i] || !est_a[j]) continue;
        int64_t d = (est_v[i] - est_a[j]) - ((int64_t)cap_v[i] - (int64_t)cap_a[j]);
        if (d < 0) d = -d;
        if (d > worst_av) worst_av = d;
        pairs++;
    }
    wrtc_sender_destroy(a);
    wrtc_sender_destroy(v);
    wrtc_pacer_destroy(rit);
    wrtc_receiver_destroy(rca);
    wrtc_receiver_destroy(rcv);
    sample_free(am);
    T_ASSERT(r, ok, "criacao");
    T_ASSERT(r, frames > 700 && pairs > 200, "only %d frames with an instant and %d audio/video pairs", frames, pairs);
    T_ASSERT(r, pior < 1000 && worst_av < 1000, "instant error %lld us; audio x video offset error %lld us (limit 1 ms)", (long long)pior, (long long)worst_av);
    if (verbose()) printf("  lip sync: %d frames, worst error %lld us, worst A/V offset error %lld us in %d pairs\n", frames, (long long)pior, (long long)worst_av, pairs);
}

/* ================================================================== rede ruim */

static void body_network_bad(TestResult* r, WrtcFormat f, uint32_t seed, const char* name)
{
    SimConfig c = config_default(f, 20 * SEG);
    c.seed = seed;
    c.ida.loss_pm = c.run_loop.loss_pm = 50;                   /* 5% nos dois sentidos */
    c.ida.dup_pm = 30;
    c.ida.reorder_pm = 100;
    c.ida.reorder_us = 30000;
    c.ida.variation_us = c.run_loop.variation_us = 5000;
    c.ida.delay_us = c.run_loop.delay_us = 30000;
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulation (sample %s)", file_sample(f));
    run_sim(s);
    summary(s, name);
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    const WrtcSenderCounters* ec = wrtc_sender_counters(s->env);
    int deliveredCount = s->deliveredCount, sent = s->k;
    long long nacks = rc->nacks, resends = ec->resends, recovered = rc->recovered, plis = rc->plis;
    int hung = s->hung, out_of_window = s->outside_order, dif = s->different, conf = s->sync_checked;
    int64_t pior = s->worst_sync_us;
    char reason[256];
    strcpy(reason, s->reason);
    sim_destroy(s);
    T_ASSERT(r, !hung, "%s: the simulation stopped in time", name);
    T_ASSERT(r, out_of_window == 0 && dif == 0, "%s: %s", name, reason);
    T_ASSERT(r, deliveredCount * 100 >= sent * 95, "%s: only %d of %d frames", name, deliveredCount, sent);
    T_ASSERT(r, nacks > 0 && resends > 0 && recovered > 0, "%s: NACK %lld, retransmits %lld, recovered %lld", name, nacks, resends, recovered);
    T_ASSERT(r, plis <= 20 * 5, "%s: %lld PLI in 20 s (limit: one every 200 ms)", name, plis);
    T_ASSERT(r, conf > deliveredCount / 2 && pior < 1000, "%s: instant of %d frames, worst error %lld us", name, conf, (long long)pior);
}

void test_stream_network_bad(TestResult* r)
{
    char name[32];
    t_start(r);
    for (uint32_t seed = 1; seed <= 5; seed++)
    {
        snprintf(name, sizeof name, "VP8 semente %u", seed);
        body_network_bad(r, WRTC_FMT_VP8, seed, name);
        if (!r->ok) return;
    }
}

void test_stream_network_bad_h264(TestResult* r)
{
    t_start(r);
    body_network_bad(r, WRTC_FMT_H264, 7, "H.264 semente 7");
}

/* ================================================================== NACK deterministico */

typedef struct Target
{
    int      frame, posicao;           /* o pacote 'posicao' (0 = primeiro) do quadro */
    int      seen_list, has;
    uint16_t seq;
    int      discard_copies;          /* quantas transmissoes do alvo cair (original + reenvios) */
    int      droppedCount, always;
    uint8_t  payload[1600];
    size_t   n_payload;
    /* observado */
    int      nacks, rtx_ok, rtx_bad, firs, plis, fir_seq[8];
    uint64_t t_nack[16];
    int      seqs_odd;
} Target;

static int drop_target(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Target* a = (Target*)s->data;
    WrtcRtp x;
    if (run_loop || !sim_read_rtp(p, n, &x) || s->k <= a->frame) return 0;
    if (x.ssrc == SSRC_V && !a->has && x.ts == s->ts_k[a->frame] && a->seen_list++ == a->posicao)
    {
        a->has = 1;
        a->seq = x.seq;
        memcpy(a->payload, x.payload, x.n_payload);
        a->n_payload = x.n_payload;
    }
    if (!a->has) return 0;
    int e_target = (x.ssrc == SSRC_V && x.seq == a->seq)
              || (x.ssrc == SSRC_RTX && x.n_payload >= 2 && ((x.payload[0] << 8) | x.payload[1]) == a->seq);
    if (e_target && (a->always || a->droppedCount < a->discard_copies)) { a->droppedCount++; return 1; }
    return 0;
}

static void watches_target(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Target* a = (Target*)s->data;
    if (run_loop)
    {
        WrtcRtcpReader l;
        WrtcRtcpPacket pk;
        wrtc_rtcp_reader(&l, p, n);
        while (wrtc_rtcp_next(&l, &pk) == 1)
        {
            if (pk.type == WRTC_RTCP_RTPFB && pk.fmt == 1)
            {
                uint16_t seqs[64];
                int k = wrtc_rtcp_nack(&pk, seqs, 64);
                for (int i = 0; i < k; i++) if (!a->has || seqs[i] != a->seq) a->seqs_odd++;
                if (a->nacks < 16) a->t_nack[a->nacks] = s->now;
                a->nacks++;
            }
            if (pk.type == WRTC_RTCP_PSFB && pk.fmt == 1) a->plis++;
            if (pk.type == WRTC_RTCP_PSFB && pk.fmt == 4)
            {
                WrtcRtcpFir f[2];
                if (wrtc_rtcp_fir(&pk, f, 2) == 1 && a->firs < 8) a->fir_seq[a->firs] = f[0].seq;
                a->firs++;
            }
        }
        return;
    }
    WrtcRtp x;
    if (!sim_read_rtp(p, n, &x) || x.ssrc != SSRC_RTX || !a->has) return;
    /* RFC 4588: PT e SSRC do RTX, mesmo ts, OSN + carga original */
    if (x.pt == PT_RTX && x.ts == s->ts_k[a->frame] && x.n_payload == a->n_payload + 2 && ((x.payload[0] << 8) | x.payload[1]) == a->seq
        && memcmp(x.payload + 2, a->payload, a->n_payload) == 0 && wrtc_rtp_ext(&x, 1) != NULL) a->rtx_ok++;
    else a->rtx_bad++;
}

static void body_nack(TestResult* r, int rtx)
{
    SimConfig c = config_default(WRTC_FMT_VP8, 3 * SEG);
    c.rtx = rtx;
    c.wait_reorder_ms = 5;
    Target a;
    memset(&a, 0, sizeof a);
    a.frame = 45;                                            /* depois do primeiro RR: RTT ja medido */
    a.posicao = 1;
    a.discard_copies = 2;                                   /* o original e o primeiro reenvio */
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->drop = drop_target;
    s->watches = watches_target;
    s->data = &a;
    run_sim(s);
    summary(s, rtx ? "NACK with RTX" : "NACK without RTX");
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    const WrtcSenderCounters* ec = wrtc_sender_counters(s->env);
    uint32_t rtt = wrtc_sender_rtt_us(s->env);
    int deliveredCount = s->deliveredCount, sent = s->k, hung = s->hung;
    long long rec = rc->recovered, des = rc->given_up, nk = rc->nacks, resent = ec->resends;
    sim_destroy(s);
    T_ASSERT(r, !hung && a.has, "the target did not show up");
    T_ASSERT(r, a.nacks == 2 && nk == 2 && a.seqs_odd == 0, "%d NACK (%lld seqs), %d unexpected seqs (expected 2 NACK only for %u)", a.nacks, nk, a.seqs_odd, a.seq);
    T_ASSERT(r, rtt >= 79000 && rtt <= 81000, "measured RTT %u us (expected 80 ms)", rtt);
    uint64_t interval = a.t_nack[1] - a.t_nack[0];
    T_ASSERT(r, interval >= rtt + rtt / 4 && interval < rtt + rtt / 4 + 20000, "the NACK was repeated in %llu us (RTT %u, expected 1.25 RTT)", (unsigned long long)interval, rtt);
    T_ASSERT(r, resent == 2 && rec == 1 && des == 0, "retransmits %lld, recovered %lld, given up %lld", resent, rec, des);
    if (rtx) T_ASSERT(r, a.rtx_ok == 2 && a.rtx_bad == 0, "RTX: %d correct, %d wrong", a.rtx_ok, a.rtx_bad);
    else T_ASSERT(r, a.rtx_ok == 0 && a.rtx_bad == 0, "RTX went out without being negotiated");
    T_ASSERT(r, deliveredCount == sent, "%d of %d frames", deliveredCount, sent);
}

void test_stream_nack(TestResult* r) { t_start(r); body_nack(r, 1); }
void test_stream_nack_without_rtx(TestResult* r) { t_start(r); body_nack(r, 0); }

void test_stream_reordering(TestResult* r)
{
    t_start(r);
    for (int wait_obj = 0; wait_obj < 2; wait_obj++)
    {
        SimConfig c = config_default(WRTC_FMT_VP8, 5 * SEG);
        c.seed = 3;
        c.ida.reorder_pm = 300;                               /* 30% atrasados ate 10 ms */
        c.ida.reorder_us = 10000;
        c.wait_reorder_ms = wait_obj ? 20 : 0;
        Sim* s = sim_create(&c);
        T_ASSERT(r, s != NULL, "simulacao");
        run_sim(s);
        summary(s, wait_obj ? "reordering, 20 ms wait" : "reordering, without wait");
        const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
        long long nacks = rc->nacks, repeated = rc->repeated + rc->late_count, resends = wrtc_sender_counters(s->env)->resends;
        int deliveredCount = s->deliveredCount, sent = s->k, out_of_window = s->outside_order, dif = s->different;
        sim_destroy(s);
        T_ASSERT(r, out_of_window == 0 && dif == 0 && deliveredCount == sent, "wait %d: %d of %d frames", wait_obj, deliveredCount, sent);
        if (wait_obj) T_ASSERT(r, nacks == 0, "with a 20 ms wait there were %lld spurious NACKs", nacks);
        else T_ASSERT(r, nacks > 0 && resends > 0 && repeated > 0, "without wait expected spurious NACK (%lld), resend (%lld) and repeated arrival (%lld)", nacks, resends, repeated);
    }
}

static void body_give_up(TestResult* r, int fir)
{
    SimConfig c = config_default(WRTC_FMT_VP8, 3 * SEG);
    c.pli = !fir;
    c.fir = fir;
    Target a;
    memset(&a, 0, sizeof a);
    a.frame = 40;
    a.posicao = 0;
    a.always = 1;                                             /* nem o original nem os reenvios chegam */
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->drop = drop_target;
    s->watches = watches_target;
    s->data = &a;
    run_sim(s);
    summary(s, fir ? "desiste (FIR)" : "desiste (PLI)");
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    long long des = rc->given_up, nacks = rc->nacks;
    int sent = s->k, hung = s->hung, out_of_window = s->outside_order, dif = s->different, k_key = -1, gap = 0, after = 0;
    for (int k = 41; k < s->k; k++)
    {
        if (!s->entregue_k[k] && k_key < 0) gap++;
        if (s->entregue_k[k] && k_key < 0) k_key = k;
        if (k_key >= 0 && s->entregue_k[k]) after++;
    }
    int sample_key = k_key >= 0 ? s->sample_k[k_key] : -1, entregue40 = s->entregue_k[40];
    long long firs_env = wrtc_sender_counters(s->env)->firs, plis_env = wrtc_sender_counters(s->env)->plis;
    sim_destroy(s);
    T_ASSERT(r, !hung && out_of_window == 0 && dif == 0, "order or content");
    T_ASSERT(r, !entregue40 && des == 1 && nacks >= 1, "frame 40 came out, or give-ups %lld, NACK %lld", des, nacks);
    T_ASSERT(r, k_key > 40 && (sample_key == 0 || sample_key == 15), "after the loss, the first delivered (%d) is not a keyframe (sample %d)", k_key, sample_key);
    T_ASSERT(r, gap <= 30, "%d frames not delivered until the keyframe (the request took long)", gap);
    T_ASSERT(r, after == sent - k_key, "after the keyframe frames were missing (%d of %d)", after, sent - k_key);
    if (fir)
    {
        T_ASSERT(r, a.firs >= 1 && a.firs <= 3 && a.plis == 0 && firs_env == a.firs, "FIR: %d sent, %d PLI, %lld served", a.firs, a.plis, firs_env);
        for (int i = 1; i < a.firs && i < 8; i++) T_ASSERT(r, a.fir_seq[i] == (uint8_t)(a.fir_seq[0] + i), "the FIR number did not go up per request");
    }
    else T_ASSERT(r, a.plis >= 1 && a.plis <= 3 && plis_env == a.plis, "PLI: %d sent, %lld served", a.plis, plis_env);
}

void test_stream_give_up_pli(TestResult* r) { t_start(r); body_give_up(r, 0); }
void test_stream_give_up_fir(TestResult* r) { t_start(r); body_give_up(r, 1); }

void test_stream_nack_limited(TestResult* r)
{
    /* o pacote nunca chega e a espera e longa (3 s): o NACK para nas 10 tentativas, a 1,25 RTT */
    t_start(r);
    SimConfig c = config_default(WRTC_FMT_VP8, 5 * SEG);
    c.wait_max_ms = 3000;
    Target a;
    memset(&a, 0, sizeof a);
    a.frame = 40;
    a.always = 1;
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->drop = drop_target;
    s->watches = watches_target;
    s->data = &a;
    run_sim(s);
    summary(s, "NACK limited");
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    long long nacks = rc->nacks, des = rc->given_up;
    uint32_t rtt = wrtc_sender_rtt_us(s->env);
    int hung = s->hung, end_ok = s->entregue_k[s->k - 1];
    sim_destroy(s);
    T_ASSERT(r, !hung && a.has, "the target did not show up");
    T_ASSERT(r, nacks == WRTC_NACK_MAX_ATTEMPTS && a.nacks == WRTC_NACK_MAX_ATTEMPTS, "%lld SEQs in %d NACK (expected %d)", nacks, a.nacks, WRTC_NACK_MAX_ATTEMPTS);
    for (int i = 1; i < 16 && i < a.nacks; i++)
    {
        uint64_t d = a.t_nack[i] - a.t_nack[i - 1];
        T_ASSERT(r, d >= rtt + rtt / 4 && d < rtt + rtt / 4 + 2000, "NACK %d repeated in %llu us (RTT %u)", i, (unsigned long long)d, rtt);
    }
    T_ASSERT(r, des == 1 && end_ok, "give-ups %lld; the stream came back %d", des, end_ok);
}

/* Pacotes de um envio sem ritmo, para entregar na ordem que o teste quiser. */
static int collects_packets(WrtcPacer* rit, uint8_t pac[][1600], size_t* tam, int max)
{
    int k = 0, m;
    while (k < max && (m = wrtc_pacer_next(rit, 0, pac[k], 1600, NULL)) > 0) tam[k++] = (size_t)m;
    return k;
}

static size_t nal_synthetic(uint8_t* b, size_t o, uint8_t h, size_t total)
{
    b[o] = 0; b[o + 1] = 0; b[o + 2] = 0; b[o + 3] = 1;
    o += 4;
    b[o] = h;
    for (size_t i = 1; i < total; i++) b[o + i] = (uint8_t)(0x11 + i * 7);
    b[o + total - 1] = 0x80;
    return o + total;
}

void test_stream_comeco(TestResult* r)
{
    static uint8_t pac[256][1600], q[8192];
    static size_t tam[256];
    char reason[200] = "";
    WrtcFrame s;
    t_start(r);
    WrtcSenderConfig ec;
    WrtcReceiverConfig rc;
    memset(&ec, 0, sizeof ec);
    memset(&rc, 0, sizeof rc);
    ec.ssrc = rc.ssrc = SSRC_V;
    ec.pt = rc.pt = PT_V;
    ec.seq_ts_fixed = 1;
    ec.seq_initial = 200;
    ec.ntp_zero = NTP_ZERO;
    rc.local_ssrc = SSRC_RX;
    rc.nack = rc.pli = 1;
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    Sample* v8 = sample_read(WRTC_FMT_VP8);
    Sample* h4 = sample_read(WRTC_FMT_H264);
    int error = (!rit || !v8 || !h4) ? 1 : 0;

    /* (a) VP8: o 2o pacote do fluxo chega antes do 1o; a janela recua e o quadro-chave sai inteiro */
    ec.format = rc.format = WRTC_FMT_VP8;
    WrtcSender* e = error ? NULL : wrtc_sender_create(&ec, 0);
    WrtcReceiver* rec = error ? NULL : wrtc_receiver_create(&rc);
    if (!error && (!e || !rec)) error = 2;
    if (!error)
    {
        wrtc_sender_frame(e, rit, v8->q[0], v8->tq[0], 0, 0, 0);
        int k = collects_packets(rit, pac, tam, 256), left = 0;
        wrtc_receiver_rtp(rec, pac[1], tam[1], 1000);
        wrtc_receiver_rtp(rec, pac[0], tam[0], 2000);
        for (int j = 2; j < k; j++) wrtc_receiver_rtp(rec, pac[j], tam[j], 3000);
        while (wrtc_receiver_frame(rec, 4000, &s) == 1) left += same_frame(WRTC_FMT_VP8, v8->q[0], v8->tq[0], s.data, s.n, reason, sizeof reason);
        if (k < 3 || left != 1 || wrtc_receiver_counters(rec)->late_count != 0) error = 3;
    }
    wrtc_sender_destroy(e);
    wrtc_receiver_destroy(rec);
    e = NULL;
    rec = NULL;

    /* (b) H.264: o 1o pacote do fluxo (AUD, SPS, PPS e SEI) se perdeu antes de tudo: o quadro-chave
     * comeca por uma fatia, sem prova de inicio; nao sai, e o pedido de quadro-chave vai. Com ele, sai. */
    ec.format = rc.format = WRTC_FMT_H264;
    ec.payload_max = 300;
    for (int with = 0; !error && with < 2; with++)
    {
        e = wrtc_sender_create(&ec, 0);
        rec = wrtc_receiver_create(&rc);
        if (!e || !rec) { error = 4; break; }
        wrtc_sender_frame(e, rit, h4->q[0], h4->tq[0], 0, 0, 0);
        int k = collects_packets(rit, pac, tam, 256), left = 0;
        for (int j = with ? 0 : 1; j < k; j++) wrtc_receiver_rtp(rec, pac[j], tam[j], 1000);
        while (wrtc_receiver_frame(rec, 2000, &s) == 1) left += same_frame(WRTC_FMT_H264, h4->q[0], h4->tq[0], s.data, s.n, reason, sizeof reason);
        uint8_t fb[1500];
        WrtcRtcpWriter w;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        int pli = wrtc_receiver_rtcp(rec, 2000, &w) == 1 && wrtc_receiver_counters(rec)->plis == 1;
        if (k < 4 || left != with || pli == with) error = 5 + with;
        wrtc_sender_destroy(e);
        wrtc_receiver_destroy(rec);
        e = NULL;
        rec = NULL;
    }

    /* (c) H.264 sintetico: o quadro A (IDR em FU-A) chega sem o marcador no ultimo pacote; o B (IDR
     * numa NAL so) vem logo depois, com outro timestamp: o comeco do B e certo pela troca de ts sem
     * lacuna. A nao sai (sem fim); B sai. */
    ec.payload_max = 1100;
    if (!error)
    {
        e = wrtc_sender_create(&ec, 0);
        rec = wrtc_receiver_create(&rc);
        if (!e || !rec) error = 7;
    }
    if (!error)
    {
        size_t na = nal_synthetic(q, 0, 0x65, 3001);
        wrtc_sender_frame(e, rit, q, na, 0, 0, 0);
        int ka = collects_packets(rit, pac, tam, 256);
        pac[ka - 1][1] &= 0x7F;                               /* tira o marcador do ultimo pacote de A */
        size_t nb = nal_synthetic(q, 0, 0x65, 100);
        wrtc_sender_frame(e, rit, q, nb, 0, 33333, 33333);
        int kb = collects_packets(rit, pac + ka, tam + ka, 256 - ka);
        int left_b = 0, leftCount = 0;
        for (int j = 0; j < ka + kb; j++) wrtc_receiver_rtp(rec, pac[j], tam[j], 1000);
        while (wrtc_receiver_frame(rec, 2000, &s) == 1) { leftCount++; left_b += s.n == 104 && s.key; }
        if (ka != 3 || kb != 1 || leftCount != 1 || left_b != 1) error = 8;
    }
    wrtc_sender_destroy(e);
    wrtc_receiver_destroy(rec);
    wrtc_pacer_destroy(rit);
    sample_free(v8);
    sample_free(h4);
    T_ASSERT(r, !error, "step %d %s", error, reason);
}

/* O codificador ignora os pedidos e a fonte so tem quadros comuns depois do primeiro: a recepcao
 * fica esperando o quadro-chave e repete o pedido, no maximo um a cada 200 ms. */
typedef struct Requests { Target a; int n; uint64_t t[64]; int seq[64]; } Requests;

static void watches_requests(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Requests* x = (Requests*)s->data;
    WrtcRtcpReader l;
    WrtcRtcpPacket pk;
    if (!run_loop) return;
    wrtc_rtcp_reader(&l, p, n);
    while (wrtc_rtcp_next(&l, &pk) == 1)
    {
        if (pk.type != WRTC_RTCP_PSFB || (pk.fmt != 1 && pk.fmt != 4) || x->n >= 64) continue;
        WrtcRtcpFir f[2];
        x->seq[x->n] = pk.fmt == 4 && wrtc_rtcp_fir(&pk, f, 2) == 1 ? f[0].seq : -1;
        x->t[x->n++] = s->now;
    }
}

static void body_request_limited(TestResult* r, int fir)
{
    SimConfig c = config_default(WRTC_FMT_VP8, 4 * SEG);
    c.nack = 0;                                               /* o perdido fica perdido */
    c.pli = !fir;
    c.fir = fir;
    Requests x;
    memset(&x, 0, sizeof x);
    x.a.frame = 30;
    x.a.always = 1;
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->ignore_key = 1;
    s->only_common = 1;
    s->drop = drop_target;
    s->watches = watches_requests;
    s->data = &x;
    run_sim(s);
    summary(s, fir ? "limited request (FIR)" : "limited request (PLI)");
    long long served = fir ? wrtc_sender_counters(s->env)->firs : wrtc_sender_counters(s->env)->plis;
    int deliveredCount = s->deliveredCount, hung = s->hung;
    sim_destroy(s);
    T_ASSERT(r, !hung && x.a.has && deliveredCount <= 31, "target %d, %d frames delivered", x.a.has, deliveredCount);
    /* da perda (1 s) ate o fim dos quadros (4 s): uns 14 pedidos */
    T_ASSERT(r, x.n >= 10 && x.n <= 16, "%d keyframe requests in ~3 s waiting (expected ~14, one every 200 ms)", x.n);
    for (int i = 1; i < x.n; i++)
    {
        uint64_t d = x.t[i] - x.t[i - 1];
        T_ASSERT(r, d >= 200 * MS && d <= 240 * MS, "request %d after %llu us (minimum 200 ms)", i, (unsigned long long)d);
        if (fir) T_ASSERT(r, x.seq[i] == (uint8_t)(x.seq[i - 1] + 1), "FIR %d with number %d after %d (one number per request)", i, x.seq[i], x.seq[i - 1]);
    }
    T_ASSERT(r, served == x.n, "the sender counted %lld of %d requests", served, x.n);
}

void test_stream_request_pli(TestResult* r) { t_start(r); body_request_limited(r, 0); }
void test_stream_request_fir(TestResult* r) { t_start(r); body_request_limited(r, 1); }

typedef struct Burst { int start_q, nblocks, droppedCount, has; uint16_t first; int nacks_large; } Burst;

static int drop_burst(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Burst* j = (Burst*)s->data;
    WrtcRtp x;
    if (run_loop || !sim_read_rtp(p, n, &x) || x.ssrc != SSRC_V || s->k <= j->start_q) return 0;
    if (!j->has && x.ts == s->ts_k[j->start_q]) { j->has = 1; j->first = x.seq; }
    if (j->has && (uint16_t)(x.seq - j->first) < (uint16_t)j->nblocks) { j->droppedCount++; return 1; }
    return 0;
}

void test_stream_loss_big(TestResult* r)
{
    t_start(r);
    SimConfig c = config_default(WRTC_FMT_VP8, 6 * SEG);
    c.payload_max = 200;                                        /* ~10 pacotes por quadro */
    Burst j;
    memset(&j, 0, sizeof j);
    j.start_q = 30;
    j.nblocks = 700;                                          /* mais que meia janela (1024) */
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->drop = drop_burst;
    s->data = &j;
    run_sim(s);
    summary(s, "heavy loss");
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    long long large = rc->requests_large, nacks = rc->nacks, plis = rc->plis;
    int hung = s->hung, out_of_window = s->outside_order, dif = s->different, ultimos = 0, k = s->k;
    for (int i = k - 30; i < k; i++) ultimos += s->entregue_k[i];
    sim_destroy(s);
    T_ASSERT(r, !hung && out_of_window == 0 && dif == 0, "order or content");
    T_ASSERT(r, j.droppedCount == 700, "the burst dropped %d", j.droppedCount);
    T_ASSERT(r, large == 1 && plis >= 1, "large request %lld, PLI %lld", large, plis);
    T_ASSERT(r, nacks < 50, "%lld SEQs requested by NACK on a loss not worth asking", nacks);
    T_ASSERT(r, ultimos == 30, "the stream did not come back: %d of the last 30 frames", ultimos);
}

/* ================================================================== relatorio e RTT */

typedef struct Rel { int rrs; WrtcRtcpBlock b[16]; uint64_t t[16]; uint32_t lsr[16]; int droppedCount; uint32_t lsr_expected; } Rel;

static int drop_three(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Rel* e = (Rel*)s->data;
    WrtcRtp x;
    if (run_loop || !sim_read_rtp(p, n, &x) || x.ssrc != SSRC_V) return 0;
    for (int q = 5; q <= 7; q++)
        if (s->k > q && x.ts == s->ts_k[q] && x.marker) { e->droppedCount++; return 1; }   /* o ultimo pacote dos quadros 5, 6 e 7 */
    return 0;
}

static void watches_rr(Sim* s, int run_loop, const uint8_t* p, size_t n)
{
    Rel* e = (Rel*)s->data;
    WrtcRtcpReader l;
    WrtcRtcpPacket pk;
    wrtc_rtcp_reader(&l, p, n);
    if (!wrtc_rtp_e_rtcp(p, n)) return;
    while (wrtc_rtcp_next(&l, &pk) == 1)
    {
        if (!run_loop && pk.type == WRTC_RTCP_SR) e->lsr_expected = (uint32_t)(pk.ntp >> 16);
        if (run_loop && pk.type == WRTC_RTCP_RR && pk.n_blocks == 1 && e->rrs < 16) { e->b[e->rrs] = pk.blocks[0]; e->t[e->rrs] = s->now; e->lsr[e->rrs] = e->lsr_expected; e->rrs++; }
    }
}

void test_stream_report(TestResult* r)
{
    t_start(r);
    SimConfig c = config_default(WRTC_FMT_VP8, 3 * SEG);
    c.nack = 0;                                               /* o perdido fica perdido */
    c.unpaced = 1;                                          /* o quadro sai e chega junto */
    c.seq0 = 65500;
    Rel e;
    memset(&e, 0, sizeof e);
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    s->drop = drop_three;
    s->watches = watches_rr;
    s->data = &e;
    run_sim(s);
    summary(s, "report");
    uint32_t rtt = wrtc_sender_rtt_us(s->env), largest = wrtc_stats_largest(wrtc_receiver_statistic(s->rec));
    uint16_t seq_end = wrtc_sender_seq(s->env);
    sim_destroy(s);
    T_ASSERT(r, e.droppedCount == 3 && e.rrs >= 8, "%d dropped, %d RR", e.droppedCount, e.rrs);
    /* 1o RR (500 ms): os 3 perdidos dentro do intervalo; fracao = 3 * 256 / esperados */
    uint32_t expected_count = e.b[0].largest_seq - 65500u + 1;
    T_ASSERT(r, e.b[0].lost_count == 3 && e.b[0].fraction == (uint8_t)(3 * 256 / expected_count) && e.b[0].ssrc == SSRC_V,
             "1st RR: lost %d, fraction %u (expected %u of %u)", e.b[0].lost_count, e.b[0].fraction, 3 * 256 / expected_count, expected_count);
    for (int i = 1; i < e.rrs; i++)
        T_ASSERT(r, e.b[i].lost_count == 3 && e.b[i].fraction == 0 && e.b[i].largest_seq >= e.b[i - 1].largest_seq && e.b[i].jitter <= 1,
                 "RR %d: lost %d, fraction %u, jitter %u", i, e.b[i].lost_count, e.b[i].fraction, e.b[i].jitter);
    T_ASSERT(r, largest == 65536u + (uint16_t)(seq_end - 1), "extended SEQ %u, the last one sent %u", largest, (unsigned)(uint16_t)(seq_end - 1));
    /* LSR do ultimo SR (em 2 s, chegou em 2,04 s); o RR de 2,5 s tem DLSR de 460 ms */
    int i25 = -1;
    for (int i = 0; i < e.rrs; i++) if (e.t[i] == 2500 * MS) i25 = i;
    T_ASSERT(r, i25 >= 0 && e.b[i25].lsr == e.lsr[i25] && e.b[i25].dlsr == (uint32_t)(460000ull * 65536 / 1000000), "LSR %08x (expected %08x), DLSR %u",
             i25 >= 0 ? e.b[i25].lsr : 0, i25 >= 0 ? e.lsr[i25] : 0, i25 >= 0 ? e.b[i25].dlsr : 0);
    T_ASSERT(r, rtt >= 79900 && rtt <= 80100, "RTT %u us (expected 80 ms)", rtt);
}

/* ================================================================== ritmo e historico */

void test_stream_pacer(TestResult* r)
{
    uint8_t p[1200], b[1600];
    int cls = -1;
    t_start(r);
    WrtcPacerConfig c;
    memset(&c, 0, sizeof c);
    c.rate_bps = 1000000;                                     /* 2,5 Mbps no balde */
    WrtcPacer* rit = wrtc_pacer_create(&c);
    T_ASSERT(r, rit != NULL, "ritmo");
    memset(p, 0x33, sizeof p);
    for (int i = 0; i < 50; i++) { p[0] = (uint8_t)i; wrtc_pacer_put(rit, p, 1000, WRTC_PACER_VIDEO, 0); }
    uint64_t t = 0, last = 0;
    int leftCount = 0, error = 0, order_ok = 1;
    while (leftCount < 50 && t < SEG && !error)
    {
        int n = wrtc_pacer_next(rit, t, b, sizeof b, &cls);
        if (n > 0)
        {
            if (b[0] != (uint8_t)leftCount) order_ok = 0;
            leftCount++;
            last = t;
            /* no meio, chega audio (sai na hora) e um reenvio (antes do video que esperava) */
            if (leftCount == 10)
            {
                p[0] = 0xA0; wrtc_pacer_put(rit, p, 100, WRTC_PACER_AUDIO, t);
                p[0] = 0xB0; wrtc_pacer_put(rit, p, 1000, WRTC_PACER_RETRANSMISSION, t);
                if (wrtc_pacer_deadline(rit, t) != t) error = 1;
                if (wrtc_pacer_next(rit, t, b, sizeof b, &cls) != 100 || cls != WRTC_PACER_AUDIO) error = 2;
                uint64_t pz = wrtc_pacer_deadline(rit, t);
                if (pz <= t) error = 3;
                if (wrtc_pacer_next(rit, pz, b, sizeof b, &cls) != 1000 || cls != WRTC_PACER_RETRANSMISSION || b[0] != 0xB0) error = 4;
                t = pz;
            }
            continue;
        }
        uint64_t pz = wrtc_pacer_deadline(rit, t);
        if (pz == UINT64_MAX || pz <= t) { error = 5; break; }
        t = pz;
    }
    /* 50 x 1000 + 100 + 1000 bytes a 2,5 Mbps: a ultima sai em ~(51100 - 1000) * 8 / 2,5e6 = 160 ms */
    double expected = (51100.0 - 1000.0) * 8e6 / 2.5e6;
    T_ASSERT(r, !error && leftCount == 50 && order_ok, "step %d, %d out, order %d", error, leftCount, order_ok);
    T_ASSERT(r, fabs((double)last - expected) < expected * 0.02, "the last one went out at %llu us (expected %.0f)", (unsigned long long)last, expected);
    /* fila que levaria 32 s (1 MB a 250 kbps) acelera para sair em ~2 s */
    wrtc_pacer_rate(rit, 100000);
    for (int i = 0; i < 1000; i++) wrtc_pacer_put(rit, p, 1000, WRTC_PACER_VIDEO, t);
    uint64_t start = t;
    for (int i = 0; i < 1000 && !error; )
    {
        int n = wrtc_pacer_next(rit, t, b, sizeof b, &cls);
        if (n > 0) { i++; continue; }
        t = wrtc_pacer_deadline(rit, t);
        if (t == UINT64_MAX) error = 6;
    }
    const WrtcPacerCounters* ct = wrtc_pacer_counters(rit);
    uint64_t took = t - start, largest = ct->largest_wait_us;
    long long accel = ct->accelerations;
    /* sem ritmo: sai na hora; fila cheia descarta */
    wrtc_pacer_rate(rit, 0);
    wrtc_pacer_put(rit, p, 500, WRTC_PACER_PROBE, t);
    int unpaced = wrtc_pacer_deadline(rit, t) == t && wrtc_pacer_next(rit, t, b, sizeof b, &cls) == 500 && cls == WRTC_PACER_PROBE;
    wrtc_pacer_destroy(rit);
    c.max_packets = 4;
    rit = wrtc_pacer_create(&c);
    int full = 0;
    for (int i = 0; i < 6; i++) full += wrtc_pacer_put(rit, p, 100, WRTC_PACER_VIDEO, 0) == WRTC_ERROR_SUPPORT;
    wrtc_pacer_destroy(rit);
    T_ASSERT(r, !error && took < 2200 * MS && took > 1500 * MS && accel > 0 && largest <= 2100 * MS, "1 MB queue: took %llu us, longest wait %llu us, %lld accelerations",
             (unsigned long long)took, (unsigned long long)largest, accel);
    T_ASSERT(r, unpaced && full == 2, "without pacer %d, discarded with a full queue %d", unpaced, full);
}

void test_stream_history(TestResult* r)
{
    uint8_t b[1600];
    t_start(r);
    WrtcSenderConfig ec;
    memset(&ec, 0, sizeof ec);
    ec.format = WRTC_FMT_VP8;
    ec.ssrc = SSRC_V;
    ec.pt = PT_V;
    ec.ssrc_rtx = SSRC_RTX;
    ec.pt_rtx = PT_RTX;
    ec.history_packets = 64;
    ec.ext_mid = 3;
    strcpy(ec.mid, "video");
    ec.seq_ts_fixed = 1;
    ec.seq_initial = 100;
    ec.ntp_zero = NTP_ZERO;
    WrtcSender* e = wrtc_sender_create(&ec, 0);
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    Sample* a = sample_read(WRTC_FMT_VP8);
    int ok = e && rit && a, error = 0;
    static uint8_t sent[80][1600];
    static size_t tam[80];
    int n_env = 0;
    /* 3 quadros: o primeiro (7873 bytes) em 8 pacotes */
    for (int k = 0; ok && k < 3; k++) wrtc_sender_frame(e, rit, a->q[k], a->tq[k], 0, (uint64_t)k * 33333, (uint64_t)k * 33333);
    int m;
    while (ok && (m = wrtc_pacer_next(rit, 100000, b, sizeof b, NULL)) > 0 && n_env < 80) { memcpy(sent[n_env], b, (size_t)m); tam[n_env++] = (size_t)m; }
    uint16_t requests[3] = { 101, 103, 999 };
    if (ok && wrtc_sender_nack(e, rit, requests, 3, 200000) != 2) error = 1;
    /* os RTX: PT/SSRC do RTX, SEQ proprio subindo, ts e marcador e mid iguais, OSN + carga */
    for (int i = 0; ok && !error && i < 2; i++)
    {
        WrtcRtp x, o;
        m = wrtc_pacer_next(rit, 200000, b, sizeof b, NULL);
        int j = requests[i] - 100;
        if (m <= 0 || wrtc_rtp_read(&x, b, (size_t)m) != WRTC_OK || wrtc_rtp_read(&o, sent[j], tam[j]) != WRTC_OK) { error = 2; break; }
        const WrtcRtpExt* mid = wrtc_rtp_ext(&x, 3);
        static uint16_t seq_rtx0;
        if (i == 0) seq_rtx0 = x.seq;
        if (x.pt != PT_RTX || x.ssrc != SSRC_RTX || x.ts != o.ts || x.marker != o.marker || x.seq != (uint16_t)(seq_rtx0 + i)) error = 3;
        else if (!mid || mid->n != 5 || memcmp(mid->data, "video", 5) != 0) error = 4;
        else if (x.n_payload != o.n_payload + 2 || ((x.payload[0] << 8) | x.payload[1]) != requests[i] || memcmp(x.payload + 2, o.payload, o.n_payload) != 0) error = 5;
    }
    /* com RTT de 80 ms: o mesmo pedido antes do RTT e negado, depois volta a sair */
    WrtcRtcpBlock bl;
    memset(&bl, 0, sizeof bl);
    bl.ssrc = SSRC_V;
    bl.lsr = (uint32_t)(wrtc_sender_ntp(e, 300000) >> 16);
    bl.dlsr = 0;
    if (ok && !error)
    {
        wrtc_sender_rr(e, &bl, 380000);
        if (wrtc_sender_rtt_us(e) < 79000 || wrtc_sender_rtt_us(e) > 81000) error = 6;
        else if (wrtc_sender_nack(e, rit, requests, 1, 250000) != 0) error = 7;     /* reenviado em 200 ms */
        else if (wrtc_sender_nack(e, rit, requests, 1, 290000) != 1) error = 8;
    }
    /* velho demais (mais de 1 s) e sobrescrito no historico de 64 */
    if (ok && !error)
    {
        while (wrtc_pacer_next(rit, 300000, b, sizeof b, NULL) > 0) {}
        if (wrtc_sender_nack(e, rit, requests + 1, 1, 1200000) != 0) error = 9;
        for (int k = 3; k < 30; k++) wrtc_sender_frame(e, rit, a->q[k], a->tq[k], 0, 1200000, 1200000);
        uint16_t fresh = (uint16_t)(wrtc_sender_seq(e) - 1);
        if (wrtc_sender_nack(e, rit, &fresh, 1, 1200000) != 1 || wrtc_sender_nack(e, rit, requests + 1, 1, 1200000) != 0) error = 10;
    }
    /* corte de reenvio (pedido de quadro-chave, 6.8): o que saiu antes do corte nao e reenviado
     * (o outro lado vai esperar o quadro-chave); o que saiu depois, sim */
    if (ok && !error)
    {
        while (wrtc_pacer_next(rit, 1300000, b, sizeof b, NULL) > 0) {}
        uint16_t before = (uint16_t)(wrtc_sender_seq(e) - 3);
        wrtc_sender_cut_retransmission(e, 1250000);
        wrtc_sender_frame(e, rit, a->q[0], a->tq[0], 0, 1260000, 1260000);
        uint16_t after = (uint16_t)(wrtc_sender_seq(e) - 1);
        if (wrtc_sender_nack(e, rit, &before, 1, 1270000) != 0 || wrtc_sender_nack(e, rit, &after, 1, 1270000) != 1) error = 13;
    }
    /* FIR: o mesmo comando repetido (mesmo numero) pede uma vez so; um numero novo pede de novo */
    if (ok && !error)
    {
        wrtc_sender_fir(e, 5);
        wrtc_sender_fir(e, 5);
        int p1 = wrtc_sender_request_keyframe(e), p2 = wrtc_sender_request_keyframe(e);
        wrtc_sender_fir(e, 5);
        int p3 = wrtc_sender_request_keyframe(e);
        wrtc_sender_fir(e, 6);
        int p4 = wrtc_sender_request_keyframe(e);
        if (p1 != 1 || p2 != 0 || p3 != 0 || p4 != 1 || wrtc_sender_counters(e)->firs != 2) error = 12;
    }
    const WrtcSenderCounters* ct = ok ? wrtc_sender_counters(e) : NULL;
    long long denied = ct ? ct->resends_denied : 0;
    wrtc_sender_destroy(e);
    /* sem RTX: o reenvio e o pacote original, byte a byte */
    ec.ssrc_rtx = 0;
    e = wrtc_sender_create(&ec, 0);
    while (wrtc_pacer_next(rit, 2000000, b, sizeof b, NULL) > 0) {}
    if (ok && !error && e)
    {
        wrtc_sender_frame(e, rit, a->q[0], a->tq[0], 0, 0, 0);
        n_env = 0;
        while ((m = wrtc_pacer_next(rit, 2000000, b, sizeof b, NULL)) > 0 && n_env < 80) { memcpy(sent[n_env], b, (size_t)m); tam[n_env++] = (size_t)m; }
        uint16_t s = 102;
        if (wrtc_sender_nack(e, rit, &s, 1, 10000) != 1 || (m = wrtc_pacer_next(rit, 2000000, b, sizeof b, NULL)) != (int)tam[2] || memcmp(b, sent[2], tam[2]) != 0) error = 11;
    }
    wrtc_sender_destroy(e);
    wrtc_pacer_destroy(rit);
    sample_free(a);
    T_ASSERT(r, ok, "criacao");
    T_ASSERT(r, !error, "step %d", error);
    T_ASSERT(r, denied == 5, "%lld resends denied (expected 5: 999 which does not exist, before the RTT, old, overwritten and trimmed)", denied);
}

/* ================================================================== Chrome */

static void body_chrome(TestResult* r, const char* codec, WrtcFormat f)
{
    char name[96];
    size_t nb = 0, in = 0, nr = 0;
    snprintf(name, sizeof name, "rtp/chrome155_%s_capture.bin", codec);
    char* bruto = wrtc_test_read_data(name, &nb);
    snprintf(name, sizeof name, "rtp/chrome155_%s_offer.sdp", codec);
    char* offer = wrtc_test_read_data(name, &in);
    snprintf(name, sizeof name, "rtp/chrome155_%s_answer.sdp", codec);
    char* response = wrtc_test_read_data(name, &nr);
    /* PT do video e do RTX pela resposta; SSRC pelo grupo FID da oferta */
    unsigned pt = 0, pt_rtx = 0, ssrc = 0, ssrc_rtx = 0;
    const char* m = response ? strstr(response, "m=video ") : NULL;
    if (m) sscanf(m, "m=video %*u %*s %u %u", &pt, &pt_rtx);
    const char* g = offer ? strstr(offer, "a=ssrc-group:FID ") : NULL;
    if (g) sscanf(g, "a=ssrc-group:FID %u %u", &ssrc, &ssrc_rtx);
    WrtcReceiverConfig c;
    memset(&c, 0, sizeof c);
    c.format = f;
    c.ssrc = ssrc;
    c.pt = (uint8_t)pt;
    c.ssrc_rtx = ssrc_rtx;
    c.pt_rtx = (uint8_t)pt_rtx;
    c.local_ssrc = SSRC_RX;
    c.nack = c.pli = 1;
    WrtcReceiver* rec = bruto && pt && ssrc ? wrtc_receiver_create(&c) : NULL;
    int frames = 0, marcadores = 0, srs = 0, increasing = 1, feedback = 0;
    int64_t inst_ant = 0;
    uint64_t t = 0;
    const uint8_t* b = (const uint8_t*)bruto;
    for (size_t i = 0; rec && i + 3 <= nb;)
    {
        char type = (char)b[i];
        size_t n = ((size_t)b[i + 1] << 8) | b[i + 2];
        const uint8_t* p = b + i + 3;
        i += 3 + n;
        t += 1000;
        if (type == 'C')
        {
            WrtcRtcpReader l;
            WrtcRtcpPacket pk;
            wrtc_rtcp_reader(&l, p, n);
            while (wrtc_rtcp_next(&l, &pk) == 1)
                if (pk.type == WRTC_RTCP_SR && pk.ssrc == ssrc) { wrtc_receiver_sr(rec, pk.ntp, pk.rtp_ts, t); srs++; }
            continue;
        }
        WrtcRtp x;
        if (wrtc_rtp_read(&x, p, n) == WRTC_OK && x.ssrc == ssrc && x.pt == pt && x.marker) marcadores++;
        wrtc_receiver_rtp(rec, p, n, t);
        WrtcFrame q;
        while (wrtc_receiver_frame(rec, t, &q) == 1)
        {
            frames++;
            int64_t inst;
            if (wrtc_receiver_instant(rec, q.ts, &inst))
            {
                if (inst_ant && inst <= inst_ant) increasing = 0;
                inst_ant = inst;
            }
        }
        uint8_t fb[1500];
        WrtcRtcpWriter w;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        feedback += wrtc_receiver_rtcp(rec, t, &w);
    }
    const WrtcReceiverCounters* rc = rec ? wrtc_receiver_counters(rec) : NULL;
    long long rtx = rc ? rc->rtx : 0, probes = rc ? rc->probes : 0, repeated = rc ? rc->repeated : 0, late_count = rc ? rc->late_count : 0;
    long long nacks = rc ? rc->nacks : 0, lost_count = rec ? wrtc_stats_lost(wrtc_receiver_statistic(rec)) : -1, mal = rc ? rc->malformed : -1;
    wrtc_receiver_destroy(rec);
    free(bruto);
    free(offer);
    free(response);
    T_ASSERT(r, pt && ssrc && ssrc_rtx, "fixture test/data/rtp/chrome155_%s_* (PT %u, SSRC %u, RTX %u)", codec, pt, ssrc, ssrc_rtx);
    T_ASSERT(r, frames >= 100 && frames == marcadores, "%s: %d frames for %d markers", codec, frames, marcadores);
    T_ASSERT(r, rtx > 0 && probes > 0 && rtx == probes + repeated + late_count, "%s: %lld RTX = %lld probes + %lld repeated + %lld late", codec, rtx, probes, repeated, late_count);
    T_ASSERT(r, nacks == 0 && feedback == 0 && lost_count == 0 && mal == 0, "%s: NACK %lld, feedback %d, lost %lld, malformed %lld", codec, nacks, feedback, lost_count, mal);
    T_ASSERT(r, srs >= 5 && increasing, "%s: %d Chrome SRs; increasing instants %d", codec, srs, increasing);
    if (verbose()) printf("  Chrome %s: %d frames, %lld RTX (%lld padding-only probes, %lld repeated, %lld late), %d SR\n",
                          codec, frames, rtx, probes, repeated, late_count, srs);
}

/* NACK de pacote que ja saiu do historico pede quadro-chave (8.4): depois de uma queda maior que o
 * historico (1 s), o outro lado nunca recebe o que falta, e o Chrome so pedia a chave pelo proprio
 * relogio de 3 s sem quadro. Um pedido por queda: o que foi mandado antes do ultimo pedido de chave
 * (por NACK ou PLI) ja e coberto por ela; SEQ ainda nao mandado nao conta. */
void test_stream_key_per_nack(TestResult* r)
{
    uint8_t b[1600];
    t_start(r);
    WrtcSenderConfig ec;
    memset(&ec, 0, sizeof ec);
    ec.format = WRTC_FMT_VP8;
    ec.ssrc = SSRC_V;
    ec.pt = PT_V;
    ec.ssrc_rtx = SSRC_RTX;
    ec.pt_rtx = PT_RTX;
    ec.history_packets = 64;
    ec.ext_mid = 3;
    strcpy(ec.mid, "video");
    ec.seq_ts_fixed = 1;
    ec.seq_initial = 65500;                                   /* atravessa a volta do SEQ */
    ec.ntp_zero = NTP_ZERO;
    WrtcSender* e = wrtc_sender_create(&ec, 0);
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    Sample* a = sample_read(WRTC_FMT_VP8);
    int error = 0;
    T_ASSERT(r, e && rit && a, "criacao");
    uint64_t t = 0;
#define SEND(k) do { wrtc_sender_frame(e, rit, a->q[(k) % a->nq], a->tq[(k) % a->nq], 0, t, t); t += 33333; \
                      while (wrtc_pacer_next(rit, t + 1000000, b, sizeof b, NULL) > 0) {} } while (0)
    for (int k = 0; k < 3; k++) SEND(k);
    uint16_t first = 65500, recent = (uint16_t)(wrtc_sender_seq(e) - 1), future = (uint16_t)(wrtc_sender_seq(e) + 5);
    const WrtcSenderCounters* ct = wrtc_sender_counters(e);
    /* no historico: reenvia, nao pede chave */
    if (wrtc_sender_nack(e, rit, &recent, 1, t) != 1 || wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack) error = 1;
    /* ainda nao mandado: nada */
    else if (wrtc_sender_nack(e, rit, &future, 1, t) != 0 || wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack) error = 2;
    /* velho (mais de 1 s): pede chave */
    else if ((t = 1200000), wrtc_sender_nack(e, rit, &first, 1, t) != 0 || !wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack != 1) error = 3;
    else
    {
        /* outro da mesma queda: a chave pedida cobre */
        uint16_t other = (uint16_t)(first + 1);
        if (wrtc_sender_nack(e, rit, &other, 1, t) != 0 || wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack != 1) error = 4;
    }
    /* queda nova: depois do pedido saem mais de 64 pacotes; o primeiro deles, sobrescrito, pede de novo */
    uint16_t after = wrtc_sender_seq(e);
    for (int k = 0; !error && (uint16_t)(wrtc_sender_seq(e) - after) < 80; k++) SEND(k);
    if (!error && (wrtc_sender_nack(e, rit, &after, 1, t) != 0 || !wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack != 2)) error = 5;
    /* PLI tambem marca: o que foi mandado antes dele nao pede outra chave */
    if (!error)
    {
        for (int k = 0; (uint16_t)(wrtc_sender_seq(e) - after) < 160; k++) SEND(k);
        wrtc_sender_pli(e);
        wrtc_sender_request_keyframe(e);
        uint16_t old_pli = (uint16_t)(after + 85);         /* mandado depois do pedido por NACK, antes do PLI, ja sobrescrito */
        for (int k = 0; (uint16_t)(wrtc_sender_seq(e) - after) < 240; k++) SEND(k);
        if (wrtc_sender_nack(e, rit, &old_pli, 1, t) != 0 || wrtc_sender_request_keyframe(e) || ct->keyframes_by_nack != 2) error = 6;
    }
#undef SEND
    long long keys = ct->keyframes_by_nack;
    wrtc_sender_destroy(e);
    wrtc_pacer_destroy(rit);
    sample_free(a);
    T_ASSERT(r, !error, "step %d (NACK requests: %lld)", error, keys);
}

void test_stream_chrome(TestResult* r)
{
    static const char* C[4] = { "vp8", "vp9", "h264", "av1" };
    static const WrtcFormat F[4] = { WRTC_FMT_VP8, WRTC_FMT_VP9, WRTC_FMT_H264, WRTC_FMT_AV1 };
    t_start(r);
    for (int i = 0; i < 4; i++)
    {
        body_chrome(r, C[i], F[i]);
        if (!r->ok) return;
    }
}

/* ================================================================== robustez e desempenho */

static uint32_t g_junk = 0x9E37u;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

void test_stream_corrupted(TestResult* r)
{
    uint8_t b[1600];
    t_start(r);
    WrtcReceiverConfig c;
    memset(&c, 0, sizeof c);
    c.format = WRTC_FMT_VP8;
    c.ssrc = SSRC_V;
    c.pt = PT_V;
    c.ssrc_rtx = SSRC_RTX;
    c.pt_rtx = PT_RTX;
    c.local_ssrc = SSRC_RX;
    c.nack = c.pli = 1;
    c.capacity = 256;
    WrtcReceiver* rec = wrtc_receiver_create(&c);
    T_ASSERT(r, rec != NULL, "reception");
    int frames = 0, bad = 0;
    uint64_t t = 0;
    for (int i = 0; i < 30000; i++)
    {
        t += 500 + garbage() % 3000;
        size_t n = 12 + garbage() % 300;
        for (size_t k = 0; k < n; k++) b[k] = (uint8_t)garbage();
        b[0] = (uint8_t)(0x80 | (b[0] & 0x2F));
        b[1] = (uint8_t)(garbage() % 3 == 0 ? PT_RTX : PT_V) | (uint8_t)(b[1] & 0x80);
        uint32_t ssrc = garbage() % 3 == 0 ? SSRC_RTX : SSRC_V;
        b[8] = (uint8_t)(ssrc >> 24); b[9] = (uint8_t)(ssrc >> 16); b[10] = (uint8_t)(ssrc >> 8); b[11] = (uint8_t)ssrc;
        uint16_t seq = (uint16_t)(i + (garbage() % 64 == 0 ? garbage() : garbage() % 40));
        b[2] = (uint8_t)(seq >> 8); b[3] = (uint8_t)seq;
        wrtc_receiver_rtp(rec, b, n, t);
        WrtcFrame q;
        while (wrtc_receiver_frame(rec, t, &q) == 1) { frames++; if (!q.n || q.n > 4u * 1024 * 1024) bad++; }
        uint8_t fb[1500];
        WrtcRtcpWriter w;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_receiver_rtcp(rec, t, &w);
        if (w.error || (w.n && wrtc_rtcp_validate(fb, w.n) < 0)) bad++;
        if (wrtc_receiver_deadline(rec, t) < t) bad++;
    }
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(rec);
    long long mal = rc->malformed, pac = rc->packets + rc->rtx;
    wrtc_receiver_destroy(rec);
    T_ASSERT(r, bad == 0, "%d bad outputs (empty frame, invalid RTCP or deadline in the past)", bad);
    T_ASSERT(r, mal > 0 && pac > 0, "the junk did not exercise: %lld malformed, %lld accepted", mal, pac);
    if (verbose()) printf("  corrupted: %lld packets accepted, %lld malformed, %d frames\n", pac, mal, frames);
}

void test_stream_performance(TestResult* r)
{
    t_start(r);
    SimConfig c = config_default(WRTC_FMT_VP8, 30 * SEG);
    c.ida.reorder_pm = 100;
    c.ida.reorder_us = 5000;
    c.ida.loss_pm = 10;
    c.seed = 11;
    Sim* s = sim_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    uint64_t t0 = wrtc_now_us();
    run_sim(s);
    uint64_t gasto = wrtc_now_us() - t0;
    const WrtcReceiverCounters* rc = wrtc_receiver_counters(s->rec);
    long long packets = rc->packets + rc->rtx;
    int deliveredCount = s->deliveredCount, sent = s->k;
    sim_destroy(s);
    double per_packet = packets ? (double)gasto / (double)packets : 0;
    if (verbose()) printf("  30 s of video simulated in %.1f ms: %lld packets, %.2f us per packet (send, pacer, simulated network and reception)\n",
                          (double)gasto / 1000.0, packets, per_packet);
    T_ASSERT(r, deliveredCount * 100 >= sent * 98, "%d of %d frames", deliveredCount, sent);
    /* alarme de regressao grosseira, nao meta (inclui a rede simulada, que varre a lista em voo) */
    T_ASSERT(r, per_packet < 2000.0, "%.0f us per packet", per_packet);
}

/* Fonte que passa da banda: a cada 20 ms, 1000 bytes de video (400 kbit/s) e 160 de audio, por 4 s,
 * num ritmo de 200 kbit/s. Devolve: audio saido, maior espera do audio (us), video saido,
 * descartados, aceleracoes e a taxa media de saida de 2 a 4 s (bit/s). */
static void pacer_overload(int radio, int* audio, uint64_t* wait_audio, int* video, long long* desc, long long* accel, double* bps)
{
    uint8_t p[1200], b[1600];
    WrtcPacerConfig c;
    memset(&c, 0, sizeof c);
    c.rate_bps = 200000;
    c.radio = radio;
    c.queue_max_ms = radio ? 600 : 2000;
    WrtcPacer* rit = wrtc_pacer_create(&c);
    *audio = *video = 0;
    *wait_audio = 0;
    long long bytes = 0;
    memset(p, 0x44, sizeof p);
    uint64_t t = 0, next = 0, arrival_audio[256];
    int na = 0, queue_a = 0;
    while (t < 6 * SEG && rit)
    {
        while (na < 200 && next <= t)
        {
            arrival_audio[na++] = next;
            wrtc_pacer_put(rit, p, 160, WRTC_PACER_AUDIO, next);
            wrtc_pacer_put(rit, p, 1000, WRTC_PACER_VIDEO, next);
            next += 20 * MS;
        }
        int cls;
        int n = wrtc_pacer_next(rit, t, b, sizeof b, &cls);
        if (n > 0)
        {
            if (cls == WRTC_PACER_AUDIO) { uint64_t e = t - arrival_audio[queue_a++]; if (e > *wait_audio) *wait_audio = e; (*audio)++; }
            else (*video)++;
            if (t >= 2 * SEG && t < 4 * SEG) bytes += n;
            continue;
        }
        uint64_t pz = wrtc_pacer_deadline(rit, t);
        uint64_t px = na < 200 ? next : UINT64_MAX;
        t = pz < px ? pz : px;
        if (t == UINT64_MAX) break;
    }
    const WrtcPacerCounters* ct = rit ? wrtc_pacer_counters(rit) : NULL;
    *desc = ct ? ct->dropped : -1;
    *accel = ct ? ct->accelerations : -1;
    *bps = (double)bytes * 8.0 / 2.0;
    wrtc_pacer_destroy(rit);
}

/* Fonte que acompanha a taxa: a cada 20 ms, audio de 160 bytes e video ate 90% da taxa; aos 4 s
 * a taxa cai de 1 Mbit/s para 300 kbit/s e a fonte acompanha no quadro seguinte. Devolve se o
 * limite de 1,0 x ligou, os descartados e a maior espera do video (us). */
static void pacer_crash_da_rate(int* wasLimited, long long* desc, uint64_t* wait_video)
{
    uint8_t p[1200], b[1600];
    WrtcPacerConfig c;
    memset(&c, 0, sizeof c);
    c.rate_bps = 1000000;
    c.radio = 1;
    c.queue_max_ms = 600;
    WrtcPacer* rit = wrtc_pacer_create(&c);
    memset(p, 0x55, sizeof p);
    *wasLimited = 0;
    uint64_t t = 0, next = 0;
    int fell_count = 0;
    while (t < 8 * SEG && rit)
    {
        if (!fell_count && t >= 4 * SEG) { wrtc_pacer_rate(rit, 300000); fell_count = 1; }
        while (next <= t && next < 8 * SEG)
        {
            uint32_t rate = next >= 4 * SEG ? 300000u : 1000000u;
            int video = (int)(rate * 9u / 10u / 50u / 8u) - 160;
            wrtc_pacer_put(rit, p, 160, WRTC_PACER_AUDIO, next);
            while (video > 0) { int n = video > 1100 ? 1100 : video; wrtc_pacer_put(rit, p, (size_t)n, WRTC_PACER_VIDEO, next); video -= n; }
            next += 20 * MS;
        }
        int cls;
        int n = wrtc_pacer_next(rit, t, b, sizeof b, &cls);
        if (wrtc_pacer_counters(rit)->limited) *wasLimited = 1;
        if (n > 0) continue;
        uint64_t pz = wrtc_pacer_deadline(rit, t), px = next < 8 * SEG ? next : UINT64_MAX;
        t = pz < px ? pz : px;
        if (!fell_count && t > 4 * SEG) t = 4 * SEG;
        if (t == UINT64_MAX) break;
    }
    const WrtcPacerCounters* ct = rit ? wrtc_pacer_counters(rit) : NULL;
    *desc = ct ? ct->dropped : -1;
    *wait_video = ct ? ct->largest_wait_us : 0;
    wrtc_pacer_destroy(rit);
}

void test_stream_pacer_radio(TestResult* r)
{
    /* modo radio (6.8): a fonte manda 464 kbit/s (video 400 e audio 64) por 4 s num ritmo de
     * 200 kbit/s. O audio sai todo e na hora; nada de aceleracao; a entrada passa de 1,5 x a taxa,
     * entao o ritmo segura a media em 1,0 x (de 2 a 4 s fica ate 1,15 x, contando o audio), e o
     * video que espera mais de 600 ms e descartado. No modo normal (o do WebRTC) o ritmo
     * acelera e despeja tudo na rede, a mais que o dobro da taxa. E a fonte que acompanha a taxa
     * quando ela cai de 1 Mbit/s para 300 kbit/s nao e limitada: a entrada e a taxa entram na mesma
     * media movel (comparada com a taxa de agora, a entrada ainda traria a taxa antiga por ~3 s, o
     * limite ligaria e a fila envelheceria ate descartar video) */
    int a1, v1, a2, v2;
    uint64_t e1, e2;
    long long d1, c1, d2, c2;
    double b1, b2;
    t_start(r);
    pacer_overload(1, &a1, &e1, &v1, &d1, &c1, &b1);
    pacer_overload(0, &a2, &e2, &v2, &d2, &c2, &b2);
    if (verbose()) printf("  radio: audio %d (max wait %llu us), video %d, discarded %lld, %.0f bit/s | normal: video %d, accelerations %lld, %.0f bit/s\n", a1,
                          (unsigned long long)e1, v1, d1, b1, v2, c2, b2);
    T_ASSERT(r, a1 == 200 && e1 == 0, "radio: audio %d of 200, longest wait %llu us (audio does not wait)", a1, (unsigned long long)e1);
    T_ASSERT(r, c1 == 0 && b1 <= 200000.0 * 1.15 && d1 > 50 && v1 + d1 == 200, "radio: accelerations %lld, %.0f bit/s from 2 to 4 s, video %d sent and %lld discarded", c1, b1, v1, d1);
    T_ASSERT(r, a2 == 200 && b2 > 400000.0 && d2 == 0 && v2 == 200, "normal: audio %d, %.0f bit/s, video %d, discarded %lld", a2, b2, v2, d2);
    int lim;
    long long d3;
    uint64_t e3;
    pacer_crash_da_rate(&lim, &d3, &e3);
    if (verbose()) printf("  rate falling from 1 Mbit/s to 300 kbit/s, source following: limited %d, discarded %lld, longest wait %llu us\n", lim, d3,
                          (unsigned long long)e3);
    T_ASSERT(r, lim == 0 && d3 == 0 && e3 < 300000, "source following the rate drop: limited %d, discarded %lld, longest wait %llu us", lim, d3, (unsigned long long)e3);
}

/* 12/11: o ritmo com quem chama acordando de 1 em 1 ms (como uma thread de verdade). Sem credito
 * no balde, saia um pacote so por despertar: 1000 pacotes/s (~9 Mbit/s) qualquer que fosse a
 * taxa, e um arquivo de 9 Mbit/s fazia 1,5 s de fila. Com 10 Mbit/s de alvo (25 no balde) e
 * pacotes de 1100 bytes, 1 s tem de soltar perto de 25e6 / 8800 = ~2840; e a rajada de um
 * despertar nao passa de 5 ms na taxa (~14 pacotes). */
void test_stream_pacer_wakeup_coarse(TestResult* r)
{
    uint8_t p[1100], b[1600];
    int cls = -1;
    t_start(r);
    WrtcPacerConfig c;
    memset(&c, 0, sizeof c);
    c.rate_bps = 10000000;
    WrtcPacer* rit = wrtc_pacer_create(&c);
    T_ASSERT(r, rit != NULL, "ritmo");
    memset(p, 0x5A, sizeof p);
    int leftCount = 0, larger_burst = 0;
    for (uint64_t t = 0; t < SEG; t += 1000)
    {
        /* a fonte poe 3000 pacotes/s (26 Mbit/s): a fila nunca esvazia */
        for (int k = 0; k < 3; k++) wrtc_pacer_put(rit, p, sizeof p, WRTC_PACER_VIDEO, t);
        int burst = 0;
        while (wrtc_pacer_next(rit, t, b, sizeof b, &cls) > 0) { burst++; leftCount++; }
        if (burst > larger_burst) larger_burst = burst;
    }
    wrtc_pacer_destroy(rit);
    T_ASSERT(r, leftCount > 2500, "in 1 s with 1 ms wakeups %d packets went out (expected ~2840; without the credit, 1000)", leftCount);
    T_ASSERT(r, larger_burst <= 16, "burst of %d packets in one wakeup (limit: 5 ms at the rate, ~14)", larger_burst);
}

/* 8.5: a aplicacao pede quadro-chave (corte de segmento de uma gravacao) com o fluxo saudavel.
 * O pedido sai no proximo feedback (PLI), o repetido logo depois espera o intervalo minimo de
 * 200 ms (o mesmo dos pedidos por perda), e quem nao negociou PLI nem FIR recusa. */
void test_stream_ask_key_app(TestResult* r)
{
    static uint8_t pac[256][1600];
    static size_t tam[256];
    WrtcFrame s;
    t_start(r);
    WrtcSenderConfig ec;
    WrtcReceiverConfig rc;
    memset(&ec, 0, sizeof ec);
    memset(&rc, 0, sizeof rc);
    ec.ssrc = rc.ssrc = SSRC_V;
    ec.pt = rc.pt = PT_V;
    ec.seq_ts_fixed = 1;
    ec.seq_initial = 200;
    ec.ntp_zero = NTP_ZERO;
    ec.format = rc.format = WRTC_FMT_H264;
    rc.local_ssrc = SSRC_RX;
    rc.nack = rc.pli = 1;
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    Sample* h4 = sample_read(WRTC_FMT_H264);
    WrtcSender* e = rit && h4 ? wrtc_sender_create(&ec, 0) : NULL;
    WrtcReceiver* rec = e ? wrtc_receiver_create(&rc) : NULL;
    int error = rec ? 0 : 1, before = -1, p1 = -1, p2 = -1, p3 = -1, left = 0;
    uint64_t deadline = 0;
    uint8_t fb[1500];
    WrtcRtcpWriter w;
    if (!error)
    {
        wrtc_sender_frame(e, rit, h4->q[0], h4->tq[0], 0, 0, 0);   /* quadro-chave inteiro: nada pendente */
        int k = collects_packets(rit, pac, tam, 256);
        for (int j = 0; j < k; j++) wrtc_receiver_rtp(rec, pac[j], tam[j], 1000);
        while (wrtc_receiver_frame(rec, 2000, &s) == 1) left++;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_receiver_rtcp(rec, 3000, &w);
        before = (int)wrtc_receiver_counters(rec)->plis;        /* fluxo saudavel: 0 */
        int ok = wrtc_receiver_request_keyframe(rec);
        deadline = wrtc_receiver_deadline(rec, 10000);
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_receiver_rtcp(rec, 10000, &w);
        p1 = ok ? (int)wrtc_receiver_counters(rec)->plis : -9;
        wrtc_receiver_request_keyframe(rec);                            /* repetido 50 ms depois */
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_receiver_rtcp(rec, 60000, &w);
        p2 = (int)wrtc_receiver_counters(rec)->plis;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_receiver_rtcp(rec, 210000, &w);                     /* 200 ms depois do primeiro */
        p3 = (int)wrtc_receiver_counters(rec)->plis;
    }
    wrtc_receiver_destroy(rec);
    rc.pli = rc.fir = 0;
    WrtcReceiver* silence = wrtc_receiver_create(&rc);
    int refuses = silence && wrtc_receiver_request_keyframe(silence) == 0;
    wrtc_receiver_destroy(silence);
    wrtc_sender_destroy(e);
    wrtc_pacer_destroy(rit);
    sample_free(h4);
    T_ASSERT(r, !error && left == 1, "assembly (%d frames)", left);
    T_ASSERT(r, before == 0, "a healthy stream already asked for a keyframe: %d PLI", before);
    T_ASSERT(r, deadline == 10000, "the request did not set a deadline for now (%llu)", (unsigned long long)deadline);
    T_ASSERT(r, p1 == 1, "the application request did not go out in the feedback: %d PLI", p1);
    T_ASSERT(r, p2 == 1 && p3 == 2, "repeated: %d PLI 50 ms later (expected 1) and %d 200 ms later (expected 2)", p2, p3);
    T_ASSERT(r, refuses, "without negotiated PLI or FIR the request should be refused");
}
