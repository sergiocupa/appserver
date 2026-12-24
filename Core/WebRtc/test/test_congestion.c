//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Congestionamento (etapa 2.10): feedback TWCC gerado e controle de taxa do que enviamos.
//
//  Gargalo simulado (relogio virtual): capacidade que muda por fases, fila com limite em tempo
//  (descarta o que nao cabe, como roteador), atraso de propagacao com variacao e perda sorteada.
//  A fonte segue a taxa alvo a cada quadro (30/s); os pacotes passam pelo ritmo, ganham o SEQ de
//  transporte no controle, atravessam o gargalo, e o receptor TWCC do outro lado manda o
//  feedback de volta a cada 100 ms.
//
//  Fixtura real: o TWCC que o Chrome 155 mandou na captura da 2.7 (test/data/rtp/
//  chrome155_capture.bin). Refeito pelo nosso gerador a partir das chegadas que ele informa, tem
//  de sair igual byte a byte.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "media/congestion/wrtc_twcc.h"
#include "media/congestion/wrtc_rate_control.h"
#include "media/wrtc_pacer.h"
#include "media/wrtc_sender.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define SEG  1000000ull
#define MS   1000ull
#define EXT  5

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

/* ================================================================== gerador de feedback */

void test_cc_twcc_rounding(TestResult* r)
{
    static const struct { int64_t us; int ok; int16_t d; } C[] = {
        { 0, 1, 0 }, { 124, 1, 0 }, { 125, 1, 1 }, { 374, 1, 1 }, { 375, 1, 2 },
        { -100, 1, 0 }, { -300, 1, 0 }, { -400, 1, -1 }, { -8192000, 1, -32767 },
        { 8191750, 1, 32767 }, { 8191875, 0, 0 }, { -8192200, 1, -32768 }, { -8192400, 0, 0 } };
    t_start(r);
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++)
    {
        int16_t d = 0;
        int ok = wrtc_twcc_delta(1000000, 1000000 + C[i].us, &d);
        T_ASSERT(r, ok == C[i].ok && (!ok || d == C[i].d), "%lld us: ok %d delta %d (expected %d and %d)", (long long)C[i].us, ok, d, C[i].ok, C[i].d);
    }
}

void test_cc_twcc_feedback(TestResult* r)
{
    enum { N = 400, BATCH = 50 };
    static int64_t arrival[N];
    static uint8_t lost[N];
    static WrtcTwccPacket v[1024];
    const int64_t RETURN = (int64_t)64000 << 24;
    t_start(r);
    WrtcTwccReceiverConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.local_ssrc = 0xAAAA;
    cfg.ssrc_media = 0xBBBB;
    cfg.fb_initial = 250;                                     /* a contagem da a volta */
    WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(&cfg);
    T_ASSERT(r, rec != NULL, "receiver");
    /* chegadas: passos sorteados de 0 a 3 ms, alguns saltos de 80 ms (delta de 2 bytes), 5% perdidos
     * (nunca o primeiro nem o ultimo de cada lote), o 122 chegando antes do 121, e o SEQ passando
     * pela volta */
    uint32_t silence = 5;
    int64_t t = 7 * (int64_t)SEG + 12345;
    for (int i = 0; i < N; i++)
    {
        silence = silence * 1103515245u + 12345u;
        t += (silence >> 8) % 3000 + (i % 37 == 36 ? 80000 : 0);
        arrival[i] = t;
        lost[i] = (uint8_t)((silence >> 12) % 100 < 5 && i % BATCH != 0 && i % BATCH != BATCH - 1);
    }
    int64_t swap_item = arrival[121];
    arrival[121] = arrival[122];
    arrival[122] = swap_item;
    const uint16_t seq0 = 65400;
    uint8_t buf[1500];
    int feedbacks = 0, bad = 0, checked = 0, large = 0, negative = 0;
    uint8_t fb = 250;
    for (int batch = 0; batch < N / BATCH && !bad; batch++)
    {
        int ini = batch * BATCH;
        for (int i = ini; i < ini + BATCH; i++) if (!lost[i]) wrtc_twcc_receiver_arrival(rec, (uint16_t)(seq0 + i), (uint64_t)arrival[i]);
        WrtcRtcpWriter w;
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        WrtcTwcc cab;
        wrtc_rtcp_writer(&w, buf, sizeof buf);
        int k = wrtc_twcc_receiver_rtcp(rec, (uint64_t)arrival[ini + BATCH - 1], &w, 1);
        wrtc_rtcp_reader(&l, buf, w.n);
        int n = k == 1 && wrtc_rtcp_next(&l, &p) == 1 && p.type == WRTC_RTCP_RTPFB && p.fmt == 15 ? wrtc_rtcp_twcc(&p, &cab, v, 1024) : -1;
        /* o feedback cobre o lote inteiro: do primeiro (janela) ao ultimo (recebido) */
        if (n != BATCH || cab.base_seq != (uint16_t)(seq0 + ini) || cab.ssrc != 0xAAAA || cab.ssrc_media != 0xBBBB || cab.fb_count != fb) { bad = 1; break; }
        /* referencia: piso de 64 ms da chegada do primeiro recebido; deltas pela conta independente */
        int64_t ref = (arrival[ini] % RETURN) / 64000, last = ref * 64000, n_read = (int64_t)(cab.ref_time & 0xFFFFFF) * 64000;
        if ((cab.ref_time & 0xFFFFFF) != ref) { bad = 2; break; }
        for (int i = 0; i < n && !bad; i++)
        {
            int idx = ini + i;
            if ((v[i].symbol != 0) == lost[idx]) { bad = 3; break; }
            if (lost[idx]) continue;
            int16_t d;
            wrtc_twcc_delta(last, arrival[idx] % RETURN, &d);
            last += (int64_t)d * 250;
            n_read += (int64_t)v[i].delta * 250;
            if (v[i].delta != d || (v[i].symbol == 1) != (d >= 0 && d <= 255)) bad = 4;
            /* o arredondamento do libwebrtc trunca o negativo em direcao a zero: erro ate 375 us */
            else if (llabs(n_read - arrival[idx] % RETURN) > (d < 0 ? 375 : 125)) bad = 5;
            large += v[i].symbol == 2;
            negative += d < 0;
            checked++;
        }
        fb++;
        feedbacks++;
    }
    T_ASSERT(r, !bad, "feedback %d wrong (step %d)", feedbacks, bad);
    T_ASSERT(r, feedbacks == N / BATCH && large >= 8 && negative >= 1, "%d feedbacks, %d 2-byte deltas, %d negative", feedbacks, large, negative);
    /* repetido nao conta; pacote atrasado (antes da janela) puxa a janela: o proximo feedback
     * volta a ele e informa do atrasado ate o maior */
    int late = -1;
    for (int i = N - BATCH; i < N; i++) if (lost[i]) late = i;
    T_ASSERT(r, late >= 0, "the sample has no lost one in the last batch");
    wrtc_twcc_receiver_arrival(rec, (uint16_t)(seq0 + N - 1), (uint64_t)arrival[N - 1] + 1000);
    wrtc_twcc_receiver_arrival(rec, (uint16_t)(seq0 + late), (uint64_t)arrival[N - 1] + 5000);
    WrtcRtcpWriter w;
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    WrtcTwcc cab;
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    int k = wrtc_twcc_receiver_rtcp(rec, (uint64_t)arrival[N - 1] + 6000, &w, 1);
    wrtc_rtcp_reader(&l, buf, w.n);
    int n = k == 1 && wrtc_rtcp_next(&l, &p) == 1 ? wrtc_rtcp_twcc(&p, &cab, v, 1024) : -1;
    const WrtcTwccReceiverCounters* ct = wrtc_twcc_receiver_counters(rec);
    long long backed_off = ct->window_backed_off, rep = ct->repeated;
    /* delta que nao cabe em 16 bits (9 s sem chegar nada): abre outro feedback */
    wrtc_twcc_receiver_arrival(rec, (uint16_t)(seq0 + N), (uint64_t)arrival[N - 1] + 10 * SEG);
    wrtc_twcc_receiver_arrival(rec, (uint16_t)(seq0 + N + 1), (uint64_t)arrival[N - 1] + 19 * SEG);
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    int two = wrtc_twcc_receiver_rtcp(rec, (uint64_t)arrival[N - 1] + 20 * SEG, &w, 1);
    wrtc_twcc_receiver_destroy(rec);
    T_ASSERT(r, n == N - late && cab.base_seq == (uint16_t)(seq0 + late) && v[0].symbol != 0 && backed_off == 1 && rep == 1,
             "late: %d states (expected %d), base %u (expected %u), moved back %lld, repeated %lld",
             n, N - late, cab.base_seq, (unsigned)(uint16_t)(seq0 + late), backed_off, rep);
    T_ASSERT(r, two == 2, "9 s between two packets gave %d feedbacks (expected 2)", two);
    if (verbose()) printf("  generator: %d feedbacks, %d arrivals checked (%d 2-byte deltas, %d negative)\n", feedbacks, checked, large, negative);
}

/* O TWCC do Chrome (captura da 2.7), refeito pelo nosso gerador a partir das chegadas que ele informa. */
void test_cc_twcc_chrome(TestResult* r)
{
    static WrtcTwccPacket v[2048];
    size_t nb = 0;
    t_start(r);
    char* bruto = wrtc_test_read_data("rtp/chrome155_capture.bin", &nb);
    T_ASSERT(r, bruto != NULL, "fixture test/data/rtp/chrome155_capture.bin (generate with capture_rtp.py)");
    const uint8_t* b = (const uint8_t*)bruto;
    WrtcTwccReceiver* rec = NULL;
    int equal = 0, total = 0, bad = 0, states = 0;
    char reason[200] = "";
    for (size_t i = 0; i + 3 <= nb && !bad;)
    {
        char type = (char)b[i];
        size_t n = ((size_t)b[i + 1] << 8) | b[i + 2];
        const uint8_t* d = b + i + 3;
        i += 3 + n;
        if (type != 'C') continue;
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        wrtc_rtcp_reader(&l, d, n);
        while (wrtc_rtcp_next(&l, &p) == 1 && !bad)
        {
            if (p.type != WRTC_RTCP_RTPFB || p.fmt != 15) continue;
            WrtcTwcc cab;
            int k = wrtc_rtcp_twcc(&p, &cab, v, 2048);
            if (k <= 0) { bad = 1; snprintf(reason, sizeof reason, "cannot read Chrome's TWCC (%d)", k); break; }
            if (!rec)
            {
                WrtcTwccReceiverConfig c;
                memset(&c, 0, sizeof c);
                c.local_ssrc = p.ssrc;
                c.ssrc_media = cab.ssrc_media;
                c.fb_initial = cab.fb_count;
                c.max_per_packet = 1024;
                rec = wrtc_twcc_receiver_create(&c);
            }
            /* as chegadas que ele informou: referencia em 64 ms + deltas de 250 us */
            int64_t t = (int64_t)(cab.ref_time & 0xFFFFFF) * 64000;
            for (int j = 0; j < k; j++)
                if (v[j].symbol)
                {
                    t += (int64_t)v[j].delta * 250;
                    wrtc_twcc_receiver_arrival(rec, (uint16_t)(cab.base_seq + j), (uint64_t)t);
                }
            uint8_t our[1500];
            WrtcRtcpWriter w;
            wrtc_rtcp_writer(&w, our, sizeof our);
            int f = wrtc_twcc_receiver_rtcp(rec, 0, &w, 1);
            total++;
            states += k;
            if (f == 1 && w.n == p.n && memcmp(our, p.bytes, p.n) == 0) equal++;
            else
            {
                bad = 1;
                WrtcRtcpReader l2;
                WrtcRtcpPacket p2;
                WrtcTwcc c2;
                memset(&c2, 0, sizeof c2);
                wrtc_rtcp_reader(&l2, our, w.n);
                if (wrtc_rtcp_next(&l2, &p2) == 1) wrtc_rtcp_twcc(&p2, &c2, v, 2048);
                snprintf(reason, sizeof reason, "feedback %d: Chrome %zu bytes (base %u, %u statuses, ref %d, fb %u); ours %d packet(s), %zu bytes (base %u, %u statuses, ref %d, fb %u)",
                         total, p.n, cab.base_seq, cab.n_status, cab.ref_time, cab.fb_count, f, w.n, c2.base_seq, c2.n_status, c2.ref_time, c2.fb_count);
            }
        }
    }
    wrtc_twcc_receiver_destroy(rec);
    free(bruto);
    T_ASSERT(r, !bad, "%s", reason);
    T_ASSERT(r, total >= 50 && equal == total, "%d of %d feedbacks identical", equal, total);
    if (verbose()) printf("  Chrome TWCC: %d feedbacks (%d statuses) rebuilt byte for byte\n", total, states);
}

void test_cc_ssrc_media(TestResult* r)
{
    /* o libwebrtc ignora TWCC cujo SSRC de midia nao e um que ele manda (achado com o Chrome real:
     * sem isto, a estimativa dele caiu de 300 para 80 kbps). Sem ssrc_midia configurado, vai o SSRC
     * do ultimo pacote que chegou; configurado, fica o configurado. */
    uint8_t p[200], b[200];
    static const uint8_t zero2[2] = { 0, 0 };
    t_start(r);
    uint32_t seen[2] = { 0, 0 };
    for (int caso = 0; caso < 2; caso++)
    {
        WrtcTwccReceiverConfig tc;
        memset(&tc, 0, sizeof tc);
        tc.ssrc_media = caso ? 0x123u : 0;
        WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(&tc);
        T_ASSERT(r, rec != NULL, "receiver");
        for (int i = 0; i < 3; i++)
        {
            WrtcRtp x;
            memset(&x, 0, sizeof x);
            x.pt = 96; x.seq = (uint16_t)i; x.ssrc = i == 2 ? 0xABCu : 0x777u;
            uint8_t v2[2] = { 0, (uint8_t)i };
            wrtc_rtp_put_ext(&x, EXT, i ? v2 : zero2, 2);
            x.payload = b; x.n_payload = 50;
            int m = wrtc_rtp_write(&x, p, sizeof p);
            wrtc_twcc_receiver_packet(rec, p, (size_t)m, EXT, 1000 + (uint64_t)i * 1000);
        }
        WrtcRtcpWriter w;
        WrtcRtcpReader l;
        WrtcRtcpPacket pk;
        wrtc_rtcp_writer(&w, b, sizeof b);
        int k = wrtc_twcc_receiver_rtcp(rec, 10000, &w, 1);
        wrtc_rtcp_reader(&l, b, w.n);
        if (k == 1 && wrtc_rtcp_next(&l, &pk) == 1) seen[caso] = pk.ssrc_media;
        wrtc_twcc_receiver_destroy(rec);
    }
    T_ASSERT(r, seen[0] == 0xABCu && seen[1] == 0x123u, "media SSRC: automatic %x (expected abc), configured %x (expected 123)", seen[0], seen[1]);
}

/* ================================================================== SEQ de transporte */

void test_cc_mark_seq(TestResult* r)
{
    uint8_t b[1600], frame[3000];
    t_start(r);
    memset(frame, 0x5A, sizeof frame);
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    WrtcControl* ctl = wrtc_control_create(&cc);
    WrtcPacer* rit = wrtc_pacer_create(NULL);
    WrtcSenderConfig ev, ea;
    memset(&ev, 0, sizeof ev);
    memset(&ea, 0, sizeof ea);
    ev.format = WRTC_FMT_VP8; ev.ssrc = 1; ev.pt = 96; ev.ext_twcc = EXT; ev.ssrc_rtx = 2; ev.pt_rtx = 97; ev.ext_mid = 1; strcpy(ev.mid, "0");
    ea.format = WRTC_FMT_OPUS; ea.ssrc = 3; ea.pt = 111; ea.ext_twcc = EXT; ea.history_packets = 1;
    WrtcSender* v = wrtc_sender_create(&ev, 0);
    WrtcSender* a = wrtc_sender_create(&ea, 0);
    int error = (!ctl || !rit || !v || !a) ? 1 : 0, leftCount = 0;
    uint32_t expected = 0;
    /* quadro de video (VP8 so precisa do bit de chave no 1o byte), audio, e um reenvio */
    frame[0] = 0x10;
    if (!error)
    {
        wrtc_sender_frame(v, rit, frame, sizeof frame, 0, 0, 0);
        wrtc_sender_frame(a, rit, frame, 120, 0, 0, 0);
        uint16_t s0 = (uint16_t)(wrtc_sender_seq(v) - 1);
        wrtc_sender_nack(v, rit, &s0, 1, 0);
    }
    int m;
    while (!error && (m = wrtc_pacer_next(rit, 0, b, sizeof b, NULL)) > 0)
    {
        int s = wrtc_control_send(ctl, b, (size_t)m, 1000);
        WrtcRtp x;
        uint32_t val;
        if (s != (int)expected || wrtc_rtp_read(&x, b, (size_t)m) != WRTC_OK || wrtc_rtp_ext_value(&x, EXT, &val) != WRTC_OK || val != expected) error = 2;
        expected++;
        leftCount++;
    }
    /* pacote sem a extensao nao entra */
    WrtcRtp x;
    memset(&x, 0, sizeof x);
    x.pt = 96; x.seq = 1; x.ssrc = 9; x.payload = frame; x.n_payload = 100;
    m = wrtc_rtp_write(&x, b, sizeof b);
    if (!error && wrtc_control_send(ctl, b, (size_t)m, 1000) != WRTC_ERROR_SUPPORT) error = 3;
    long long sent = ctl ? wrtc_control_counters(ctl)->sent : 0, silence = ctl ? wrtc_control_counters(ctl)->no_extension : 0;
    wrtc_sender_destroy(v);
    wrtc_sender_destroy(a);
    wrtc_pacer_destroy(rit);
    wrtc_control_destroy(ctl);
    T_ASSERT(r, !error, "step %d", error);
    T_ASSERT(r, leftCount == 5 && sent == 5 && silence == 1, "%d sent (3 video, 1 audio, 1 resend), %lld marked, %lld without extension", leftCount, sent, silence);
}

/* ================================================================== gargalo simulado */

typedef struct Fase { uint64_t ate_us; uint32_t capacity_bps; } Fase;

typedef struct CcConfig
{
    Fase     fases[4];
    int      n_fases;
    uint32_t delay_us, variation_us, delay_return_us, loss_pm, queue_max_ms;
    uint64_t length_us;
    uint32_t seed, rate_initial, rate_max, remb;
    uint32_t source_fixed_bps;          /* fonte que nao segue a taxa (limitada pela aplicacao) */
    uint32_t loss_each;              /* perda exata: 1 a cada N pacotes */
    uint64_t pause_each_us, pause_us; /* o gargalo trava por pausa_us a cada pausa_cada_us */
    uint64_t clock_receiver_us;     /* o relogio do outro lado comeca aqui (volta da referencia de 24 bits) */
    uint64_t blackout_ini_us, blackout_us;/* o enlace cai (os dois sentidos) neste intervalo */
    uint32_t ignore_blackout_ms;        /* do controle */
    int      probe;                   /* manda as sondas que o controle pedir (5 pacotes de uma vez) */
    /* trafego concorrente (A5, pendencia 4.6): outro fluxo, de taxa fixa, divide o gargalo neste
     * intervalo. Ocupa a fila como os nossos pacotes, mas nao chega ao nosso receptor. */
    uint32_t competing_bps;
    uint64_t competing_ini_us, competing_end_us;
} CcConfig;

typedef struct Flight { uint64_t arrives; int run_loop; uint16_t n; uint8_t d[1300]; } Flight;
typedef struct Point { uint64_t t; uint32_t rate, received_rate, queue_us; long long rose, probes; } Point;

#define MAX_FLIGHT 2048
#define MAX_PONTOS 2000

typedef struct CcSim
{
    CcConfig          c;
    uint64_t          now;
    uint32_t          seed;
    WrtcControl*     ctl;
    WrtcPacer*        rit;
    WrtcTwccReceiver* rec;
    Flight*              flight;
    uint16_t          seq, seq_probe;
    uint32_t          ts;
    uint64_t          next_frame, next_point, next_remb, free_in, next_competing;
    long long         competitors, competing_dropped;
    uint32_t          queue_us;
    Point             p[MAX_PONTOS];
    int               n_p;
    long long         discards_queue, losses, packets_bottleneck;
    int               draining, rose_draining, drops_in_2s;   /* conferidos a cada feedback */
    long long         drops_before;
} CcSim;

static uint32_t cc_draws(CcSim* s) { s->seed = s->seed * 1103515245u + 12345u; return (s->seed >> 8) & 0xFFFFFF; }

static uint32_t capacity(const CcSim* s)
{
    for (int i = 0; i < s->c.n_fases; i++) if (s->now < s->c.fases[i].ate_us) return s->c.fases[i].capacity_bps;
    return s->c.n_fases ? s->c.fases[s->c.n_fases - 1].capacity_bps : 0;
}

static void flies(CcSim* s, int run_loop, const uint8_t* p, size_t n, uint64_t arrives)
{
    for (int i = 0; i < MAX_FLIGHT; i++)
        if (!s->flight[i].n)
        {
            s->flight[i].arrives = arrives;
            s->flight[i].run_loop = run_loop;
            s->flight[i].n = (uint16_t)n;
            memcpy(s->flight[i].d, p, n);
            return;
        }
    s->discards_queue++;
}

static int erased(const CcSim* s) { return s->c.blackout_us && s->now >= s->c.blackout_ini_us && s->now < s->c.blackout_ini_us + s->c.blackout_us; }

/* Pela rede: perda sorteada, fila do gargalo (descarta o que passaria de fila_max), propagacao. */
static void bottleneck(CcSim* s, const uint8_t* p, size_t n)
{
    s->packets_bottleneck++;
    if (erased(s)) { s->losses++; return; }
    if (s->c.loss_each && s->packets_bottleneck % s->c.loss_each == 0) { s->losses++; return; }
    if (s->c.loss_pm && cc_draws(s) % 1000 < s->c.loss_pm) { s->losses++; return; }
    uint64_t output = s->now;
    uint32_t cap = capacity(s);
    if (cap)
    {
        uint64_t start = s->free_in > s->now ? s->free_in : s->now;
        if (s->c.pause_each_us)
        {
            /* dentro de uma travada, o pacote so comeca a sair quando ela acaba */
            uint64_t fase = start % s->c.pause_each_us;
            if (start >= s->c.pause_each_us && fase < s->c.pause_us) start += s->c.pause_us - fase;
        }
        uint64_t wait_obj = start - s->now;
        if (wait_obj > (uint64_t)s->c.queue_max_ms * 1000u) { s->discards_queue++; return; }
        s->queue_us = (uint32_t)wait_obj;
        s->free_in = start + (uint64_t)n * 8u * SEG / cap;
        output = s->free_in;
    }
    uint64_t arrives = output + s->c.delay_us;
    if (s->c.variation_us) arrives = arrives + cc_draws(s) % (2u * s->c.variation_us + 1) - s->c.variation_us;
    flies(s, 0, p, n, arrives);
}

/* Um pacote de 1200 bytes do fluxo concorrente entra no gargalo: ocupa a fila (ou e descartado se
 * ela passou do maximo), como qualquer pacote. */
static void competitor(CcSim* s)
{
    uint32_t cap = capacity(s);
    s->competitors++;
    if (!cap) return;
    uint64_t start = s->free_in > s->now ? s->free_in : s->now;
    if (start - s->now > (uint64_t)s->c.queue_max_ms * 1000u) { s->competing_dropped++; return; }
    s->free_in = start + (uint64_t)1200 * 8u * SEG / cap;
}

static void cc_frame(CcSim* s)
{
    uint8_t payload[1200], b[1300];
    static const uint8_t zero2[2] = { 0, 0 };
    uint32_t bytes = (s->c.source_fixed_bps ? s->c.source_fixed_bps : wrtc_control_rate(s->ctl)) / 8u / 30u;
    uint32_t packets = (bytes + 1099) / 1100;
    if (!packets) packets = 1;
    memset(payload, 0x77, sizeof payload);
    for (uint32_t i = 0; i < packets; i++)
    {
        WrtcRtp x;
        memset(&x, 0, sizeof x);
        x.pt = 96;
        x.seq = s->seq++;
        x.ts = s->ts;
        x.ssrc = 0xC0C0;
        x.marker = (uint8_t)(i + 1 == packets);
        wrtc_rtp_put_ext(&x, EXT, zero2, 2);
        x.payload = payload;
        x.n_payload = bytes / packets;
        int m = wrtc_rtp_write(&x, b, sizeof b);
        if (m > 0) wrtc_pacer_put(s->rit, b, (size_t)m, WRTC_PACER_VIDEO, s->now);
    }
    s->ts += 3000;
}

static void cc_destroy(CcSim* s)
{
    if (!s) return;
    wrtc_control_destroy(s->ctl);
    wrtc_pacer_destroy(s->rit);
    wrtc_twcc_receiver_destroy(s->rec);
    free(s->flight);
    free(s);
}

static CcSim* cc_create(const CcConfig* c)
{
    CcSim* s = (CcSim*)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->c = *c;
    if (!s->c.queue_max_ms) s->c.queue_max_ms = 500;
    if (!s->c.delay_return_us) s->c.delay_return_us = s->c.delay_us;
    s->seed = c->seed ? c->seed : 1;
    s->flight = (Flight*)calloc(MAX_FLIGHT, sizeof(Flight));
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    cc.rate_initial = c->rate_initial;
    cc.rate_max = c->rate_max;
    cc.ignore_blackout_ms = c->ignore_blackout_ms;
    s->ctl = wrtc_control_create(&cc);
    WrtcPacerConfig rc;
    memset(&rc, 0, sizeof rc);
    rc.rate_bps = wrtc_control_rate(s->ctl);
    s->rit = wrtc_pacer_create(&rc);
    WrtcTwccReceiverConfig tc;
    memset(&tc, 0, sizeof tc);
    tc.local_ssrc = 0xFEED;
    tc.ssrc_media = 0xC0C0;
    s->rec = wrtc_twcc_receiver_create(&tc);
    if (!s->flight || !s->ctl || !s->rit || !s->rec) { cc_destroy(s); return NULL; }
    wrtc_control_rtt(s->ctl, s->c.delay_us + s->c.delay_return_us);
    if (c->remb) wrtc_control_remb(s->ctl, c->remb, 0);
    return s;
}

static void cc_run(CcSim* s)
{
    uint8_t b[1500];
    while (s->now < s->c.length_us)
    {
        uint64_t t = s->c.length_us;
        if (s->next_frame < t) t = s->next_frame;
        if (s->next_point < t) t = s->next_point;
        if (s->c.competing_bps && s->next_competing < t) t = s->next_competing;
        uint64_t x = wrtc_pacer_deadline(s->rit, s->now);
        if (x < t) t = x;
        uint64_t deviation = s->c.clock_receiver_us;            /* o receptor vive no relogio dele */
        x = wrtc_twcc_receiver_deadline(s->rec, s->now + deviation);
        if (x != UINT64_MAX && x - deviation < t) t = x - deviation;
        for (int i = 0; i < MAX_FLIGHT; i++) if (s->flight[i].n && s->flight[i].arrives < t) t = s->flight[i].arrives;
        if (t < s->now) t = s->now;
        s->now = t;
        /* chegadas, em ordem de hora */
        for (;;)
        {
            int m = -1;
            for (int i = 0; i < MAX_FLIGHT; i++) if (s->flight[i].n && s->flight[i].arrives <= s->now && (m < 0 || s->flight[i].arrives < s->flight[m].arrives)) m = i;
            if (m < 0) break;
            Flight* v = &s->flight[m];
            if (!v->run_loop) wrtc_twcc_receiver_packet(s->rec, v->d, v->n, EXT, s->now + s->c.clock_receiver_us);
            else
            {
                WrtcRtcpReader l;
                WrtcRtcpPacket p;
                wrtc_rtcp_reader(&l, v->d, v->n);
                while (wrtc_rtcp_next(&l, &p) == 1)
                    if (p.type == WRTC_RTCP_RTPFB && p.fmt == 15)
                    {
                        /* invariante: com a fila esvaziando (o que o feedback acabou de mostrar), a taxa nao sobe */
                        uint32_t before = wrtc_control_rate(s->ctl);
                        wrtc_control_twcc(s->ctl, &p, s->now);
                        if (wrtc_control_signal(s->ctl) == WRTC_SIGNAL_DRAINING) { s->draining++; if (wrtc_control_rate(s->ctl) > before) s->rose_draining++; }
                        long long q = wrtc_control_counters(s->ctl)->drops_delay;
                        if (q > s->drops_before && s->c.n_fases > 1 && s->now >= s->c.fases[0].ate_us && s->now < s->c.fases[0].ate_us + 2 * SEG)
                            s->drops_in_2s += (int)(q - s->drops_before);
                        s->drops_before = q;
                    }
            }
            v->n = 0;
        }
        /* feedback do receptor */
        if (wrtc_twcc_receiver_deadline(s->rec, s->now + deviation) <= s->now + deviation)
        {
            WrtcRtcpWriter w;
            wrtc_rtcp_writer(&w, b, sizeof b);
            if (wrtc_twcc_receiver_rtcp(s->rec, s->now + deviation, &w, 0) > 0 && !erased(s)) flies(s, 1, b, w.n, s->now + s->c.delay_return_us);
        }
        if (s->now >= s->next_frame) { cc_frame(s); s->next_frame += 33333; }
        if (s->c.competing_bps && s->now >= s->next_competing)
        {
            if (s->now >= s->c.competing_ini_us && s->now < s->c.competing_end_us) competitor(s);
            s->next_competing = s->now < s->c.competing_ini_us ? s->c.competing_ini_us
                                : s->next_competing + (uint64_t)1200 * 8u * SEG / s->c.competing_bps;
            if (s->next_competing >= s->c.competing_end_us) s->next_competing = s->c.length_us;
        }
        wrtc_pacer_rate(s->rit, wrtc_control_rate(s->ctl));
        int m;
        while ((m = wrtc_pacer_next(s->rit, s->now, b, sizeof b, NULL)) > 0)
        {
            wrtc_control_send(s->ctl, b, (size_t)m, s->now);
            bottleneck(s, b, (size_t)m);
        }
        if (s->c.probe && wrtc_control_probe(s->ctl, s->now))
        {
            /* a sonda: 5 pacotes de 1100 bytes de uma vez, fora do ritmo */
            static const uint8_t zero2[2] = { 0, 0 };
            uint8_t payload[1100];
            memset(payload, 0x55, sizeof payload);
            for (int k2 = 0; k2 < 5; k2++)
            {
                WrtcRtp x;
                memset(&x, 0, sizeof x);
                x.pt = 97;
                x.seq = s->seq_probe++;
                x.ssrc = 0xC0C0;
                wrtc_rtp_put_ext(&x, EXT, zero2, 2);
                x.payload = payload;
                x.n_payload = sizeof payload;
                int n = wrtc_rtp_write(&x, b, sizeof b);
                if (n > 0 && wrtc_control_send_probe(s->ctl, b, (size_t)n, s->now) >= 0) bottleneck(s, b, (size_t)n);
            }
        }
        if (s->now >= s->next_point)
        {
            if (s->n_p < MAX_PONTOS)
            {
                Point* p = &s->p[s->n_p++];
                p->t = s->now;
                p->rate = wrtc_control_rate(s->ctl);
                p->received_rate = wrtc_control_received(s->ctl);
                p->queue_us = s->free_in > s->now ? (uint32_t)(s->free_in - s->now) : 0;
                p->rose = wrtc_control_counters(s->ctl)->probes_rose;
                p->probes = wrtc_control_counters(s->ctl)->probes;
            }
            s->next_point += 100 * MS;
        }
    }
}

/* Taxa no instante t (o ponto mais perto). */
static uint32_t rate_in(const CcSim* s, uint64_t t)
{
    int i = (int)(t / (100 * MS));
    if (i >= s->n_p) i = s->n_p - 1;
    return i >= 0 ? s->p[i].rate : 0;
}

static uint32_t smaller_rate(const CcSim* s, uint64_t from, uint64_t ate)
{
    uint32_t m = UINT32_MAX;
    for (int i = 0; i < s->n_p; i++) if (s->p[i].t >= from && s->p[i].t < ate && s->p[i].rate < m) m = s->p[i].rate;
    return m == UINT32_MAX ? 0 : m;
}

/* Primeiro instante a partir de 'de' com a taxa em 'alvo' ou mais (UINT64_MAX = nunca). */
static uint64_t arrives_a(const CcSim* s, uint64_t from, uint32_t target)
{
    for (int i = 0; i < s->n_p; i++) if (s->p[i].t >= from && s->p[i].rate >= target) return s->p[i].t;
    return UINT64_MAX;
}

static uint32_t larger_queue(const CcSim* s, uint64_t from, uint64_t ate)
{
    uint32_t m = 0;
    for (int i = 0; i < s->n_p; i++) if (s->p[i].t >= from && s->p[i].t < ate && s->p[i].queue_us > m) m = s->p[i].queue_us;
    return m;
}

/* Maior subida da taxa em 1 s, relativa, a partir de 'de'. */
static double larger_rise(const CcSim* s, uint64_t from, uint64_t ate)
{
    double m = 0;
    for (int i = 0; i + 10 < s->n_p; i++)
    {
        if (s->p[i].t < from || s->p[i + 10].t > ate || !s->p[i].rate) continue;
        double r = (double)s->p[i + 10].rate / s->p[i].rate - 1.0;
        if (r > m) m = r;
    }
    return m;
}

static void cc_series(const CcSim* s, const char* name)
{
    if (!verbose()) return;
    printf("  %s (rate kbps / queue ms every second):", name);
    for (int i = 0; i < s->n_p; i += 10) printf(" %u/%u", s->p[i].rate / 1000, s->p[i].queue_us / 1000);
    const WrtcControlCounters* ct = wrtc_control_counters(s->ctl);
    printf("\n    overloads %lld, delay drops %lld, loss drops %lld, bottleneck discards %lld, random losses %lld, threshold %.1f ms\n",
           ct->overloads, ct->drops_delay, ct->drops_loss, s->discards_queue, s->losses, wrtc_control_threshold(s->ctl));
}

void test_cc_reduz_fast(TestResult* r)
{
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 20 * SEG; c.fases[0].capacity_bps = 2000000;
    c.fases[1].ate_us = 35 * SEG; c.fases[1].capacity_bps = 1000000;
    c.fases[2].ate_us = 80 * SEG; c.fases[2].capacity_bps = 2000000;
    c.n_fases = 3;
    c.delay_us = 25000;
    c.length_us = 80 * SEG;
    c.rate_initial = 1000000;
    c.rate_max = 5000000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "2 -> 1 -> 2 Mbps");
    uint32_t t19 = rate_in(s, 19 * SEG), t22 = rate_in(s, 22 * SEG), t34 = rate_in(s, 34 * SEG), t79 = rate_in(s, 79 * SEG);
    uint32_t queue_crash = larger_queue(s, 23 * SEG, 35 * SEG);
    double rise = larger_rise(s, 37 * SEG, 80 * SEG);
    long long drops = wrtc_control_counters(s->ctl)->drops_delay;
    int esv = s->draining, rose = s->rose_draining;
    cc_destroy(s);
    T_ASSERT(r, esv > 0 && rose == 0, "the rate went up in %d of %d feedbacks while the queue drained", rose, esv);
    T_ASSERT(r, t19 >= 1300000 && t19 <= 2300000, "at 19 s the rate was %u (capacity 2 Mbps)", t19);
    T_ASSERT(r, t22 <= 1100000, "2 s after capacity fell to 1 Mbps the rate was still %u", t22);
    T_ASSERT(r, t34 >= 600000 && t34 <= 1200000 && queue_crash < 300000, "with 1 Mbps: rate %u, queue up to %u us", t34, queue_crash);
    T_ASSERT(r, rise <= 0.15, "went up %.0f%% in 1 s after capacity came back (limit 15%%)", rise * 100);
    T_ASSERT(r, t79 >= 1500000, "at 79 s the rate only came back to %u (capacity 2 Mbps)", t79);
    T_ASSERT(r, drops > 0, "no drop from the delay");
}

static void body_rtt_high(TestResult* r, uint32_t delay_us, uint32_t variation_us, const char* name)
{
    CcConfig c;
    memset(&c, 0, sizeof c);
    /* o relogio do receptor da a volta dos 24 bits da referencia (64 ms x 2^24) aos 5 s */
    c.clock_receiver_us = ((uint64_t)64000 << 24) - 5 * SEG;
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 6000000;
    c.n_fases = 1;
    c.delay_us = delay_us;
    c.variation_us = variation_us;
    c.length_us = 40 * SEG;
    c.rate_initial = 1000000;
    c.rate_max = 5000000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, name);
    uint32_t end = rate_in(s, 39 * SEG);
    const WrtcControlCounters* ct = wrtc_control_counters(s->ctl);
    long long drops = ct->drops_delay + ct->drops_loss;
    cc_destroy(s);
    T_ASSERT(r, end >= 4000000, "%s: after 40 s the rate only reached %u (capacity 6 Mbps, maximum 5)", name, end);
    T_ASSERT(r, drops <= (variation_us ? 1 : 0), "%s: %lld drops without queue or loss", name, drops);
}

void test_cc_rtt_high(TestResult* r)
{
    t_start(r);
    body_rtt_high(r, 150000, 0, "RTT 300 ms");
    if (!r->ok) return;
    body_rtt_high(r, 500000, 0, "RTT 1 s");
    if (!r->ok) return;
    body_rtt_high(r, 150000, 5000, "300 ms RTT with 5 ms jitter");
}

void test_cc_traffic_competing(TestResult* r)
{
    /* A5 (pendencia 4.6): enlace de 3 Mbps; de 20 s a 40 s outro fluxo, fixo em 1,5 Mbps, divide o
     * gargalo. A fonte usa toda a taxa que o controle da (nao e limitada pela aplicacao). A taxa tem
     * de ceder (perto do que sobra, 1,5 Mbps) sem afundar nem deixar a fila crescer, e voltar
     * quando o concorrente sai -- o "se adapta e volta" da 4.8, agora com concorrencia. */
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 70 * SEG; c.fases[0].capacity_bps = 3000000;
    c.n_fases = 1;
    c.delay_us = 25000;
    c.length_us = 70 * SEG;
    c.rate_initial = 1000000;
    c.rate_max = 5000000;
    c.competing_bps = 1500000;
    c.competing_ini_us = 20 * SEG;
    c.competing_end_us = 40 * SEG;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "3 Mbps with 1.5 Mbps competing from 20 to 40 s");
    uint32_t t19 = rate_in(s, 19 * SEG), t25 = rate_in(s, 25 * SEG), t39 = rate_in(s, 39 * SEG), t69 = rate_in(s, 69 * SEG);
    uint32_t smallest = smaller_rate(s, 22 * SEG, 40 * SEG), queue = larger_queue(s, 25 * SEG, 40 * SEG);
    uint64_t voltou = arrives_a(s, 40 * SEG, 2200000);
    long long conc = s->competitors, conc_desc = s->competing_dropped;
    cc_destroy(s);
    printf("Congestion.CompetingTraffic: 19 s %u, 25 s %u, 39 s %u, 69 s %u; lowest with competitor %u, queue up to %u us;"
           "came back to 2.2 Mbps %.1f s later; competitor %lld packets (%lld discarded)\n",
           t19, t25, t39, t69, smallest, queue, voltou == UINT64_MAX ? -1.0 : (double)(voltou - 40 * SEG) / SEG, conc, conc_desc);
    T_ASSERT(r, t19 >= 2000000, "without competitor, at 19 s the rate was %u (3 Mbps link)", t19);
    T_ASSERT(r, t25 <= 1900000 && t39 <= 1900000, "with the 1.5 Mbps competitor the rate should yield (25 s %u, 39 s %u)", t25, t39);
    T_ASSERT(r, smallest >= 700000, "with the competitor the rate sank to %u (1.5 Mbps remain)", smallest);
    T_ASSERT(r, queue < 300000, "the queue reached %u us with the competitor", queue);
    T_ASSERT(r, voltou != UINT64_MAX && voltou - 40 * SEG <= 20 * SEG && t69 >= 2000000,
             "after the competitor leaves, the rate should come back (2.2 Mbps in %.1f s; 69 s %u)", voltou == UINT64_MAX ? -1.0 : (double)(voltou - 40 * SEG) / SEG, t69);
}

void test_cc_limited(TestResult* r)
{
    /* fonte presa em 300 kbps num enlace de 10 Mbps: a estimativa nao sobe alem do que o trafego
     * confirma (1,5 x o recebido + 10 kbps); se subisse, a primeira rajada do codificador inundaria */
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 10000000;
    c.n_fases = 1;
    c.delay_us = 20000;
    c.length_us = 20 * SEG;
    c.rate_initial = 300000;
    c.rate_max = 5000000;
    c.source_fixed_bps = 300000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "source stuck at 300 kbps");
    uint32_t largest = 0, rec = wrtc_control_received(s->ctl);
    for (int i = 0; i < s->n_p; i++) if (s->p[i].rate > largest) largest = s->p[i].rate;
    cc_destroy(s);
    T_ASSERT(r, largest <= 500000, "the estimate rose to %u with the source stuck at 300 kbps (received %u)", largest, rec);
    T_ASSERT(r, rec >= 250000 && rec <= 400000, "measured received rate %u (300 kbps source)", rec);
}

void test_cc_variation(TestResult* r)
{
    /* atraso que varia +-20 ms pacote a pacote, sem fila nem perda: o limiar adaptativo sobe e a
     * sobrecarga precisa de confirmacao; a taxa nao pode ficar caindo a toa */
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 6000000;
    c.n_fases = 1;
    c.delay_us = 50000;
    c.variation_us = 20000;
    c.seed = 4;
    c.length_us = 40 * SEG;
    c.rate_initial = 1000000;
    c.rate_max = 5000000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "+-20 ms jitter without queue");
    uint32_t end = rate_in(s, 39 * SEG);
    long long drops = wrtc_control_counters(s->ctl)->drops_delay;
    double threshold = wrtc_control_threshold(s->ctl);
    cc_destroy(s);
    T_ASSERT(r, drops <= 3 && end >= 3000000, "%lld drops and final rate %u with jitter without queue (threshold %.1f ms)", drops, end, threshold);
}

void test_cc_crash_big(TestResult* r)
{
    /* a capacidade cai de 4 para 1 Mbps com RTT de 300 ms: a primeira queda ja vai perto do que
     * passa (85% do recebido), e as seguintes respeitam o intervalo (uma por RTT, ate 200 ms): nem
     * demora nem afunda abaixo da capacidade */
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 15 * SEG; c.fases[0].capacity_bps = 4000000;
    c.fases[1].ate_us = 60 * SEG; c.fases[1].capacity_bps = 1000000;
    c.n_fases = 2;
    c.delay_us = 150000;
    c.length_us = 25 * SEG;
    c.rate_initial = 3500000;
    c.rate_max = 3500000;
    c.queue_max_ms = 2000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "4 -> 1 Mbps with 300 ms RTT");
    uint32_t smallest = UINT32_MAX, t17 = rate_in(s, 17 * SEG);
    for (int i = 0; i < s->n_p; i++) if (s->p[i].t >= 15 * SEG && s->p[i].rate < smallest) smallest = s->p[i].rate;
    int drops_2s = s->drops_in_2s;
    cc_destroy(s);
    T_ASSERT(r, t17 <= 1300000, "2 s after the drop to 1 Mbps the rate was still %u", t17);
    T_ASSERT(r, smallest >= 550000, "the rate sank to %u (capacity 1 Mbps)", smallest);
    T_ASSERT(r, drops_2s <= 8, "%d drops in the next 2 s (at most one every 200 ms)", drops_2s);
}

void test_cc_return_reference(TestResult* r)
{
    /* o relogio do outro lado passa pela volta dos 24 bits da referencia (64 ms x 2^24) bem quando a
     * fonte dobra de 1 para 2 Mbps: a taxa recebida medida acompanha (o tempo e desenrolado) */
    uint8_t p[1300], payload[1200], b[1500];
    static const uint8_t zero2[2] = { 0, 0 };
    t_start(r);
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    WrtcControl* ctl = wrtc_control_create(&cc);
    WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(NULL);
    T_ASSERT(r, ctl && rec, "criacao");
    const uint64_t run_loop = (uint64_t)64000 << 24, deviation = run_loop - 3 * SEG;
    memset(payload, 0x55, sizeof payload);
    uint16_t seq = 0;
    uint32_t before = 0, right_after = 0;
    int64_t due = 0;
    for (uint64_t t = 0; t < 6 * SEG; t += 10000)
    {
        uint32_t bps = t < 3 * SEG ? 1000000 : 2000000;
        due += bps / 8 / 100;                              /* bytes a cada 10 ms */
        for (; due >= 1000; due -= 1000)
        {
            WrtcRtp x;
            memset(&x, 0, sizeof x);
            x.pt = 96; x.seq = seq++; x.ssrc = 7;
            wrtc_rtp_put_ext(&x, EXT, zero2, 2);
            x.payload = payload;
            x.n_payload = 1000 - 20;                            /* 1000 bytes com cabecalho e extensao */
            int m = wrtc_rtp_write(&x, p, sizeof p);
            wrtc_control_send(ctl, p, (size_t)m, t);
            wrtc_twcc_receiver_packet(rec, p, (size_t)m, EXT, t + 20000 + deviation);
        }
        if (t % 100000 == 0)
        {
            WrtcRtcpWriter w;
            WrtcRtcpReader l;
            WrtcRtcpPacket pk;
            wrtc_rtcp_writer(&w, b, sizeof b);
            wrtc_twcc_receiver_rtcp(rec, t + 20000 + deviation, &w, 1);
            wrtc_rtcp_reader(&l, b, w.n);
            while (wrtc_rtcp_next(&l, &pk) == 1) wrtc_control_twcc(ctl, &pk, t + 40000);
        }
        if (t == 2900000) before = wrtc_control_received(ctl);
        if (t == 3300000) right_after = wrtc_control_received(ctl);   /* 300 ms depois: ja subindo */
    }
    uint32_t after = wrtc_control_received(ctl);
    if (verbose()) printf("  reference wrap: received %u before (1 Mbps) and %u after (2 Mbps)\n", before, after);
    wrtc_control_destroy(ctl);
    wrtc_twcc_receiver_destroy(rec);
    T_ASSERT(r, before > 900000 && before < 1150000, "before the wrap: received %u (1 Mbps source)", before);
    T_ASSERT(r, right_after > 1400000, "300 ms after the wrap the received one was still %u (without unwrapping time, it stalls for 500 ms)", right_after);
    T_ASSERT(r, after > 1800000 && after < 2250000, "3 s after the wrap: received %u (2 Mbps source)", after);
}

void test_cc_peaks(TestResult* r)
{
    /* o enlace trava 40 ms a cada segundo (Wi-Fi ou LTE retransmitindo) e depois esvazia rapido:
     * pico de atraso isolado, sem congestionamento; a taxa nao pode desabar a cada pico (medido:
     * 2,7 Mbps no fim e 5 quedas em 40 s) */
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 8000000;
    c.n_fases = 1;
    c.delay_us = 40000;
    c.pause_each_us = 1000000;
    c.pause_us = 40000;
    c.length_us = 40 * SEG;
    c.rate_initial = 1000000;
    c.rate_max = 5000000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    cc_series(s, "40 ms stalls every second");
    uint32_t end = rate_in(s, 39 * SEG);
    long long drops = wrtc_control_counters(s->ctl)->drops_delay, over = wrtc_control_counters(s->ctl)->overloads;
    cc_destroy(s);
    if (verbose()) printf("  spikes: final rate %u, %lld overloads, %lld drops\n", end, over, drops);
    T_ASSERT(r, end >= 2000000 && drops <= 8, "40 ms stalls: final rate %u, %lld drops in 40 s", end, drops);
}

void test_cc_loss(TestResult* r)
{
    t_start(r);
    for (int high = 0; high < 2; high++)
    {
        CcConfig c;
        memset(&c, 0, sizeof c);
        c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 20000000;
        c.n_fases = 1;
        c.delay_us = 20000;
        c.loss_pm = high ? 0 : 10;
        c.loss_each = high ? 6 : 0;                         /* 16,7% exatos: acima de 10%, nunca acima de 20% */
        c.seed = 9;
        c.length_us = 20 * SEG;
        c.rate_initial = 1000000;
        c.rate_max = 5000000;
        CcSim* s = cc_create(&c);
        T_ASSERT(r, s != NULL, "simulacao");
        cc_run(s);
        cc_series(s, high ? "1 in 6 loss" : "1% loss");
        uint32_t end = rate_in(s, 19 * SEG);
        long long qp = wrtc_control_counters(s->ctl)->drops_loss;
        cc_destroy(s);
        if (high) T_ASSERT(r, end < 700000 && qp > 0, "1 in 6 loss: the rate stayed at %u (%lld loss drops)", end, qp);
        else T_ASSERT(r, end >= 3000000 && qp == 0, "1%% loss: the rate stayed at %u (%lld loss drops)", end, qp);
    }
}

void test_cc_blackout(TestResult* r)
{
    /* rede de radio (6.8): o enlace cai 1,5 s (os dois sentidos) aos 8 s, com 5 Mbit/s de
     * capacidade. Contando toda perda (como o libwebrtc), a janela da volta tem ~100% de perda e a
     * taxa cai a metade. Com ignora_apagao_ms = 500, os perdidos seguidos do apagao saem da conta:
     * nenhuma queda por perda e a taxa da volta fica perto da de antes. Perda espalhada (1 em 6)
     * continua sendo congestionamento */
    t_start(r);
    uint32_t before[3] = { 0 }, after[3] = { 0 }, end2 = 0;
    long long qp[3] = { 0 }, ap[3] = { 0 }, pa[3] = { 0 };
    for (int k = 0; k < 3; k++)
    {
        CcConfig c;
        memset(&c, 0, sizeof c);
        c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 5000000;
        c.n_fases = 1;
        c.delay_us = 30000;
        c.seed = 11;
        c.length_us = 14 * SEG;
        c.rate_initial = 1000000;
        c.rate_max = 4000000;
        c.blackout_ini_us = 8 * SEG;
        c.blackout_us = k == 2 ? 0 : 1500 * MS;
        c.loss_each = k == 2 ? 6 : 0;
        c.ignore_blackout_ms = k ? 500 : 0;
        CcSim* s = cc_create(&c);
        T_ASSERT(r, s != NULL, "simulacao");
        cc_run(s);
        cc_series(s, k == 0 ? "blackout counted" : k == 1 ? "blackout ignored" : "1 in 6 loss, ignoring blackout");
        const WrtcControlCounters* ct = wrtc_control_counters(s->ctl);
        before[k] = rate_in(s, 7900 * MS);
        after[k] = smaller_rate(s, 9500 * MS, 11 * SEG);         /* a menor na volta (depois ela sobe de novo) */
        if (k == 2) end2 = rate_in(s, 13 * SEG);
        qp[k] = ct->drops_loss;
        ap[k] = ct->blackouts;
        pa[k] = ct->lost_blackout;
        cc_destroy(s);
    }
    if (verbose()) printf("  rate before/after (kbit/s): counted %u/%u, ignored %u/%u; blackouts %lld (%lld lost)\n", before[0] / 1000, after[0] / 1000,
                          before[1] / 1000, after[1] / 1000, ap[1], pa[1]);
    T_ASSERT(r, qp[0] > 0 && after[0] < before[0] * 0.75, "blackout counted: %lld loss drops, rate %u -> %u on return (expected to fall)", qp[0], before[0], after[0]);
    T_ASSERT(r, qp[1] == 0 && ap[1] == 1 && pa[1] > 100 && after[1] >= before[1] * 0.95,
             "blackout ignored: %lld loss drops, %lld blackouts (%lld lost), rate %u -> %u on return (expected not to fall)", qp[1], ap[1], pa[1], before[1], after[1]);
    T_ASSERT(r, qp[2] > 0 && ap[2] == 0 && end2 < 1000000, "1 in 6 loss ignoring blackout: %lld loss drops, %lld blackouts, rate at the end %u", qp[2], ap[2], end2);
}

void test_cc_probe(TestResult* r)
{
    /* rede de radio (6.8): 4 Mbit/s, 400 kbit/s dos 8 aos 18 s, 4 Mbit/s de novo; a fonte segue a
     * taxa. Sem sonda, depois da banda estreita a taxa sobe 8% por segundo (e um pacote por RTT perto
     * da capacidade ja vista): leva mais de 10 s para voltar a 80% da de antes. Com a sonda (5
     * pacotes de uma vez a cada 1, 2 e 4 s depois da queda), volta em ate 6 s depois que a banda
     * volta; na fase estreita a sonda acrescenta no maximo 150 ms a fila do gargalo, nao sobe a
     * taxa (a capacidade que ela ve ali e o proprio gargalo) e sai no maximo 4 vezes em 10 s (a
     * espera dobra: 1, 2 e 4 s) */
    t_start(r);
    uint32_t before[2] = { 0 };
    uint64_t run_loop[2] = { 0 };
    uint32_t queue[2] = { 0 };
    long long probes[2] = { 0 }, rose[2] = { 0 }, rose_estreito[2] = { 0 }, probes_estreito[2] = { 0 };
    for (int k = 0; k < 2; k++)
    {
        CcConfig c;
        memset(&c, 0, sizeof c);
        c.fases[0].ate_us = 8 * SEG;  c.fases[0].capacity_bps = 4000000;
        c.fases[1].ate_us = 18 * SEG; c.fases[1].capacity_bps = 400000;
        c.fases[2].ate_us = 60 * SEG; c.fases[2].capacity_bps = 4000000;
        c.n_fases = 3;
        c.delay_us = 30000;
        c.seed = 21;
        c.length_us = 40 * SEG;
        c.rate_initial = 2000000;
        c.rate_max = 4000000;
        c.probe = k;
        CcSim* s = cc_create(&c);
        T_ASSERT(r, s != NULL, "simulacao");
        cc_run(s);
        cc_series(s, k ? "with probe" : "without probe");
        const WrtcControlCounters* ct = wrtc_control_counters(s->ctl);
        before[k] = rate_in(s, 7900 * MS);
        uint64_t t = arrives_a(s, 18 * SEG, before[k] / 5u * 4u);
        run_loop[k] = t == UINT64_MAX ? UINT64_MAX : t - 18 * SEG;
        queue[k] = larger_queue(s, 10 * SEG, 18 * SEG);
        probes[k] = ct->probes;
        rose[k] = ct->probes_rose;
        int i18 = (int)(17900 * MS / (100 * MS));
        rose_estreito[k] = i18 < s->n_p ? s->p[i18].rose : -1;
        int i8 = (int)(8 * SEG / (100 * MS));
        probes_estreito[k] = i18 < s->n_p ? s->p[i18].probes - s->p[i8].probes : -1;
        if (verbose()) printf("  %s: before %u kbit/s, back to 80%% in %.1f s, largest queue on the narrow band %u ms, probes %lld (went up %lld), last %u kbit/s\n",
                              k ? "with probe" : "without probe", before[k] / 1000, run_loop[k] == UINT64_MAX ? -1.0 : (double)run_loop[k] / 1e6, queue[k] / 1000, probes[k],
                              rose[k], ct->last_probe_bps / 1000);
        cc_destroy(s);
    }
    T_ASSERT(r, probes[0] == 0 && (run_loop[0] == UINT64_MAX || run_loop[0] > 10 * SEG), "without probe: %lld probes, back in %.1f s (expected more than 10 s)", probes[0],
             run_loop[0] == UINT64_MAX ? -1.0 : (double)run_loop[0] / 1e6);
    T_ASSERT(r, rose[1] >= 1 && run_loop[1] <= 6 * SEG, "with probe: %lld probes, %lld went up, back in %.1f s (expected up to 6 s)", probes[1], rose[1],
             run_loop[1] == UINT64_MAX ? -1.0 : (double)run_loop[1] / 1e6);
    T_ASSERT(r, queue[1] <= queue[0] + 150000u, "the probe filled the bottleneck queue: %u ms with, %u ms without", queue[1] / 1000, queue[0] / 1000);
    T_ASSERT(r, rose_estreito[1] == 0, "%lld probes raised the rate while still on the narrow band (partial capacity does not count)", rose_estreito[1]);
    T_ASSERT(r, probes_estreito[1] >= 2 && probes_estreito[1] <= 4, "%lld probes in the 10 s of narrow band (expected 2 to 4: the wait doubles up to 4 s)", probes_estreito[1]);
}

void test_cc_remb(TestResult* r)
{
    t_start(r);
    /* com TWCC num enlace folgado, o REMB do outro lado e teto */
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 20000000;
    c.n_fases = 1;
    c.delay_us = 20000;
    c.length_us = 15 * SEG;
    c.rate_initial = 500000;
    c.rate_max = 5000000;
    c.remb = 800000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    cc_run(s);
    uint32_t largest = 0;
    for (int i = 0; i < s->n_p; i++) if (s->p[i].rate > largest) largest = s->p[i].rate;
    uint32_t end = rate_in(s, 14 * SEG);
    cc_destroy(s);
    T_ASSERT(r, largest <= 800000 && end == 800000, "with an 800 kbps REMB the rate went up to %u (at the end %u)", largest, end);
    /* sem TWCC: o REMB e a estimativa; a perda do RR corta e depois deixa voltar ate o REMB */
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.rate_initial = 300000;
    WrtcControl* ctl = wrtc_control_create(&cc);
    T_ASSERT(r, ctl != NULL, "controle");
    wrtc_control_remb(ctl, 1500000, 0);
    uint32_t a = wrtc_control_rate(ctl);
    wrtc_control_rr(ctl, 77, 1 * SEG);                       /* 30% */
    uint32_t b = wrtc_control_rate(ctl);
    for (int i = 2; i < 40; i++) wrtc_control_rr(ctl, 0, (uint64_t)i * SEG);
    uint32_t d = wrtc_control_rate(ctl);
    wrtc_control_destroy(ctl);
    T_ASSERT(r, a == 1500000 && b < 1300000 && b > 1100000 && d == 1500000, "without TWCC: REMB %u, with 30%% loss %u, then %u", a, b, d);
}

void test_cc_late(TestResult* r)
{
    /* o mesmo pacote informado perdido e depois recebido conta uma vez em cada coisa */
    uint8_t b[1500];
    static const uint8_t zero2[2] = { 0, 0 };
    t_start(r);
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    WrtcControl* ctl = wrtc_control_create(&cc);
    WrtcTwccReceiverConfig tc;
    memset(&tc, 0, sizeof tc);
    WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(&tc);
    int error = !ctl || !rec;
    for (int i = 0; !error && i < 30; i++)
    {
        WrtcRtp x;
        memset(&x, 0, sizeof x);
        x.pt = 96; x.seq = (uint16_t)i; x.ssrc = 1;
        wrtc_rtp_put_ext(&x, EXT, zero2, 2);
        x.payload = b; x.n_payload = 1000;
        uint8_t p[1100];
        int m = wrtc_rtp_write(&x, p, sizeof p);
        wrtc_control_send(ctl, p, (size_t)m, (uint64_t)i * 1000);
        if (i != 10) wrtc_twcc_receiver_packet(rec, p, (size_t)m, EXT, 50000 + (uint64_t)i * 1000);
    }
    WrtcRtcpWriter w;
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    for (int run_loop = 0; !error && run_loop < 2; run_loop++)
    {
        if (run_loop) wrtc_twcc_receiver_arrival(rec, 10, 90000);   /* o 10 chega atrasado */
        wrtc_rtcp_writer(&w, b, sizeof b);
        if (wrtc_twcc_receiver_rtcp(rec, 100000, &w, 1) != 1) { error = 2; break; }
        wrtc_rtcp_reader(&l, b, w.n);
        if (wrtc_rtcp_next(&l, &p) != 1 || wrtc_control_twcc(ctl, &p, 100000 + (uint64_t)run_loop * 1000) < 0) error = 3;
    }
    const WrtcControlCounters* ct = ctl ? wrtc_control_counters(ctl) : NULL;
    long long inf = ct ? ct->reported_count : 0, lostCount = ct ? ct->lost_count : 0, atr = ct ? ct->late_count : 0;
    wrtc_control_destroy(ctl);
    wrtc_twcc_receiver_destroy(rec);
    T_ASSERT(r, !error, "step %d", error);
    /* informado perdido e depois recebido: e um atrasado, nao uma perda (a reordenacao nao corta a taxa) */
    T_ASSERT(r, inf == 30 && lostCount == 0 && atr == 1, "%lld reported (expected 30), %lld lost (expected 0), %lld late (expected 1)", inf, lostCount, atr);
}

void test_cc_gap_big(TestResult* r)
{
    /* corte de 3000 pacotes (mais que os 400 de um feedback): 100 chegam, 3000 se perdem, 100
     * chegam. O feedback continua saindo: o composto cobre os 3200 (os 3000 em feedbacks so de
     * perdidos) e o controle conta 3000 perdidos; depois, mais 50 chegam e o proximo feedback sai
     * normal. Antes da correcao, o gerador parava no buraco e nada mais saia */
    static uint8_t b[16384];
    static const uint8_t zero2[2] = { 0, 0 };
    t_start(r);
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    WrtcControl* ctl = wrtc_control_create(&cc);
    WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(NULL);
    int error = !ctl || !rec, packets[2] = { 0, 0 };
    uint64_t t = 0;
    for (int fase = 0; fase < 2 && !error; fase++)
    {
        int n = fase ? 50 : 3200;
        for (int i = 0; i < n; i++, t += 2000)
        {
            WrtcRtp x;
            uint8_t payload[200], p[300];
            memset(&x, 0, sizeof x);
            memset(payload, 0, sizeof payload);
            x.pt = 96; x.seq = (uint16_t)(t / 2000); x.ssrc = 1;
            wrtc_rtp_put_ext(&x, EXT, zero2, 2);
            x.payload = payload; x.n_payload = sizeof payload;
            int m = wrtc_rtp_write(&x, p, sizeof p);
            wrtc_control_send(ctl, p, (size_t)m, t);
            int lost = !fase && i >= 100 && i < 3100;
            if (!lost) wrtc_twcc_receiver_packet(rec, p, (size_t)m, EXT, t + 20000);
        }
        WrtcRtcpWriter w;
        WrtcRtcpReader l;
        WrtcRtcpPacket pk;
        wrtc_rtcp_writer(&w, b, sizeof b);
        packets[fase] = wrtc_twcc_receiver_rtcp(rec, t + 30000, &w, 1);
        wrtc_rtcp_reader(&l, b, w.n);
        while (wrtc_rtcp_next(&l, &pk) == 1) if (wrtc_control_twcc(ctl, &pk, t + 30000) < 0) error = 2;
    }
    const WrtcControlCounters* ct = ctl ? wrtc_control_counters(ctl) : NULL;
    long long inf = ct ? ct->reported_count : 0, lostCount = ct ? ct->lost_count : 0;
    wrtc_control_destroy(ctl);
    wrtc_twcc_receiver_destroy(rec);
    T_ASSERT(r, !error, "step %d", error);
    T_ASSERT(r, packets[0] >= 8 && packets[1] >= 1, "feedbacks: %d after the gap (expected at least 8), %d after (expected at least 1)", packets[0], packets[1]);
    T_ASSERT(r, inf == 3250 && lostCount == 3000, "%lld reported (expected 3250), %lld lost (expected 3000)", inf, lostCount);
}

/* ================================================================== robustez e desempenho */

static uint32_t g_junk = 0x3C3Cu;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

void test_cc_corrupted(TestResult* r)
{
    uint8_t b[1500];
    t_start(r);
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT;
    WrtcControl* ctl = wrtc_control_create(&cc);
    WrtcTwccReceiver* rec = wrtc_twcc_receiver_create(NULL);
    T_ASSERT(r, ctl && rec, "criacao");
    int lidos = 0, out_of_window = 0;
    for (int i = 0; i < 20000; i++)
    {
        /* TWCC valido com conteudo sorteado (SEQ, estados, deltas, referencia), as vezes com bytes
         * estragados depois de escrito */
        static WrtcTwccPacket v[200];
        WrtcTwcc cab;
        cab.ssrc = garbage();
        cab.ssrc_media = garbage();
        cab.base_seq = (uint16_t)(i % 3 ? i * 3 + garbage() % 64 : garbage());
        cab.ref_time = (int32_t)(garbage() & 0xFFFFFF);
        cab.fb_count = (uint8_t)garbage();
        int ns = 1 + (int)(garbage() % 200);
        for (int k = 0; k < ns; k++)
        {
            v[k].symbol = (uint8_t)(garbage() % 3);
            v[k].delta = v[k].symbol == 1 ? (int16_t)(garbage() % 256) : v[k].symbol == 2 ? (int16_t)garbage() : 0;
        }
        WrtcRtcpWriter we;
        wrtc_rtcp_writer(&we, b, sizeof b);
        wrtc_rtcp_put_twcc(&we, &cab, v, ns);
        size_t n = we.n;
        if (i % 4 == 3) for (int k = 0; k < 3; k++) b[4 + garbage() % (n - 4)] ^= (uint8_t)(1 + garbage() % 255);
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        wrtc_rtcp_reader(&l, b, n);
        if (wrtc_rtcp_next(&l, &p) == 1 && wrtc_control_twcc(ctl, &p, (uint64_t)i * 1000) >= 0) lidos++;
        uint8_t q[64];
        for (int k = 0; k < 64; k++) q[k] = (uint8_t)garbage();
        q[0] = 0x90;
        wrtc_control_send(ctl, q, 12 + garbage() % 52, (uint64_t)i * 1000);
        wrtc_twcc_receiver_packet(rec, q, 12 + garbage() % 52, (uint8_t)(1 + garbage() % 14), (uint64_t)i * 1000);
        wrtc_twcc_receiver_arrival(rec, (uint16_t)garbage(), (uint64_t)garbage());
        uint8_t fb[1500];
        WrtcRtcpWriter w;
        wrtc_rtcp_writer(&w, fb, sizeof fb);
        wrtc_twcc_receiver_rtcp(rec, (uint64_t)i * 1000, &w, i % 7 == 0);
        if (w.error || (w.n && wrtc_rtcp_validate(fb, w.n) < 0)) out_of_window++;
        uint32_t t = wrtc_control_rate(ctl);
        if (t < 50000 || t > 10000000) out_of_window++;
    }
    wrtc_control_destroy(ctl);
    wrtc_twcc_receiver_destroy(rec);
    T_ASSERT(r, out_of_window == 0, "%d outputs out of expectation (invalid feedback or rate outside the limits)", out_of_window);
    T_ASSERT(r, lidos > 0, "no junk TWCC was read (the test did not exercise it)");
}

void test_cc_performance(TestResult* r)
{
    t_start(r);
    CcConfig c;
    memset(&c, 0, sizeof c);
    c.fases[0].ate_us = 60 * SEG; c.fases[0].capacity_bps = 3000000;
    c.n_fases = 1;
    c.delay_us = 30000;
    c.length_us = 30 * SEG;
    c.rate_initial = 2000000;
    c.rate_max = 5000000;
    CcSim* s = cc_create(&c);
    T_ASSERT(r, s != NULL, "simulacao");
    uint64_t t0 = wrtc_now_us();
    cc_run(s);
    uint64_t gasto = wrtc_now_us() - t0;
    long long packets = wrtc_control_counters(s->ctl)->sent;
    cc_destroy(s);
    double per = packets ? (double)gasto / (double)packets : 0;
    if (verbose()) printf("  30 s simulated in %.1f ms: %lld packets, %.2f us per packet (pacer, control, simulated bottleneck, receiver and feedback)\n",
                          (double)gasto / 1000.0, packets, per);
    T_ASSERT(r, per < 2000, "%.0f us per packet", per);
}
