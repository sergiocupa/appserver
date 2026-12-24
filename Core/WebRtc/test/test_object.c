//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Objeto (etapa 6.4): objetos sincronizados com o video pelo proprio RTP -- formato
//  (descritor S + pedaco, marcador no ultimo), cabecalho do objeto (tipo + referencia ao
//  quadro), perda de um pedaco, varios objetos no mesmo instante, prioridade no ritmo e
//  recuperacao por NACK/RTX passando pelo envio e pela recepcao de verdade.

#include "cases.h"
#include "media/wrtc_format.h"
#include "media/wrtc_pacer.h"
#include "media/wrtc_sender.h"
#include "media/wrtc_receiver.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "base/wrtc_bytes.h"
#include <string.h>
#include <stdlib.h>

#define LOAD 1200

typedef struct Packet { uint8_t c[LOAD]; int n, last; } Packet;

/* Empacota um objeto: devolve quantos pacotes (ou erro). */
static int packetize(const uint8_t* obj, size_t n, Packet* v, int max)
{
    WrtcPacketizer e;
    wrtc_packetizer_init(&e, WRTC_FMT_OBJECT, LOAD);
    int r = wrtc_packetizer_frame(&e, obj, n, 0);
    if (r != WRTC_OK) return r;
    int k = 0;
    for (;;)
    {
        if (k == max) return WRTC_ERROR_SUPPORT;
        int m = wrtc_packetizer_next(&e, v[k].c, LOAD, &v[k].last);
        if (m < 0) return m;
        if (m == 0) break;
        v[k].n = m;
        k++;
        if (v[k - 1].last) break;
    }
    return k;
}

static uint8_t* g_obj;    /* 64 KB + cabecalho */
static Packet* g_pac;     /* ate 64 pacotes */

static int prepare(void)
{
    if (!g_obj) g_obj = (uint8_t*)malloc(70000);
    if (!g_pac) g_pac = (Packet*)malloc(sizeof(Packet) * 64);
    return g_obj && g_pac;
}

void test_object_there_e_return(TestResult* r)
{
    /* objetos de 0 a 64 KB de dados: pedacos de tamanho parecido (diferenca <= 1), S so no
     * primeiro, marcador so no ultimo, quantidade = teto((n + 8) / 1199); o desempacotador
     * devolve o objeto inteiro, e o cabecalho devolve tipo e referencia ao quadro */
    static const size_t TAM[] = { 0, 1, 100, 1191, 1192, 5000, 65536 };
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    uint8_t* data = (uint8_t*)malloc(65536);
    T_ASSERT(r, data != NULL, "memory");
    for (int i = 0; i < 65536; i++) data[i] = (uint8_t)(i * 13 + (i >> 7));
    WrtcDepacketizer* d = wrtc_depacketizer_create(WRTC_FMT_OBJECT, 0);
    T_ASSERT(r, d != NULL, "create the depacketizer");
    uint16_t seq = 65530;                                     /* passa da volta do SEQ */
    for (size_t t = 0; t < sizeof TAM / sizeof TAM[0]; t++)
    {
        size_t n = TAM[t];
        int in = wrtc_object_build(WRTC_OBJECT_JSON, 0xABCD0000u + (uint32_t)t, data, n, g_obj, 70000);
        T_ASSERT(r, in == (int)(n + WRTC_OBJECT_HEADER), "build the %zu-byte object: %d", n, in);
        int k = packetize(g_obj, (size_t)in, g_pac, 64);
        int expected = (int)((n + WRTC_OBJECT_HEADER + (LOAD - 1) - 1) / (LOAD - 1));
        T_ASSERT(r, k == expected, "%zu bytes: %d packets, expected %d", n, k, expected);
        int smallest = LOAD, largest = 0, desc_ok = 1;
        for (int i = 0; i < k; i++)
        {
            int util = g_pac[i].n - 1;
            if (util < smallest) smallest = util;
            if (util > largest) largest = util;
            desc_ok &= g_pac[i].c[0] == (i == 0 ? 0x80 : 0x00) && g_pac[i].last == (i == k - 1);
        }
        T_ASSERT(r, desc_ok && largest - smallest <= 1, "%zu bytes: descriptors/marker %d, chunks from %d to %d", n, desc_ok, smallest, largest);
        WrtcFrame q;
        int delivered = 0;
        for (int i = 0; i < k; i++)
            if (wrtc_depacketizer_put(d, seq++, 1000u * (uint32_t)t, g_pac[i].last, g_pac[i].c, (size_t)g_pac[i].n, &q) == 1) delivered++;
        T_ASSERT(r, delivered == 1 && q.n == (size_t)in && memcmp(q.data, g_obj, (size_t)in) == 0, "%zu bytes: object delivered %d time(s), %zu bytes", n, delivered, q.n);
        uint8_t type = 0;
        uint32_t ref = 0;
        const uint8_t* od = NULL;
        size_t on = 0;
        T_ASSERT(r, wrtc_object_read(q.data, q.n, &type, &ref, &od, &on) == WRTC_OK && type == WRTC_OBJECT_JSON && ref == 0xABCD0000u + (uint32_t)t
                    && on == n && (!n || memcmp(od, data, n) == 0), "%zu bytes: header or data read wrong", n);
    }
    const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(d);
    long long broken_count = ct->broken_count, requests = ct->key_requests;
    wrtc_depacketizer_destroy(d);
    free(data);
    T_ASSERT(r, broken_count == 0 && requests == 0, "broken %lld, keyframe requests %lld (an object does not request keyframes)", broken_count, requests);
    uint8_t little[4];
    T_ASSERT(r, wrtc_format_clock(WRTC_FMT_OBJECT) == 90000 && wrtc_format_fragment(WRTC_FMT_OBJECT) && !wrtc_format_video(WRTC_FMT_OBJECT),
             "object: 90 kHz clock (that of the video it follows), fragments like video and is not video");
    T_ASSERT(r, wrtc_object_build(0, 0, "abc", 3, little, sizeof little) == WRTC_ERROR_SHORT, "object that does not fit: SHORT");
    T_ASSERT(r, wrtc_object_read(little, 7, NULL, NULL, NULL, NULL) == WRTC_ERROR_SHORT, "object smaller than the header: SHORT");
}

/* 3 objetos com o mesmo timestamp (1, 3 e 2 pedacos); 'fora' = indice global do pedaco perdido
 * (-1 = nenhum). Conta os inteiros de cada um e os entregues errados (pela metade ou trocados). */
static int same_instant(int out_of_window, int* integers, int* wrong)
{
    static const size_t TAM[] = { 50, 3000, 1500 };
    WrtcDepacketizer* d = wrtc_depacketizer_create(WRTC_FMT_OBJECT, 0);
    if (!d) return 0;
    uint16_t seq = 10;
    int g = 0;
    *wrong = 0;
    for (int o = 0; o < 3; o++)
    {
        uint8_t data[3000];
        memset(data, 'a' + o, sizeof data);
        int in = wrtc_object_build(WRTC_OBJECT_BINARY, 777, data, TAM[o], g_obj, 70000);
        int k = packetize(g_obj, (size_t)in, g_pac, 64);
        integers[o] = 0;
        for (int i = 0; i < k; i++, g++, seq++)
        {
            if (g == out_of_window) continue;
            WrtcFrame q;
            if (wrtc_depacketizer_put(d, seq, 5555u, g_pac[i].last, g_pac[i].c, (size_t)g_pac[i].n, &q) != 1) continue;
            const uint8_t* od;
            size_t on;
            if (wrtc_object_read(q.data, q.n, NULL, NULL, &od, &on) == WRTC_OK && on == TAM[o] && od[0] == 'a' + o && od[on - 1] == 'a' + o) integers[o]++;
            else (*wrong)++;
        }
    }
    wrtc_depacketizer_destroy(d);
    return 1;
}

void test_object_several_in_same_instant(TestResult* r)
{
    /* 3 objetos do mesmo quadro (mesmo timestamp), com 1, 3 e 2 pedacos: saem 3 objetos, cada um
     * inteiro e na ordem (o marcador separa um do outro). Perdido o ultimo pedaco do segundo (o
     * que tem o marcador), o primeiro pedaco do terceiro fecha o segundo como quebrado: saem o
     * primeiro e o terceiro, e nada pela metade */
    int v[3], wrong;
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    T_ASSERT(r, same_instant(-1, v, &wrong) && v[0] == 1 && v[1] == 1 && v[2] == 1 && wrong == 0,
             "without loss: %d %d %d (wrong %d), expected 1 1 1", v[0], v[1], v[2], wrong);
    T_ASSERT(r, same_instant(3, v, &wrong) && v[0] == 1 && v[1] == 0 && v[2] == 1 && wrong == 0,
             "lost the last chunk of the second: %d %d %d (wrong %d), expected 1 0 1", v[0], v[1], v[2], wrong);
}

/* 3 objetos de 3 pedacos (timestamps 100, 200, 300); 'fora' = indice global do pacote perdido.
 * 'entregues' conta os inteiros de cada objeto (pelo timestamp); *parciais, os entregues errados. */
static int sequence_with_loss(int out_of_window, int* deliveredCount, int* partial, long long* broken_count, long long* requests)
{
    WrtcDepacketizer* d = wrtc_depacketizer_create(WRTC_FMT_OBJECT, 0);
    if (!d) return 0;
    uint16_t seq = 100;
    int g = 0;
    deliveredCount[0] = deliveredCount[1] = deliveredCount[2] = 0;
    *partial = 0;
    for (int o = 0; o < 3; o++)
    {
        uint8_t data[3000];
        memset(data, o + 1, sizeof data);
        int in = wrtc_object_build(0, (uint32_t)o, data, sizeof data, g_obj, 70000);
        int k = packetize(g_obj, (size_t)in, g_pac, 64);
        for (int i = 0; i < k; i++, g++, seq++)
        {
            if (g == out_of_window) continue;
            WrtcFrame q;
            if (wrtc_depacketizer_put(d, seq, 100u * (uint32_t)(o + 1), g_pac[i].last, g_pac[i].c, (size_t)g_pac[i].n, &q) == 1)
            {
                int j = (int)(q.ts / 100u) - 1;
                if (j >= 0 && j < 3 && q.n == (size_t)in && memcmp(q.data, g_obj, (size_t)in) == 0) deliveredCount[j]++;
                else (*partial)++;                           /* pela metade ou trocado */
            }
        }
    }
    *broken_count = wrtc_depacketizer_counters(d)->broken_count;
    *requests = wrtc_depacketizer_counters(d)->key_requests + wrtc_depacketizer_request_keyframe(d);
    wrtc_depacketizer_destroy(d);
    return 1;
}

void test_object_chunk_lost(TestResult* r)
{
    /* perder o pedaco do meio, o ultimo (com o marcador) ou o primeiro (com o S) do segundo
     * objeto perde so aquele objeto: o primeiro e o terceiro chegam inteiros, nada e entregue
     * pela metade e nada pede quadro-chave */
    static const int OUTSIDE[] = { 4, 5, 3 };
    static const char* NAME[] = { "the middle one", "the last one", "the first one" };
    int e[3], partial;
    long long q, p;
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    for (int i = 0; i < 3; i++)
    {
        T_ASSERT(r, sequence_with_loss(OUTSIDE[i], e, &partial, &q, &p), "create");
        T_ASSERT(r, e[0] == 1 && e[1] == 0 && e[2] == 1 && partial == 0, "losing %s chunk: delivered %d %d %d, halfway %d (expected 1 0 1, 0)", NAME[i], e[0], e[1], e[2], partial);
        T_ASSERT(r, p == 0, "losing %s chunk: %lld keyframe request(s)", NAME[i], p);
    }
    T_ASSERT(r, sequence_with_loss(-1, e, &partial, &q, &p) && e[0] == 1 && e[1] == 1 && e[2] == 1 && q == 0 && partial == 0, "without loss: %d %d %d, broken %lld", e[0], e[1], e[2], q);
}

void test_object_corrupted_not_split(TestResult* r)
{
    /* 20 000 cargas sorteadas (descritor, tamanho, marcador, sequencia com lacunas): nada quebra;
     * descritor com bits reservados e malformado; o que sai tem sempre pelo menos o cabecalho */
    uint8_t c[LOAD];
    uint32_t s = 99;
    t_start(r);
    WrtcDepacketizer* d = wrtc_depacketizer_create(WRTC_FMT_OBJECT, 16384);
    T_ASSERT(r, d != NULL, "create");
    int left = 0, short_one = 0;
    uint16_t seq = 0;
    for (int i = 0; i < 20000; i++)
    {
        s = s * 1103515245u + 12345u;
        size_t n = (s >> 8) % 600;
        for (size_t k = 0; k < n; k++) { s = s * 1103515245u + 12345u; c[k] = (uint8_t)(s >> 16); }
        if (n && (s & 3)) c[0] &= 0x80;                       /* a maioria com descritor valido */
        seq = (uint16_t)(seq + ((s >> 3) % 7 == 0 ? 2 : 1));
        WrtcFrame q;
        int rr = wrtc_depacketizer_put(d, seq, (s >> 20) % 3, (int)((s >> 11) & 1), c, n, &q);
        if (rr == 1) { left++; if (q.n < 1) short_one++; }
    }
    long long malformed = wrtc_depacketizer_counters(d)->malformed;
    wrtc_depacketizer_destroy(d);
    T_ASSERT(r, malformed > 0, "descriptors with reserved bits should count as malformed");
    T_ASSERT(r, short_one == 0, "%d empty object(s) delivered", short_one);
    (void)left;
}

void test_object_priority_in_pacer(TestResult* r)
{
    /* com a taxa baixa e 20 pacotes de video na fila, 3 de objeto que chegam depois saem antes
     * do video ainda na fila (so o audio passa na frente deles) */
    uint8_t p[1300], buf[1300];
    t_start(r);
    WrtcPacerConfig rc;
    memset(&rc, 0, sizeof rc);
    rc.rate_bps = 100000;
    WrtcPacer* rt = wrtc_pacer_create(&rc);
    T_ASSERT(r, rt != NULL, "create the pacer");
    uint64_t now = 1000000;
    memset(p, 0, sizeof p);
    for (int i = 0; i < 20; i++) { p[0] = 'V'; p[1] = (uint8_t)i; wrtc_pacer_put(rt, p, 1200, WRTC_PACER_VIDEO, now); }
    for (int i = 0; i < 3; i++) { p[0] = 'O'; p[1] = (uint8_t)i; wrtc_pacer_put(rt, p, 300, WRTC_PACER_OBJECT, now); }
    p[0] = 'A'; wrtc_pacer_put(rt, p, 100, WRTC_PACER_AUDIO, now);
    char order[32];
    int n = 0, cls;
    while (n < 24 && now < 60000000u)
    {
        int k = wrtc_pacer_next(rt, now, buf, sizeof buf, &cls);
        if (k > 0) order[n++] = (char)buf[0];
        else now = wrtc_pacer_deadline(rt, now);
    }
    order[n] = 0;
    wrtc_pacer_destroy(rt);
    /* o primeiro video pode ja ter saido antes (o balde comeca vazio); depois: A, O, O, O */
    const char* a = strchr(order, 'A');
    const char* o3 = strrchr(order, 'O');
    int videos_before = 0;
    for (const char* x = order; x < o3; x++) videos_before += *x == 'V';
    T_ASSERT(r, n == 24 && a && o3 && a < strchr(order, 'O') && videos_before <= 1, "output order %s: audio, then objects, before the queued video", order);
}

/* Lado que manda e lado que recebe, ligados na mao, com um pacote perdido e o NACK de volta. */
void test_object_recovered_per_nack(TestResult* r)
{
    /* um objeto de 5 pedacos passa pelo envio (classe objeto, marcador no ultimo, relogio de 90
     * kHz) e pela recepcao de verdade; o 3o pedaco se perde, a recepcao pede por NACK, o envio
     * reenvia pelo RTX, e o objeto sai inteiro, uma vez */
    uint8_t buf[1600];
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    uint64_t now = 5000000;
    WrtcSenderConfig ec;
    memset(&ec, 0, sizeof ec);
    ec.format = WRTC_FMT_OBJECT; ec.ssrc = 0x0B1E70; ec.pt = 120; ec.ssrc_rtx = 0x0B1E71; ec.pt_rtx = 121; ec.payload_max = 1100;
    WrtcSender* env = wrtc_sender_create(&ec, now);
    WrtcPacerConfig rc;
    memset(&rc, 0, sizeof rc);
    WrtcPacer* rt = wrtc_pacer_create(&rc);                     /* taxa 0: sem ritmo */
    WrtcReceiverConfig rr;
    memset(&rr, 0, sizeof rr);
    rr.format = WRTC_FMT_OBJECT; rr.ssrc = ec.ssrc; rr.pt = ec.pt; rr.ssrc_rtx = ec.ssrc_rtx; rr.pt_rtx = ec.pt_rtx; rr.local_ssrc = 0x1234; rr.nack = 1;
    WrtcReceiver* rec = wrtc_receiver_create(&rr);
    T_ASSERT(r, env && rt && rec, "create sender, pacer and receiver");
    uint8_t data[5000];
    for (int i = 0; i < 5000; i++) data[i] = (uint8_t)(i * 3);
    int in = wrtc_object_build(WRTC_OBJECT_KLV, 0x01020304u, data, sizeof data, g_obj, 70000);
    int k = wrtc_sender_frame(env, rt, g_obj, (size_t)in, 0, now, now);
    T_ASSERT(r, k == 5, "the %d-byte object should go out in 5 packets (went in %d)", in, k);
    int n, cls, i = 0, marcadores = 0, last_marked = 0;
    while ((n = wrtc_pacer_next(rt, now, buf, sizeof buf, &cls)) > 0)
    {
        WrtcRtp p;
        wrtc_rtp_read(&p, buf, (size_t)n);
        marcadores += p.marker;
        last_marked = p.marker && i == 4;
        T_ASSERT(r, cls == WRTC_PACER_OBJECT, "packet %d went out in class %d (expected the object one)", i, cls);
        if (i++ != 2) wrtc_receiver_rtp(rec, buf, (size_t)n, now);   /* o 3o se perde */
    }
    T_ASSERT(r, marcadores == 1 && last_marked, "the marker should be only on the last chunk");
    WrtcFrame q;
    int left = 0, nacks = 0;
    for (int run_loop = 0; run_loop < 50 && !left; run_loop++)
    {
        now += 20000;
        WrtcRtcpWriter w;
        uint8_t rtcp[1500];
        wrtc_rtcp_writer(&w, rtcp, sizeof rtcp);
        if (wrtc_receiver_rtcp(rec, now, &w) > 0)
        {
            WrtcRtcpReader l;
            WrtcRtcpPacket pk;
            wrtc_rtcp_reader(&l, rtcp, w.n);
            while (wrtc_rtcp_next(&l, &pk) == 1)
            {
                uint16_t seqs[32];
                int ns = wrtc_rtcp_nack(&pk, seqs, 32);
                if (ns > 0) { nacks++; wrtc_sender_nack(env, rt, seqs, ns, now); }
            }
            while ((n = wrtc_pacer_next(rt, now, buf, sizeof buf, &cls)) > 0) wrtc_receiver_rtp(rec, buf, (size_t)n, now);
        }
        while (wrtc_receiver_frame(rec, now, &q) == 1)
        {
            uint8_t type;
            uint32_t ref;
            const uint8_t* od;
            size_t on;
            if (wrtc_object_read(q.data, q.n, &type, &ref, &od, &on) == WRTC_OK && type == WRTC_OBJECT_KLV && ref == 0x01020304u && on == sizeof data && !memcmp(od, data, on)) left++;
            else left = -100;
        }
    }
    const WrtcReceiverCounters* rcnt = wrtc_receiver_counters(rec);
    long long rtx = rcnt->rtx, recovered = rcnt->recovered;
    wrtc_receiver_destroy(rec);
    wrtc_pacer_destroy(rt);
    wrtc_sender_destroy(env);
    T_ASSERT(r, nacks >= 1 && rtx >= 1, "should request by NACK and receive by RTX (nacks %d, rtx %lld)", nacks, rtx);
    T_ASSERT(r, left == 1, "the object should come out whole once (came %d; recovered %lld)", left, recovered);
}
